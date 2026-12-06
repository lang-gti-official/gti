#include "mir_borrow_audits.h"

#include <algorithm>
#include <vector>

namespace lang {
namespace {

// A drop obligation of a `std::task<T>` (the AsyncTask capability). Ending
// one on a normal path would discard a running computation; until task
// cancellation exists, every task must be awaited or moved away first.
bool taskObligation(const MirProgram &program,
                    const MirDropObligation &obligation) {
  const MirDropType &drop = obligation.dropType;
  if (drop.type.kind != SemanticType::Class || !drop.classInstance)
    return false;
  const MirClassInstance *instance =
      program.findClassInstance(*drop.classInstance);
  return instance != nullptr &&
         instance->compilerCapability == CompilerCapabilityTypeKind::AsyncTask;
}

// Forward may-active dataflow over the body's lifecycle events, then every
// normal-path Drop that may end an active task obligation.
void auditBody(const MirProgram &program, const MirBody &body,
               MirBodyAddress address,
               std::vector<MirBorrowAuditFinding> &findings, bool firstOnly) {
  const std::size_t count = body.dropObligations.size();
  std::vector<bool> tasks(count + 1, false);
  bool any = false;
  for (const MirDropObligation &obligation : body.dropObligations)
    if (obligation.id != 0 && obligation.id <= count &&
        taskObligation(program, obligation)) {
      tasks[obligation.id] = true;
      any = true;
    }
  if (!any || body.entry == 0 || body.entry > body.blocks.size())
    return;

  // Per obligation: whether its lifecycle may be active, and whether its
  // place may still hold the value (a Move operand empties the place without
  // a lifecycle event; the scope-exit Drop then has nothing to destroy).
  using State = std::vector<bool>;
  const auto holds = [&](MirDropObligationId id) { return count + 1 + id; };
  const auto set = [&](State &state, MirDropObligationId id, bool active) {
    if (id != 0 && id <= count) {
      state[id] = active;
      if (active)
        state[holds(id)] = true;
    }
  };
  const auto advance = [&](State &state, const MirLifecycleEvent &event) {
    switch (event.kind) {
    case MirLifecycleEventKind::Initialize:
      set(state, event.target, true);
      break;
    case MirLifecycleEventKind::Move:
    case MirLifecycleEventKind::Reparent:
    case MirLifecycleEventKind::Replace:
      // A conditional transition may leave its source owned.
      if (!event.conditional)
        set(state, event.source, false);
      set(state, event.target, true);
      break;
    case MirLifecycleEventKind::TransferOut:
    case MirLifecycleEventKind::Drop:
      if (!event.conditional)
        set(state, event.source, false);
      break;
    }
  };
  const auto step = [&](State &state, const MirInstruction &instruction) {
    const auto moved = [&](const MirOperand &operand) {
      if (operand.kind != MirOperandKind::Move || operand.place == 0)
        return;
      for (const MirDropObligation &obligation : body.dropObligations)
        if (tasks[obligation.id] && obligation.place == operand.place)
          state[holds(obligation.id)] = false;
    };
    for (const MirOperand &operand : instruction.operands)
      moved(operand);
    if (instruction.receiver)
      moved(*instruction.receiver);
    if (instruction.destination && instruction.kind != MirInstructionKind::Drop)
      for (const MirDropObligation &obligation : body.dropObligations)
        if (tasks[obligation.id] &&
            obligation.place == *instruction.destination)
          state[holds(obligation.id)] = true;
    for (const MirLifecycleEvent &event : instruction.lifecycle)
      advance(state, event);
  };
  std::vector<std::optional<State>> entries(body.blocks.size());
  State initial(2 * (count + 1), false);
  for (const MirDropObligation &obligation : body.dropObligations)
    if (obligation.initiallyActive && obligation.id != 0 &&
        obligation.id <= count)
      set(initial, obligation.id, true);
  entries[body.entry - 1] = initial;
  std::vector<MirBlockId> pending{body.entry};
  const auto join = [&](MirBlockId target, const State &state) {
    if (target == 0 || target > body.blocks.size())
      return;
    auto &entry = entries[target - 1];
    bool changed = !entry.has_value();
    if (!entry) {
      entry = state;
    } else {
      for (std::size_t index = 0; index < state.size(); ++index)
        if (state[index] && !(*entry)[index]) {
          (*entry)[index] = true;
          changed = true;
        }
    }
    if (changed)
      pending.push_back(target);
  };
  while (!pending.empty()) {
    const MirBlockId id = pending.back();
    pending.pop_back();
    const MirBlock &block = body.blocks[id - 1];
    State state = *entries[id - 1];
    State beforeInvoke = state;
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.id == block.terminator.invokeInstruction)
        beforeInvoke = state;
      step(state, instruction);
    }
    const MirTerminator &terminator = block.terminator;
    if (terminator.kind == MirTerminatorKind::Invoke) {
      State success = state;
      for (const MirLifecycleEvent &event : terminator.successLifecycle)
        advance(success, event);
      join(terminator.target, success);
      for (std::size_t index = 0; index < state.size(); ++index)
        beforeInvoke[index] = beforeInvoke[index] || state[index];
      join(terminator.elseTarget, beforeInvoke);
    } else {
      join(terminator.target, state);
      join(terminator.elseTarget, state);
    }
    for (const MirSwitchTarget &target : terminator.switchTargets)
      join(target.target, state);
  }

  for (const MirBlock &block : body.blocks) {
    // Failure cleanup may end a task: the failure already abandons the
    // computation that owns it.
    if (!entries[block.id - 1] || block.activeFailure != 0 ||
        block.failureParameter != 0)
      continue;
    State state = *entries[block.id - 1];
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.kind == MirInstructionKind::Drop)
        for (const MirLifecycleEvent &event : instruction.lifecycle)
          if (event.kind == MirLifecycleEventKind::Drop &&
              !event.failureCleanup && event.source != 0 &&
              event.source <= count && tasks[event.source] &&
              state[event.source] && state[holds(event.source)]) {
            MirBorrowAuditFinding finding{
                .body = address,
                .block = block.id,
                .instruction = instruction.id,
                .detail = "a task may still be owned where it is destroyed"};
            attachMirFindingSource(body, finding);
            const MirDropObligation &obligation =
                body.dropObligations[event.source - 1];
            finding.taskOrigin = obligation.value;
            finding.taskBinding = obligation.binding;
            if (finding.binding == 0)
              finding.binding = obligation.binding;
            // The exit this drop runs on: follow its normal successors.
            const MirBlock *exit = &block;
            for (std::size_t step = 0;
                 exit != nullptr && step < body.blocks.size() &&
                 (exit->terminator.kind == MirTerminatorKind::Goto ||
                  exit->terminator.kind == MirTerminatorKind::Invoke);
                 ++step)
              exit = body.findBlock(exit->terminator.target);
            if (exit != nullptr &&
                exit->terminator.kind == MirTerminatorKind::Return) {
              finding.exitValue = exit->terminator.hirValue;
              finding.exitStatement = exit->terminator.hirStatement;
            }
            findings.push_back(std::move(finding));
            if (firstOnly)
              return;
          }
      step(state, instruction);
    }
  }
}

} // namespace

std::optional<MirBorrowAuditFinding>
firstMirLiveTaskDrop(const MirProgram &program, const MirBody &body,
                     MirBodyAddress address) {
  std::vector<MirBorrowAuditFinding> findings;
  auditBody(program, body, address, findings, true);
  if (findings.empty())
    return std::nullopt;
  return std::move(findings.front());
}

std::vector<MirBorrowAuditFinding>
auditMirTaskConsumption(const MirProgram &program) {
  std::vector<MirBorrowAuditFinding> findings;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(program))
    if (const MirBody *body = findMirBody(program, address))
      auditBody(program, *body, address, findings, false);
  return findings;
}

} // namespace lang
