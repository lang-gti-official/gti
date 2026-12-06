#include "mir_borrow_audits.h"

#include "mir_carrier_flow.h"

#include <algorithm>
#include <vector>

namespace lang {
namespace {

// Whether destroying a value of `type` may destroy a `std::task<T>` (the
// AsyncTask capability): the type is a task, or owns one through a field, a
// base, a payload, a capture, an array element or any type argument (an owning
// pointer or a library container names its element only there). References
// and raw pointers own nothing. The walk is conservative: a type argument
// that holds no task still counts.
bool ownsTask(const MirProgram &program, const SemanticType &type,
              std::vector<SemanticType> &visiting) {
  if (type.kind == SemanticType::Reference ||
      type.kind == SemanticType::RawPointer ||
      std::find(visiting.begin(), visiting.end(), type) != visiting.end())
    return false;
  visiting.push_back(type);
  bool owns = false;
  const auto any = [&](const auto &types) {
    for (const SemanticType &component : types)
      if (ownsTask(program, component, visiting))
        return true;
    return false;
  };
  if (type.kind == SemanticType::Class) {
    if (const MirClassInstance *instance =
            findMirClassByType(program, type, MirClassTypeMatch::First)) {
      owns =
          instance->compilerCapability == CompilerCapabilityTypeKind::AsyncTask;
      for (const auto &base : instance->structuralBases)
        owns =
            owns || (!base.interface && ownsTask(program, base.type, visiting));
      for (const auto &field : instance->declaredFields)
        owns = owns || ownsTask(program, field.type, visiting);
    }
  } else if (type.kind == SemanticType::Enum) {
    if (const MirPayloadEnum *enumeration = program.findPayloadEnum(type))
      for (const auto &variant : enumeration->variants)
        owns = owns || any(variant.payloadTypes);
  } else if (type.kind == SemanticType::Lambda && type.hasLambdaShape()) {
    owns = any(type.lambdaCaptureTypes());
  }
  owns = owns || any(type.arguments);
  visiting.pop_back();
  return owns;
}

// A drop obligation that may destroy a task. Ending one on a normal path
// would discard a running computation, which may still hold loans on its
// caller's storage. Cancellation is a request, not a teardown, so every
// task must still be awaited or moved away first, including a task an
// aggregate owns.
bool taskObligation(const MirProgram &program,
                    const MirDropObligation &obligation) {
  std::vector<SemanticType> visiting;
  return ownsTask(program, obligation.dropType.type, visiting);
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
  // Moving the one field of an aggregate that owns a task leaves the
  // aggregate holding none: `std::move(owner.task)` empties it as moving
  // the whole owner does.
  const auto emptiesAggregate = [&](const MirDropObligation &obligation,
                                    MirPlaceId movedPlace) {
    const MirPlace *owner = body.findPlace(obligation.place);
    const MirPlace *moved = body.findPlace(movedPlace);
    if (owner == nullptr || moved == nullptr ||
        moved->projections.size() != owner->projections.size() + 1 ||
        moved->root != owner->root || moved->binding != owner->binding ||
        moved->symbol != owner->symbol || moved->capture != owner->capture ||
        moved->temporary != owner->temporary || moved->value != owner->value ||
        !std::equal(owner->projections.begin(), owner->projections.end(),
                    moved->projections.begin()) ||
        moved->projections.back().kind != MirProjectionKind::Field ||
        owner->type.kind != SemanticType::Class)
      return false;
    const MirClassInstance *instance =
        findMirClassByType(program, owner->type, MirClassTypeMatch::First);
    if (instance == nullptr)
      return false;
    std::vector<SemanticType> visiting;
    for (const auto &base : instance->structuralBases)
      if (!base.interface && ownsTask(program, base.type, visiting))
        return false;
    for (const auto &field : instance->declaredFields)
      if (field.symbol != moved->projections.back().field &&
          ownsTask(program, field.type, visiting))
        return false;
    return true;
  };
  const auto step = [&](State &state, const MirInstruction &instruction) {
    const auto moved = [&](const MirOperand &operand) {
      if (operand.kind != MirOperandKind::Move || operand.place == 0)
        return;
      for (const MirDropObligation &obligation : body.dropObligations)
        if (tasks[obligation.id] &&
            (obligation.place == operand.place ||
             emptiesAggregate(obligation, operand.place)))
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
