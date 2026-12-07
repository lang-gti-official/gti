#include "mir_borrow_audits.h"

#include "mir_carrier_flow.h"

#include <algorithm>
#include <vector>

namespace lang {
namespace {

// Whether destroying a value of `type` may destroy a `std::task<T>` (the
// AsyncTask capability) or a task group's token (AsyncTaskGroup, async slice
// 3): the type is a task or token, or owns one through a field, a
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
      owns = instance->compilerCapability ==
                 CompilerCapabilityTypeKind::AsyncTask ||
             instance->compilerCapability ==
                 CompilerCapabilityTypeKind::AsyncTaskGroup;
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

// One part of a consuming member's receiver that may own a task: a field of
// the receiver's class or of one of its bases, or (field 0) the receiver as a
// whole when only the class itself or a type argument owns one.
struct ReceiverTaskUnit {
  SymbolId symbol = 0;
  HirBindingId field = 0;
  SemanticType type = SemanticType::Unknown;
};

void collectReceiverUnits(const MirProgram &program,
                          const MirClassInstance &instance,
                          std::vector<ReceiverTaskUnit> &units,
                          std::size_t depth) {
  if (depth > program.classInstances().size())
    return;
  std::vector<SemanticType> visiting;
  for (const auto &field : instance.declaredFields)
    if (ownsTask(program, field.type, visiting))
      units.push_back({field.symbol, field.field, field.type});
  for (const auto &base : instance.structuralBases)
    if (!base.interface)
      if (const MirClassInstance *owner =
              program.findClassInstance(base.instance))
        collectReceiverUnits(program, *owner, units, depth + 1);
}

// A consuming (`&&`) member takes ownership of its receiver exactly as a
// by-value parameter does: its caller transfers the receiver's obligation
// into the call. Inside the body, every part of `this` that may own a task
// therefore carries the must-finish obligation a by-value task parameter
// carries. Empty for every other body.
std::vector<ReceiverTaskUnit>
receiverTaskUnits(const MirProgram &program, MirBodyAddress address,
                  const MirClassInstance *&owner) {
  owner = nullptr;
  if (address.kind != MirBodyKind::Function)
    return {};
  const MirFunctionInstance *function =
      program.findFunctionInstance(address.owner);
  if (function == nullptr || function->staticMember || !function->owner ||
      function->receiverMutability != ReceiverMutability::Consuming)
    return {};
  owner = program.findClassInstance(*function->owner);
  if (owner == nullptr)
    return {};
  std::vector<ReceiverTaskUnit> units;
  collectReceiverUnits(program, *owner, units, 0);
  std::vector<SemanticType> visiting;
  if (units.empty() && ownsTask(program, owner->type, visiting))
    units.push_back({0, 0, owner->type});
  return units;
}

// Whether moving the receiver place `place` leaves receiver unit `unit`
// holding no task: the whole receiver, the unit's field itself, or a path
// below that field where each step is the only part of its class that owns a
// task (as `std::move(owner.task)` empties an owner).
bool movedReceiverUnit(const MirProgram &program, const MirPlace &place,
                       const ReceiverTaskUnit &unit) {
  if (place.root != MirPlaceRootKind::This)
    return false;
  if (place.projections.empty())
    return true;
  if (unit.symbol == 0 ||
      place.projections.front().kind != MirProjectionKind::Field ||
      place.projections.front().field != unit.symbol)
    return false;
  SemanticType type = unit.type;
  for (std::size_t index = 1; index < place.projections.size(); ++index) {
    const MirPlaceProjection &projection = place.projections[index];
    if (projection.kind != MirProjectionKind::Field ||
        type.kind != SemanticType::Class)
      return false;
    const MirClassInstance *instance =
        findMirClassByType(program, type, MirClassTypeMatch::First);
    if (instance == nullptr)
      return false;
    std::vector<SemanticType> visiting;
    for (const auto &base : instance->structuralBases)
      if (!base.interface && ownsTask(program, base.type, visiting))
        return false;
    const MirClassFieldInfo *selected = nullptr;
    for (const auto &field : instance->declaredFields) {
      if (field.symbol == projection.field)
        selected = &field;
      else if (ownsTask(program, field.type, visiting))
        return false;
    }
    if (selected == nullptr)
      return false;
    type = selected->type;
  }
  return true;
}

// The instruction that defines `id`, if any.
const MirInstruction *valueDefinition(const MirBody &body, MirValueId id) {
  const MirValue *value = body.findValue(id);
  const MirBlock *block =
      value == nullptr ? nullptr : body.findBlock(value->definitionBlock);
  if (block != nullptr)
    for (const MirInstruction &instruction : block->instructions)
      if (instruction.id == value->definition && !instruction.tombstone)
        return &instruction;
  return nullptr;
}

// The receiver input of a call, when the call has one.
const MirInstruction *receiverInput(const MirBody &body,
                                    const MirInstruction &call) {
  if (!call.receiver || call.receiver->kind != MirOperandKind::Value)
    return nullptr;
  const MirInstruction *input = valueDefinition(body, call.receiver->value);
  return input != nullptr && input->kind == MirInstructionKind::CallInput &&
                 input->callInputRole == MirCallInputRole::Receiver
             ? input
             : nullptr;
}

// The prepared obligation of a call's receiver when the caller transfers a
// moved receiver into the call (a `move-value` receiver input), else 0.
MirDropObligationId movedReceiverObligation(const MirBody &body,
                                            const MirInstruction &call) {
  const MirInstruction *input = receiverInput(body, call);
  return input != nullptr && input->preparedParameterDrop
             ? *input->preparedParameterDrop
             : 0;
}

// The caller-owned temporaries a call's receiver aliases: a moved receiver
// with active cleanup stays in a temporary the caller destroys after the
// call (the obligations the receiver's staging operations start).
std::vector<MirDropObligationId>
aliasedReceiverObligations(const MirBody &body, const MirInstruction &call) {
  std::vector<MirDropObligationId> obligations;
  const MirInstruction *input = receiverInput(body, call);
  for (std::size_t depth = 0; input != nullptr && depth < 4; ++depth) {
    for (const MirLifecycleEvent &event : input->lifecycle)
      if ((event.kind == MirLifecycleEventKind::Initialize ||
           event.kind == MirLifecycleEventKind::Move) &&
          event.target != 0)
        obligations.push_back(event.target);
    if (input->operands.size() != 1 ||
        input->operands.front().kind != MirOperandKind::Value)
      break;
    input = valueDefinition(body, input->operands.front().value);
  }
  return obligations;
}

// The binding a moved receiver came from, when the receiver input moved a
// named place (`std::move(owner).method()`).
HirBindingId movedReceiverBinding(const MirBody &body,
                                  const MirInstruction &call) {
  const MirInstruction *input = receiverInput(body, call);
  for (std::size_t depth = 0; input != nullptr && depth < 4; ++depth) {
    for (const MirOperand &operand : input->operands)
      if (operand.kind == MirOperandKind::Move && operand.place != 0)
        if (const MirPlace *place = body.findPlace(operand.place))
          return place->binding;
    if (input->operands.size() != 1 ||
        input->operands.front().kind != MirOperandKind::Value)
      return 0;
    input = valueDefinition(body, input->operands.front().value);
  }
  return 0;
}

// Whether a call takes ownership of its receiver: a consuming (`&&`) member
// or a once-invoked callable. Any other member called on a moved receiver
// only aliases it, and the receiver is destroyed when the call ends. A
// lambda's body cannot move its captures out, so a once-invoked lambda only
// uses its environment, which is destroyed when the call ends.
bool consumesReceiver(const MirProgram &program, const MirInstruction &call) {
  if (call.lambdaTarget)
    return false;
  if (call.callableInvocation == CallableInvocationCapability::Once)
    return true;
  if (call.functionTarget)
    if (const MirFunctionInstance *target =
            program.findFunctionInstance(*call.functionTarget))
      return target->receiverMutability == ReceiverMutability::Consuming;
  return false;
}

// Forward may-active dataflow over the body's lifecycle events, then every
// normal-path Drop that may end an active task obligation, every non-consuming
// call that destroys a moved receiver owning a task, and every normal return
// of a consuming member whose receiver may still own a task.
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
  const MirClassInstance *receiverClass = nullptr;
  const std::vector<ReceiverTaskUnit> units =
      receiverTaskUnits(program, address, receiverClass);
  if ((!any && units.empty()) || body.entry == 0 ||
      body.entry > body.blocks.size())
    return;
  // Receiver unit bits follow the obligation and place bits.
  const std::size_t receiverBase = 2 * (count + 1);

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
      if (!units.empty())
        if (const MirPlace *place = body.findPlace(operand.place))
          for (std::size_t unit = 0; unit < units.size(); ++unit)
            if (movedReceiverUnit(program, *place, units[unit]))
              state[receiverBase + unit] = false;
    };
    for (const MirOperand &operand : instruction.operands)
      moved(operand);
    if (instruction.receiver)
      moved(*instruction.receiver);
    // `std::move(f)()` on a callable the call neither consumes nor receives
    // as a prepared parameter only uses the moved receiver: no lifecycle
    // event transfers it, so its place still holds it and the scope-exit
    // drop destroys it, with every task it still owns.
    if (instruction.kind == MirInstructionKind::Call && instruction.receiver &&
        !consumesReceiver(program, instruction) &&
        movedReceiverObligation(body, instruction) == 0) {
      const MirInstruction *input = receiverInput(body, instruction);
      for (std::size_t depth = 0; input != nullptr && depth < 4; ++depth) {
        if (input->operands.size() != 1)
          break;
        const MirOperand &source = input->operands.front();
        if (source.kind == MirOperandKind::Move && source.place != 0 &&
            input->lifecycle.empty()) {
          for (const MirDropObligation &obligation : body.dropObligations)
            if (tasks[obligation.id] && obligation.place == source.place &&
                state[obligation.id])
              state[holds(obligation.id)] = true;
          break;
        }
        if (source.kind != MirOperandKind::Value)
          break;
        input = valueDefinition(body, source.value);
      }
    }
    // A consuming member that aliases a caller-owned receiver temporary
    // finishes the receiver's tasks itself (it owns them like a by-value
    // parameter); the temporary the caller destroys afterwards holds none.
    if (instruction.kind == MirInstructionKind::Call && instruction.receiver &&
        consumesReceiver(program, instruction))
      for (const MirDropObligationId id :
           aliasedReceiverObligations(body, instruction))
        if (id <= count && tasks[id])
          state[holds(id)] = false;
    if (instruction.destination && instruction.kind != MirInstructionKind::Drop)
      for (const MirDropObligation &obligation : body.dropObligations)
        if (tasks[obligation.id] &&
            obligation.place == *instruction.destination)
          state[holds(obligation.id)] = true;
    for (const MirLifecycleEvent &event : instruction.lifecycle)
      advance(state, event);
  };
  std::vector<std::optional<State>> entries(body.blocks.size());
  State initial(receiverBase + units.size(), false);
  for (const MirDropObligation &obligation : body.dropObligations)
    if (obligation.initiallyActive && obligation.id != 0 &&
        obligation.id <= count)
      set(initial, obligation.id, true);
  for (std::size_t unit = 0; unit < units.size(); ++unit)
    initial[receiverBase + unit] = true;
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
      // A non-consuming member called on a moved receiver aliases it, and
      // the receiver is destroyed when the call ends: the obligation it
      // transfers into the call ends there with no new owner.
      if (instruction.kind == MirInstructionKind::Call &&
          instruction.receiver && !consumesReceiver(program, instruction))
        if (const MirDropObligationId receiver =
                movedReceiverObligation(body, instruction);
            receiver != 0 && receiver <= count && tasks[receiver] &&
            state[receiver] && state[holds(receiver)])
          for (const MirLifecycleEvent &event : instruction.lifecycle)
            if (event.kind == MirLifecycleEventKind::TransferOut &&
                event.source == receiver) {
              MirBorrowAuditFinding finding{
                  .body = address,
                  .block = block.id,
                  .instruction = instruction.id,
                  .detail = "a task may still be owned by a receiver a "
                            "non-consuming call destroys"};
              attachMirFindingSource(body, finding);
              finding.taskBinding = movedReceiverBinding(body, instruction);
              finding.taskReceiverCall = true;
              findings.push_back(std::move(finding));
              if (firstOnly)
                return;
              break;
            }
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
    // A consuming member returns while a part of its receiver may still own
    // a task; the caller gave up that obligation at the call.
    if (block.terminator.kind == MirTerminatorKind::Return)
      for (std::size_t unit = 0; unit < units.size(); ++unit)
        if (state[receiverBase + unit]) {
          MirBorrowAuditFinding finding{
              .body = address,
              .block = block.id,
              .hirValue = block.terminator.hirValue,
              .hirStatement = block.terminator.hirStatement,
              .detail = "a consuming member's receiver may still own a task "
                        "where it returns"};
          finding.exitValue = block.terminator.hirValue;
          finding.exitStatement = block.terminator.hirStatement;
          finding.taskReceiverClass = receiverClass->id;
          finding.taskReceiverField = units[unit].field;
          findings.push_back(std::move(finding));
          if (firstOnly)
            return;
          break;
        }
  }
}

// The loans a call operand may carry into its callee: a loan its value was
// produced with, any loan relayed through the operations that staged it, and
// the bindings whose live loans it moves or copies out.
struct CarriedProvenance {
  std::vector<MirLoanId> loans;
  std::vector<HirBindingId> bindings;
  bool dependencies = false;
};

void collectProvenance(const MirBody &body, const MirOperand &operand,
                       CarriedProvenance &provenance, std::size_t depth) {
  if (depth > body.values.size() + 1)
    return;
  if (operand.kind == MirOperandKind::Loan && operand.loan != 0)
    provenance.loans.push_back(operand.loan);
  if (operand.place != 0)
    if (const MirPlace *place = body.findPlace(operand.place);
        place != nullptr && place->binding != 0)
      provenance.bindings.push_back(place->binding);
  if (operand.kind != MirOperandKind::Value || operand.value == 0)
    return;
  const MirValue *value = body.findValue(operand.value);
  if (value == nullptr)
    return;
  if (value->borrowDependencies &&
      (!value->borrowDependencies->dependencies.empty() ||
       !value->borrowDependencies->possibleAlternatives.empty()))
    provenance.dependencies = true;
  const MirBlock *block = body.findBlock(value->definitionBlock);
  if (block == nullptr)
    return;
  for (const MirInstruction &definition : block->instructions) {
    if (definition.id != value->definition || definition.tombstone)
      continue;
    if (definition.loan && *definition.loan != 0)
      provenance.loans.push_back(*definition.loan);
    // A call or construction lends through its own result loan; its inputs
    // are the callee's business. Staging operations relay their input.
    if (definition.kind == MirInstructionKind::Call ||
        definition.kind == MirInstructionKind::Construct)
      return;
    for (const MirOperand &input : definition.operands)
      collectProvenance(body, input, provenance, depth + 1);
    return;
  }
}

// Whether `loan` protects storage outside the value it was made for: a
// binding, symbol, receiver or referent (or an abstract caller place). A
// loan whose every source is rooted at a value only protects that value's
// own shell, as the stored-dependency loan of a task call that received no
// borrowed argument does.
bool loanReachesStorage(const MirBody &body, const MirLoan &loan) {
  const auto reaches = [&](MirPlaceId source) {
    if (source == 0)
      return true;
    const MirPlace *place = body.findPlace(source);
    return place == nullptr || place->root != MirPlaceRootKind::Value;
  };
  if (loan.entry || reaches(loan.source))
    return true;
  for (const MirLoanDependency &dependency : loan.additionalDependencies)
    if (reaches(dependency.source))
      return true;
  return false;
}

// Async slice 3: the argument of an [[unborrowed(...)]] parameter carries no
// live loan. Semantics proves it from the argument's complete borrow
// dependency set; MIR re-derives it from loan liveness (a loan is live from
// the instruction that starts it, or body entry, to its EndBorrow).
std::optional<MirBorrowAuditFinding>
borrowedUnborrowedArgument(const MirProgram &program, const MirBody &body,
                           MirBodyAddress address) {
  bool any = false;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions)
      if (!instruction.tombstone &&
          instruction.kind == MirInstructionKind::Call &&
          instruction.functionTarget)
        if (const MirFunctionInstance *target =
                program.findFunctionInstance(*instruction.functionTarget);
            target != nullptr && !target->unborrowedParameters.empty())
          any = true;
  if (!any || body.entry == 0 || body.entry > body.blocks.size())
    return std::nullopt;

  using Live = std::vector<bool>;
  const std::size_t count = body.loans.size();
  const auto transfer = [&](Live &live, const MirInstruction &instruction) {
    if (!instruction.loan || *instruction.loan == 0 ||
        *instruction.loan > count)
      return;
    if (instruction.kind == MirInstructionKind::EndBorrow)
      live[*instruction.loan - 1] = false;
    else if (instruction.kind != MirInstructionKind::ActivateBorrow &&
             instruction.kind != MirInstructionKind::ParkRangeCursor &&
             instruction.kind != MirInstructionKind::RestoreRangeCursor)
      live[*instruction.loan - 1] = true;
  };
  std::vector<std::optional<Live>> entries(body.blocks.size());
  Live initial(count, false);
  for (const MirLoan &loan : body.loans)
    if (loan.entry && loan.id != 0 && loan.id <= count)
      initial[loan.id - 1] = true;
  entries[body.entry - 1] = initial;
  std::vector<MirBlockId> pending{body.entry};
  const auto join = [&](MirBlockId target, const Live &live) {
    if (target == 0 || target > body.blocks.size())
      return;
    auto &entry = entries[target - 1];
    bool changed = !entry.has_value();
    if (!entry) {
      entry = live;
    } else {
      for (std::size_t index = 0; index < count; ++index)
        if (live[index] && !(*entry)[index]) {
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
    Live live = *entries[id - 1];
    for (const MirInstruction &instruction : block.instructions)
      if (!instruction.tombstone)
        transfer(live, instruction);
    const MirTerminator &terminator = block.terminator;
    join(terminator.target, live);
    join(terminator.elseTarget, live);
    for (const MirSwitchTarget &target : terminator.switchTargets)
      join(target.target, live);
  }

  for (const MirBlock &block : body.blocks) {
    if (!entries[block.id - 1])
      continue;
    Live live = *entries[block.id - 1];
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      const MirFunctionInstance *target =
          instruction.kind == MirInstructionKind::Call &&
                  instruction.functionTarget
              ? program.findFunctionInstance(*instruction.functionTarget)
              : nullptr;
      if (target != nullptr)
        for (const std::size_t index : target->unborrowedParameters) {
          bool borrowed = index >= instruction.operands.size();
          if (!borrowed) {
            CarriedProvenance provenance;
            collectProvenance(body, instruction.operands[index], provenance, 0);
            borrowed = provenance.dependencies;
            for (const MirLoan &loan : body.loans) {
              if (borrowed)
                break;
              if (loan.id == 0 || loan.id > count || !live[loan.id - 1] ||
                  !loanReachesStorage(body, loan))
                continue;
              borrowed =
                  std::find(provenance.loans.begin(), provenance.loans.end(),
                            loan.id) != provenance.loans.end() ||
                  std::any_of(loan.carriers.begin(), loan.carriers.end(),
                              [&](HirBindingId carrier) {
                                return std::find(provenance.bindings.begin(),
                                                 provenance.bindings.end(),
                                                 carrier) !=
                                       provenance.bindings.end();
                              });
            }
          }
          if (borrowed) {
            MirBorrowAuditFinding finding{
                .body = address,
                .block = block.id,
                .instruction = instruction.id,
                .detail = "an unborrowed argument carries a loan"};
            attachMirFindingSource(body, finding);
            return finding;
          }
        }
      transfer(live, instruction);
    }
  }
  return std::nullopt;
}

} // namespace

std::optional<MirBorrowAuditFinding> firstMirBorrowedUnborrowedArgument(
    const MirProgram &program, const MirBody &body, MirBodyAddress address) {
  return borrowedUnborrowedArgument(program, body, address);
}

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
