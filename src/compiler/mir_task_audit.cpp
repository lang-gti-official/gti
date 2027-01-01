#include "mir_borrow_audits.h"

#include "gti/lowered_program.h"
#include "mir_carrier_flow.h"

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lang {
namespace {

// Whether destroying a value of `type` may destroy a `std::task<T>` (the
// AsyncTask capability) or a task group's token (AsyncTaskGroup, async slice
// 3): the type is a task or token, or owns one through a field, a
// base, a payload, a capture, an array element or any type argument (an owning
// pointer or a library container names its element only there). References,
// raw pointers and function types own nothing. The walk is conservative: a type
// argument that holds no task still counts. Ending such a value on a normal
// path would discard a running computation, which may still hold loans on its
// caller's storage. Cancellation is a request, not a teardown, so every task
// must still be awaited or moved away first, including a task an aggregate
// owns.
bool ownsTask(const MirProgram &program, const SemanticType &type,
              std::vector<SemanticType> &visiting) {
  if (type.kind == SemanticType::Reference ||
      type.kind == SemanticType::RawPointer ||
      type.kind == SemanticType::Function ||
      type.kind == SemanticType::FunctionItem ||
      type.kind == SemanticType::NativeFunction ||
      type.kind == SemanticType::FunctionSignature ||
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
  bool arguments = !type.hasLambdaShape();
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
      // A class owns a value of a type argument only where a field may, be it
      // through a pointer. An interface or a callable's holder may name the
      // task in a signature alone.
      if (instance->compilerCapability == CompilerCapabilityTypeKind::None)
        arguments =
            std::any_of(instance->declaredFields.begin(),
                        instance->declaredFields.end(), [&](const auto &field) {
                          const SemanticType *pointee = &field.type;
                          while (pointee->kind == SemanticType::RawPointer &&
                                 pointee->arguments.size() == 1)
                            pointee = &pointee->arguments.front();
                          return pointee != &field.type &&
                                 ownsTask(program, *pointee, visiting);
                        });
    }
  } else if (type.kind == SemanticType::Enum) {
    if (const MirPayloadEnum *enumeration = program.findPayloadEnum(type))
      for (const auto &variant : enumeration->variants)
        owns = owns || any(variant.payloadTypes);
  } else if (type.kind == SemanticType::Lambda && type.hasLambdaShape()) {
    owns = any(type.lambdaCaptureTypes());
  }
  // A lambda's other arguments are its signature, which it does not own.
  owns = owns || (arguments && any(type.arguments));
  visiting.pop_back();
  return owns;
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

// Forward may-active dataflow over a body's lifecycle events: which tracked
// obligations (those whose type `owns` something the audit looks for) may
// still own their value at each point.
struct OwnershipFlow {
  using State = std::vector<bool>;

  const MirProgram &program;
  const MirBody &body;
  std::function<bool(const SemanticType &)> owns;
  std::size_t count = 0;
  std::vector<bool> tracked;
  bool any = false;
  // The task audit: parts of a consuming member's receiver, whose bits follow
  // the obligation and place bits. A consuming call also finishes the tasks
  // of a receiver temporary it aliases, which its caller destroys later.
  std::vector<ReceiverTaskUnit> units;
  bool consumingCallEmptiesReceiver = true;
  // The await audit follows each owning field of an aggregate on its own:
  // the aggregate owns nothing once every one was moved out.
  struct Part {
    MirDropObligationId obligation = 0;
    std::vector<SymbolId> path;
  };
  std::vector<Part> parts;
  std::vector<std::optional<State>> entries;

  OwnershipFlow(const MirProgram &program, const MirBody &body,
                std::function<bool(const SemanticType &)> owns)
      : program(program), body(body), owns(std::move(owns)),
        count(body.dropObligations.size()), tracked(count + 1, false) {
    for (const MirDropObligation &obligation : body.dropObligations)
      if (obligation.id != 0 && obligation.id <= count &&
          this->owns(obligation.dropType.type)) {
        tracked[obligation.id] = true;
        any = true;
      }
  }

  // Per obligation: whether its lifecycle may be active, and whether its
  // place may still hold the value (a Move operand empties the place without
  // a lifecycle event; the scope-exit Drop then has nothing to destroy).
  [[nodiscard]] std::size_t holds(MirDropObligationId id) const {
    return count + 1 + id;
  }
  [[nodiscard]] std::size_t receiverUnit(std::size_t unit) const {
    return 2 * (count + 1) + unit;
  }
  [[nodiscard]] std::size_t partBit(std::size_t part) const {
    return receiverUnit(units.size()) + part;
  }
  [[nodiscard]] bool owned(const State &state, MirDropObligationId id) const {
    if (!state[id] || !state[holds(id)])
      return false;
    bool divided = false;
    for (std::size_t part = 0; part < parts.size(); ++part)
      if (parts[part].obligation == id) {
        if (state[partBit(part)])
          return true;
        divided = true;
      }
    return !divided;
  }

  // Divides each tracked aggregate into the field paths that own a tracked
  // value. A class that `owns` by itself, through a base or only through a
  // type argument is one part.
  void divideAggregates() {
    for (const MirDropObligation &obligation : body.dropObligations)
      if (obligation.id != 0 && obligation.id <= count &&
          tracked[obligation.id])
        divide(obligation.id, obligation.dropType.type, {});
  }
  void divide(MirDropObligationId obligation, const SemanticType &type,
              std::vector<SymbolId> path) {
    const MirClassInstance *instance =
        type.kind == SemanticType::Class && path.size() < 8
            ? findMirClassByType(program, type, MirClassTypeMatch::First)
            : nullptr;
    bool whole =
        instance == nullptr || instance->destructor || !type.arguments.empty();
    if (!whole)
      for (const auto &base : instance->structuralBases)
        whole = whole || (!base.interface && owns(base.type));
    bool any = false;
    if (!whole)
      for (const auto &field : instance->declaredFields)
        if (owns(field.type)) {
          any = true;
          std::vector<SymbolId> nested = path;
          nested.push_back(field.symbol);
          divide(obligation, field.type, std::move(nested));
        }
    if (!any)
      parts.push_back({obligation, std::move(path)});
  }
  // Moving a place empties the parts at or below it; writing one fills those
  // and any part it is below.
  void updateParts(State &state, MirPlaceId id, bool filled) const {
    const MirPlace *place = parts.empty() ? nullptr : body.findPlace(id);
    if (place == nullptr)
      return;
    for (std::size_t part = 0; part < parts.size(); ++part) {
      const MirPlace *owner = body.findPlace(
          body.dropObligations[parts[part].obligation - 1].place);
      if (owner == nullptr || place->root != owner->root ||
          place->binding != owner->binding || place->symbol != owner->symbol ||
          place->temporary != owner->temporary ||
          place->value != owner->value ||
          place->projections.size() < owner->projections.size() ||
          !std::equal(owner->projections.begin(), owner->projections.end(),
                      place->projections.begin()))
        continue;
      const std::vector<SymbolId> &path = parts[part].path;
      std::size_t depth = 0;
      std::size_t index = owner->projections.size();
      while (index < place->projections.size() && depth < path.size() &&
             place->projections[index].kind == MirProjectionKind::Field &&
             place->projections[index].field == path[depth]) {
        ++index;
        ++depth;
      }
      const bool atOrAbove = index == place->projections.size();
      if (filled ? atOrAbove || depth == path.size() : atOrAbove)
        state[partBit(part)] = filled;
    }
  }

  void set(State &state, MirDropObligationId id, bool active) const {
    if (id != 0 && id <= count) {
      state[id] = active;
      if (active) {
        state[holds(id)] = true;
        for (std::size_t part = 0; part < parts.size(); ++part)
          if (parts[part].obligation == id)
            state[partBit(part)] = true;
      }
    }
  }

  void advance(State &state, const MirLifecycleEvent &event) const {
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
      if (!event.conditional)
        set(state, event.source, false);
      break;
    case MirLifecycleEventKind::Drop:
      // A conditional drop has nothing to destroy on some path; on every path
      // the lifetime is over afterwards.
      set(state, event.source, false);
      break;
    }
  }

  // Moving the one field of an aggregate that owns a tracked value leaves the
  // aggregate holding none: `std::move(owner.task)` empties it as moving the
  // whole owner does.
  [[nodiscard]] bool emptiesAggregate(const MirDropObligation &obligation,
                                      MirPlaceId movedPlace) const {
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
    for (const auto &base : instance->structuralBases)
      if (!base.interface && owns(base.type))
        return false;
    for (const auto &field : instance->declaredFields)
      if (field.symbol != moved->projections.back().field && owns(field.type))
        return false;
    return true;
  }

  void step(State &state, const MirInstruction &instruction) const {
    const auto moved = [&](const MirOperand &operand) {
      if (operand.kind != MirOperandKind::Move || operand.place == 0)
        return;
      for (const MirDropObligation &obligation : body.dropObligations)
        if (tracked[obligation.id] &&
            (obligation.place == operand.place ||
             (parts.empty() && emptiesAggregate(obligation, operand.place))))
          state[holds(obligation.id)] = false;
      updateParts(state, operand.place, false);
      if (!units.empty())
        if (const MirPlace *place = body.findPlace(operand.place))
          for (std::size_t unit = 0; unit < units.size(); ++unit)
            if (movedReceiverUnit(program, *place, units[unit]))
              state[receiverUnit(unit)] = false;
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
            if (tracked[obligation.id] && obligation.place == source.place &&
                state[obligation.id])
              state[holds(obligation.id)] = true;
          updateParts(state, source.place, true);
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
    if (consumingCallEmptiesReceiver &&
        instruction.kind == MirInstructionKind::Call && instruction.receiver &&
        consumesReceiver(program, instruction))
      for (const MirDropObligationId id :
           aliasedReceiverObligations(body, instruction))
        if (id <= count && tracked[id])
          state[holds(id)] = false;
    if (instruction.destination && instruction.kind != MirInstructionKind::Drop)
      for (const MirDropObligation &obligation : body.dropObligations)
        if (tracked[obligation.id] &&
            obligation.place == *instruction.destination)
          state[holds(obligation.id)] = true;
    if (instruction.destination && instruction.kind != MirInstructionKind::Drop)
      updateParts(state, *instruction.destination, true);
    for (const MirLifecycleEvent &event : instruction.lifecycle)
      advance(state, event);
  }

  void solve() {
    entries.assign(body.blocks.size(), std::nullopt);
    State initial(partBit(parts.size()), false);
    for (const MirDropObligation &obligation : body.dropObligations)
      if (obligation.initiallyActive && obligation.id != 0 &&
          obligation.id <= count)
        set(initial, obligation.id, true);
    for (std::size_t unit = 0; unit < units.size(); ++unit)
      initial[receiverUnit(unit)] = true;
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
  }
};

// Every normal-path Drop that may end an active task obligation, every
// non-consuming call that destroys a moved receiver owning a task, and every
// normal return of a consuming member whose receiver may still own a task.
void auditBody(const MirProgram &program, const MirBody &body,
               MirBodyAddress address,
               std::vector<MirBorrowAuditFinding> &findings, bool firstOnly,
               MirTaskOwners &owners) {
  OwnershipFlow flow(program, body, std::ref(owners));
  const MirClassInstance *receiverClass = nullptr;
  flow.units = receiverTaskUnits(program, address, receiverClass);
  if ((!flow.any && flow.units.empty()) || body.entry == 0 ||
      body.entry > body.blocks.size())
    return;
  flow.solve();
  using State = OwnershipFlow::State;
  const auto &entries = flow.entries;
  const auto &units = flow.units;
  const auto &tasks = flow.tracked;
  const std::size_t count = flow.count;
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
            flow.owned(state, receiver))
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
              flow.owned(state, event.source)) {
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
      flow.step(state, instruction);
    }
    // A consuming member returns while a part of its receiver may still own
    // a task; the caller gave up that obligation at the call.
    if (block.terminator.kind == MirTerminatorKind::Return)
      for (std::size_t unit = 0; unit < units.size(); ++unit)
        if (state[flow.receiverUnit(unit)]) {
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

// The first class `marked` selects that a value of `type` is or owns, or 0:
// the class itself, or one owned through a field, a base, a payload, a
// capture, an array element or a type argument of a class or enum instance.
// References, raw pointers and function types own nothing.
ClassId heldClass(const MirProgram &program,
                  const std::function<bool(ClassId)> &marked,
                  const SemanticType &type,
                  std::vector<SemanticType> &visited) {
  switch (type.kind) {
  case SemanticType::Reference:
  case SemanticType::RawPointer:
  case SemanticType::Function:
  case SemanticType::FunctionItem:
  case SemanticType::NativeFunction:
  case SemanticType::FunctionSignature:
    return 0;
  default:
    break;
  }
  // Each type is searched once, so a recursive type ends the walk.
  if ((type.arguments.empty() && type.kind != SemanticType::Class &&
       type.kind != SemanticType::Enum) ||
      std::find(visited.begin(), visited.end(), type) != visited.end())
    return 0;
  visited.push_back(type);
  const auto first = [&](const auto &types) -> ClassId {
    for (const SemanticType &component : types)
      if (const ClassId found = heldClass(program, marked, component, visited))
        return found;
    return 0;
  };
  if (type.kind == SemanticType::Lambda)
    return first(type.lambdaCaptureTypes());
  if (type.kind == SemanticType::Class) {
    const MirClassInstance *instance =
        findMirClassByType(program, type, MirClassTypeMatch::First);
    const ClassId declaration =
        instance == nullptr ? type.classId : instance->declaration;
    if (marked(declaration))
      return declaration;
    if (instance != nullptr) {
      for (const auto &base : instance->structuralBases)
        if (!base.interface)
          if (const ClassId found =
                  heldClass(program, marked, base.type, visited))
            return found;
      for (const auto &field : instance->declaredFields)
        if (const ClassId found =
                heldClass(program, marked, field.type, visited))
          return found;
    }
  } else if (type.kind == SemanticType::Enum) {
    if (const MirPayloadEnum *enumeration = program.findPayloadEnum(type))
      for (const auto &variant : enumeration->variants)
        if (const ClassId found = first(variant.payloadTypes))
          return found;
  }
  return first(type.arguments);
}

// Storage of a marked type that has no drop obligation: an SSA value of a
// type without cleanup, or a binding or temporary of an enum without one.
// Nothing ends its lifetime, so it counts as held from its definition to its
// last use.
struct UntrackedStorage {
  MirPlaceRootKind root = MirPlaceRootKind::Value;
  std::size_t id = 0;
  ClassId heldClass = 0;
  HirBindingId binding = 0;
  HirValueId origin = 0;
  SemanticType type = SemanticType::Unknown;
};

std::size_t placeRootId(const MirPlace &place) {
  switch (place.root) {
  case MirPlaceRootKind::Binding:
    return place.binding;
  case MirPlaceRootKind::Temporary:
    return place.temporary;
  case MirPlaceRootKind::Value:
    return place.value;
  default:
    return 0;
  }
}

// Per block and storage: whether the storage may be initialized, or is still
// needed, at the block's exit.
struct UntrackedLiveness {
  std::vector<std::vector<bool>> initialized;
  std::vector<std::vector<bool>> needed;
};

UntrackedLiveness
untrackedLiveness(const MirBody &body,
                  const std::vector<UntrackedStorage> &storages) {
  const std::size_t width = storages.size();
  const std::size_t blocks = body.blocks.size();
  const auto find = [&](MirPlaceRootKind root, std::size_t id) {
    std::size_t index = 0;
    while (index < width &&
           (storages[index].root != root || storages[index].id != id))
      ++index;
    return index;
  };
  const auto placeStorage = [&](MirPlaceId id) {
    const MirPlace *place = body.findPlace(id);
    return place == nullptr ? width : find(place->root, placeRootId(*place));
  };
  const auto operandStorage = [&](const MirOperand &operand) {
    return operand.place != 0 ? placeStorage(operand.place)
           : operand.kind == MirOperandKind::Value
               ? find(MirPlaceRootKind::Value, operand.value)
               : width;
  };
  const auto whole = [&](MirPlaceId id) {
    const MirPlace *place = body.findPlace(id);
    return place != nullptr && place->projections.empty();
  };
  const auto successors = [](const MirTerminator &terminator) {
    std::vector<MirBlockId> result{terminator.target, terminator.elseTarget};
    for (const MirSwitchTarget &target : terminator.switchTargets)
      result.push_back(target.target);
    std::erase(result, MirBlockId{0});
    return result;
  };
  UntrackedLiveness result{
      std::vector(blocks, std::vector<bool>(width, false)),
      std::vector(blocks, std::vector<bool>(width, false))};
  std::vector<std::vector<bool>> entry(blocks, std::vector<bool>(width, false));
  for (bool changed = true; changed;) {
    changed = false;
    for (const MirBlock &block : body.blocks) {
      std::vector<bool> state = entry[block.id - 1];
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        const auto moved = [&](const MirOperand &operand) {
          if (operand.kind == MirOperandKind::Move && whole(operand.place))
            if (const auto index = placeStorage(operand.place); index < width)
              state[index] = false;
        };
        for (const MirOperand &operand : instruction.operands)
          moved(operand);
        if (instruction.receiver)
          moved(*instruction.receiver);
        if (instruction.destination &&
            instruction.kind != MirInstructionKind::Drop)
          if (const auto index = placeStorage(*instruction.destination);
              index < width)
            state[index] = true;
        if (instruction.result)
          if (const auto index =
                  find(MirPlaceRootKind::Value, *instruction.result);
              index < width)
            state[index] = true;
      }
      result.initialized[block.id - 1] = state;
      for (const MirBlockId target : successors(block.terminator))
        if (target <= blocks)
          for (std::size_t index = 0; index < width; ++index)
            if (state[index] && !entry[target - 1][index]) {
              entry[target - 1][index] = true;
              changed = true;
            }
    }
  }
  std::vector<std::vector<bool>> start(blocks, std::vector<bool>(width, false));
  for (bool changed = true; changed;) {
    changed = false;
    for (auto block = body.blocks.rbegin(); block != body.blocks.rend();
         ++block) {
      std::vector<bool> &exit = result.needed[block->id - 1];
      for (const MirBlockId target : successors(block->terminator))
        if (target <= blocks)
          for (std::size_t index = 0; index < width; ++index)
            if (start[target - 1][index])
              exit[index] = true;
      std::vector<bool> state = exit;
      const auto use = [&](const MirOperand &operand) {
        if (const auto index = operandStorage(operand); index < width)
          state[index] = true;
      };
      if (block->terminator.value)
        use(*block->terminator.value);
      for (auto instruction = block->instructions.rbegin();
           instruction != block->instructions.rend(); ++instruction) {
        if (instruction->tombstone)
          continue;
        if (instruction->result)
          if (const auto index =
                  find(MirPlaceRootKind::Value, *instruction->result);
              index < width)
            state[index] = false;
        if (instruction->destination &&
            instruction->kind != MirInstructionKind::Drop)
          if (const auto index = placeStorage(*instruction->destination);
              index < width)
            state[index] = !whole(*instruction->destination);
        if (instruction->kind == MirInstructionKind::Drop)
          continue;
        for (const MirOperand &operand : instruction->operands)
          use(operand);
        if (instruction->receiver)
          use(*instruction->receiver);
      }
      if (state != start[block->id - 1]) {
        start[block->id - 1] = std::move(state);
        changed = true;
      }
    }
  }
  return result;
}

void auditAwaitHolds(const MirProgram &program, const MirBody &body,
                     MirBodyAddress address,
                     const std::function<bool(ClassId)> &marked,
                     std::vector<MirBorrowAuditFinding> &findings) {
  if (body.entry == 0 || body.entry > body.blocks.size() ||
      std::none_of(body.blocks.begin(), body.blocks.end(),
                   [](const MirBlock &block) {
                     return block.terminator.kind == MirTerminatorKind::Suspend;
                   }))
    return;
  const auto held = [&](const SemanticType &type) {
    std::vector<SemanticType> visited;
    return heldClass(program, marked, type, visited);
  };
  OwnershipFlow flow(program, body,
                     [&](const SemanticType &type) { return held(type) != 0; });
  flow.divideAggregates();
  // A consuming call may leave its receiver's guard in the temporary.
  flow.consumingCallEmptiesReceiver = false;

  // Storage an obligation covers is judged by its lifecycle alone.
  std::set<std::pair<MirPlaceRootKind, std::size_t>> covered;
  for (const MirDropObligation &obligation : body.dropObligations) {
    if (const MirPlace *place = body.findPlace(obligation.place))
      covered.emplace(place->root, placeRootId(*place));
    if (obligation.binding != 0)
      covered.emplace(MirPlaceRootKind::Binding, obligation.binding);
    if (obligation.generatedValue != 0)
      covered.emplace(MirPlaceRootKind::Value, obligation.generatedValue);
  }
  std::vector<UntrackedStorage> storages;
  for (const MirValue &value : body.values)
    if (value.id != 0 && value.info.category != ValueCategory::Place &&
        !covered.contains({MirPlaceRootKind::Value, value.id}))
      if (const ClassId found = held(value.info.type))
        storages.push_back({.id = value.id,
                            .heldClass = found,
                            .origin = value.sourceValue,
                            .type = value.info.type});
  for (const MirPlace &place : body.places)
    if ((place.root == MirPlaceRootKind::Binding ||
         place.root == MirPlaceRootKind::Temporary) &&
        place.projections.empty() &&
        covered.emplace(place.root, placeRootId(place)).second)
      if (const ClassId found = held(place.type))
        storages.push_back({.root = place.root,
                            .id = placeRootId(place),
                            .heldClass = found,
                            .binding = place.binding,
                            .origin = place.sourceValue,
                            .type = place.type});
  if (!flow.any && storages.empty())
    return;
  flow.solve();
  const UntrackedLiveness live = untrackedLiveness(body, storages);

  for (const MirBlock &block : body.blocks) {
    if (block.terminator.kind != MirTerminatorKind::Suspend ||
        !flow.entries[block.id - 1])
      continue;
    const auto report = [&](const SemanticType &type, ClassId found,
                            HirBindingId binding, HirValueId origin) {
      const MirClassInstance *instance =
          findMirClassByType(program, type, MirClassTypeMatch::First);
      findings.push_back({.body = address,
                          .block = block.id,
                          .hirValue = block.terminator.hirValue,
                          .taskOrigin = origin,
                          .taskBinding = binding,
                          .heldClass = found,
                          .heldTask = instance != nullptr &&
                                      instance->compilerCapability ==
                                          CompilerCapabilityTypeKind::AsyncTask,
                          .detail = "a value that must not be held across a "
                                    "suspension may be live there"});
    };
    OwnershipFlow::State state = *flow.entries[block.id - 1];
    for (const MirInstruction &instruction : block.instructions)
      if (!instruction.tombstone)
        flow.step(state, instruction);
    for (const MirDropObligation &obligation : body.dropObligations)
      if (obligation.id != 0 && obligation.id <= flow.count &&
          flow.tracked[obligation.id] && flow.owned(state, obligation.id)) {
        const MirPlace *place = body.findPlace(obligation.place);
        report(obligation.dropType.type, held(obligation.dropType.type),
               obligation.binding,
               obligation.value != 0 || place == nullptr ? obligation.value
                                                         : place->sourceValue);
      }
    for (std::size_t index = 0; index < storages.size(); ++index)
      if (live.initialized[block.id - 1][index] &&
          live.needed[block.id - 1][index])
        report(storages[index].type, storages[index].heldClass,
               storages[index].binding, storages[index].origin);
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

std::size_t
MirTaskOwners::TypeHash::operator()(const SemanticType &type) const {
  std::size_t hash = static_cast<std::size_t>(type.kind);
  const auto mix = [&](std::size_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
  };
  mix(type.classId);
  mix(type.enumId);
  mix(type.lambdaId);
  mix(type.functionId);
  mix(type.arguments.size());
  for (const auto &argument : type.arguments)
    mix((*this)(argument));
  return hash;
}

bool MirTaskOwners::operator()(const SemanticType &type) {
  // Only a whole answer is kept: one derived inside another type's search
  // leaves out the types that search is already in.
  const auto derive = [&] {
    std::vector<SemanticType> visiting;
    return ownsTask(*program_, type, visiting);
  };
  if (const auto found = answers_.find(type); found != answers_.end()) {
    if (loweredProgramSealValidation() && derive() != found->second)
      throw std::logic_error("repeated MIR task ownership answer changed");
    return found->second;
  }
  const bool owns = derive();
  answers_.emplace(type, owns);
  return owns;
}

std::optional<MirBorrowAuditFinding>
firstMirLiveTaskDrop(const MirProgram &program, const MirBody &body,
                     MirBodyAddress address) {
  MirTaskOwners owners(program);
  return firstMirLiveTaskDrop(program, body, address, owners);
}

std::optional<MirBorrowAuditFinding>
firstMirLiveTaskDrop(const MirProgram &program, const MirBody &body,
                     MirBodyAddress address, MirTaskOwners &owners) {
  std::vector<MirBorrowAuditFinding> findings;
  auditBody(program, body, address, findings, true, owners);
  if (findings.empty())
    return std::nullopt;
  return std::move(findings.front());
}

std::vector<MirBorrowAuditFinding>
auditMirTaskConsumption(const MirProgram &program) {
  std::vector<MirBorrowAuditFinding> findings;
  MirTaskOwners owners(program);
  for (const MirBodyAddress address : enumerateMirBodyAddresses(program))
    if (const MirBody *body = findMirBody(program, address))
      auditBody(program, *body, address, findings, false, owners);
  return findings;
}

std::vector<MirBorrowAuditFinding>
auditMirAwaitHolds(const MirProgram &program,
                   const std::function<bool(ClassId)> &marked) {
  std::vector<MirBorrowAuditFinding> findings;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(program))
    if (const MirBody *body = findMirBody(program, address))
      auditAwaitHolds(program, *body, address, marked, findings);
  return findings;
}

} // namespace lang
