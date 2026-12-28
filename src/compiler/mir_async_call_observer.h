#pragma once

#include "gti/mir_dominance.h"
#include "mir_verification_queries.h"

#include <algorithm>
#include <set>

namespace lang::mir_detail {

// Requires an independently verified MIR snapshot. This observer cannot
// establish that precondition. Snapshot-local necessary condition only. Does
// not certify the program, origin/liveness of loans, frame execution, cleanup,
// or result dependencies.
struct AsyncRampOccurrence {
  MirCallInputRole role = MirCallInputRole::Argument;
  std::size_t parameter = 0;
  SemanticType formal = SemanticType::Unknown;
  MirInstructionId stage = 0;
  MirValueId value = 0;
  HirCallInputKind preparation = HirCallInputKind::Value;
  MirOperand source;
  std::optional<AccessMode> borrowedAccess;
  friend bool operator==(const AsyncRampOccurrence &,
                         const AsyncRampOccurrence &) = default;
};
struct AsyncRampCall {
  MirBodyAddress caller;
  MirInstructionId call = 0;
  MirValueId task = 0;
  AsyncTaskContract contract;
  std::vector<AsyncRampOccurrence> occurrences; // Receiver, then all arguments.
  // One occurrence for each contract.inputs row, in the same order.
  std::vector<std::size_t> retained;
  friend bool operator==(const AsyncRampCall &,
                         const AsyncRampCall &) = default;
};

// Direct, same-block preparations only. Identity means exact current MIR
// operand identity, not equivalence to an earlier HIR/source snapshot.
inline std::optional<AsyncRampCall>
observeDirectAsyncRampCall(const MirProgram &program, MirBodyAddress caller,
                           MirInstructionId callId) {
  const MirBody *body = findMirBody(program, caller);
  if (!body || !callId)
    return std::nullopt;
  const MirBlock *block = nullptr;
  const MirInstruction *call = nullptr;
  std::size_t callPosition = 0;
  std::set<MirInstructionId> instructionIds;
  std::set<MirValueId> definedValues;
  for (const auto &one : body->blocks)
    for (std::size_t i = 0; i < one.instructions.size(); ++i) {
      const auto &instruction = one.instructions[i];
      if (!instruction.id || !instructionIds.insert(instruction.id).second ||
          (!instruction.tombstone && instruction.result &&
           !definedValues.insert(*instruction.result).second))
        return std::nullopt;
      if (instruction.id == callId) {
        block = &one;
        call = &instruction;
        callPosition = i;
      }
    }
  if (!call || call->tombstone || call->kind != MirInstructionKind::Call ||
      !call->callSite || call->callSite != call->hirValue || !call->result ||
      call->dispatch != CallDispatch::Static ||
      call->intrinsic != IntrinsicKind::None || call->nativeCalleeType ||
      call->functionPointerFunctionTarget ||
      call->functionPointerLambdaTarget || call->constructorTarget ||
      call->bodyTarget ||
      call->functionTarget.has_value() == call->lambdaTarget.has_value())
    return std::nullopt;
  std::size_t sameSiteCalls = 0;
  for (const auto &one : body->blocks)
    for (const auto &instruction : one.instructions)
      sameSiteCalls += !instruction.tombstone &&
                       instruction.kind == MirInstructionKind::Call &&
                       instruction.callSite == call->callSite;
  if (sameSiteCalls != 1)
    return std::nullopt;
  const auto dominance = computeMirDominance(*body);
  if (!dominance || !dominance->isReachable(block->id))
    return std::nullopt;
  std::optional<AsyncTaskContract> contract;
  std::vector<SemanticType> parameters;
  if (call->functionTarget) {
    const auto *target = program.findFunctionInstance(*call->functionTarget);
    if (!target || target->virtualMethod || target->overrideMethod)
      return std::nullopt;
    contract = describeAsyncTaskContract(program, *target);
    parameters = target->parameterTypes;
  } else {
    const auto *target = program.findLambda(*call->lambdaTarget);
    if (!target)
      return std::nullopt;
    contract = describeAsyncTaskContract(program, *target);
    parameters = target->parameterTypes;
  }
  if (!contract || call->info.type != contract->taskType ||
      call->parameterTypes != parameters ||
      call->operands.size() != parameters.size())
    return std::nullopt;
  const auto *result = body->findValue(*call->result);
  if (!result || result->id != *call->result || result->definition != callId ||
      result->definitionBlock != block->id ||
      result->info.type != contract->taskType)
    return std::nullopt;
  AsyncRampCall observed{caller, callId, *call->result, *contract, {}, {}};
  std::set<MirInstructionId> stages;
  std::optional<std::size_t> previousStage;
  const auto bind = [&](const MirOperand &actual, MirCallInputRole role,
                        std::size_t index, const SemanticType &formal) {
    if (actual.kind != MirOperandKind::Value)
      return false;
    const auto *value = body->findValue(actual.value);
    if (!value || value->id != actual.value ||
        value->definitionBlock != block->id)
      return false;
    const MirInstruction *stage = nullptr;
    std::size_t stagePosition = 0;
    for (std::size_t i = 0; i < callPosition; ++i)
      if (block->instructions[i].id == value->definition) {
        stage = &block->instructions[i];
        stagePosition = i;
      }
    if (!stage || stage->tombstone ||
        stage->kind != MirInstructionKind::CallInput ||
        stage->result != actual.value || stage->callSite != call->callSite ||
        stage->callInputRole != role || stage->callInputIndex != index ||
        stage->operands.size() != 1 || stage->receiver ||
        stage->designatedOrdinal || !stages.insert(stage->id).second ||
        stage->info.type != actual.type || value->info.type != actual.type)
      return false;
    if (previousStage && *previousStage >= stagePosition)
      return false;
    previousStage = stagePosition;
    const auto &source = stage->operands.front();
    std::optional<AccessMode> access;
    if (formal.kind == SemanticType::Reference) {
      if (formal.arguments.size() != 1)
        return false;
      access = formal.referenceAccess;
      const bool mutableBorrow = *access == AccessMode::Mutable;
      if (stage->callInputKind != (mutableBorrow
                                       ? HirCallInputKind::MutableBorrow
                                       : HirCallInputKind::ReadBorrow) ||
          (source.kind != MirOperandKind::Loan &&
           source.kind != (mutableBorrow ? MirOperandKind::BorrowWrite
                                         : MirOperandKind::BorrowRead)))
        return false;
      const auto *place = body->findPlace(source.place);
      // A forwarded reference uses its existing parameter loan. Its runtime
      // address must dereference exactly that input, even for equal types.
      if (source.kind == MirOperandKind::Loan) {
        const auto *loan = body->findLoan(source.loan);
        if (!place || !loan || loan->id != source.loan || !loan->entry ||
            loan->kind != MirLoanKind::Parameter || loan->parent ||
            loan->storedDependency || !loan->additionalDependencies.empty() ||
            loan->referenceSelection || !loan->conditions.empty() ||
            !loan->designatedFields.empty() || loan->storedField ||
            loan->producedBy || loan->twoPhase || loan->access != *access ||
            loan->carriers.size() != 1 ||
            loan->carriers.front() != place->binding)
          return false;
        const auto *origin = body->findPlace(loan->source);
        if (!origin || !origin->initiallyAvailable ||
            origin->id != loan->source ||
            origin->root != MirPlaceRootKind::Binding ||
            origin->foreignStorage || !origin->binding ||
            origin->type != formal || !origin->projections.empty() ||
            place->root != origin->root || place->binding != origin->binding ||
            place->symbol != origin->symbol || place->projections.size() != 1 ||
            place->projections.front().kind != MirProjectionKind::Dereference)
          return false;
        const auto matches = [&](const auto *owner) {
          if (!owner || owner->id != caller.owner ||
              owner->parameterBindings.size() != owner->parameterTypes.size() ||
              std::ranges::count(owner->parameterBindings, origin->binding) !=
                  1)
            return false;
          auto pos =
              std::ranges::find(owner->parameterBindings, origin->binding);
          return owner
                     ->parameterTypes[pos - owner->parameterBindings.begin()] ==
                 formal;
        };
        if (!(caller.kind == MirBodyKind::Function &&
              matches(program.findFunctionInstance(caller.owner))) &&
            !(caller.kind == MirBodyKind::Lambda &&
              matches(program.findLambda(caller.owner))))
          return false;
      } else if (source.loan)
        return false;
      // This first checkpoint excludes upcasts and reference projections that
      // need additional typed adaptation proof.
      if (!place || place->id != source.place ||
          source.type != stage->info.type || place->foreignStorage ||
          std::ranges::any_of(place->projections,
                              [](const auto &projection) {
                                return projection.kind ==
                                           MirProjectionKind::RawDereference ||
                                       projection.kind ==
                                           MirProjectionKind::RawIndex;
                              }) ||
          place->type != formal.arguments.front() ||
          (mutableBorrow && place->access != AccessMode::Mutable) ||
          (actual.type != formal &&
           !(role == MirCallInputRole::Receiver && actual.type == place->type)))
        return false;
    } else {
      if (actual.type != formal || source.type != formal)
        return false;
      switch (stage->callInputKind) {
      case HirCallInputKind::Value:
        if (source.kind != MirOperandKind::Value &&
            source.kind != MirOperandKind::Constant)
          return false;
        break;
      case HirCallInputKind::CopyValue:
        if (source.kind != MirOperandKind::Copy)
          return false;
        break;
      case HirCallInputKind::MoveValue:
        if (source.kind != MirOperandKind::Move)
          return false;
        break;
      default:
        return false;
      }
      if (source.kind == MirOperandKind::Value) {
        const auto *incoming = body->findValue(source.value);
        if (!incoming || incoming->id != source.value ||
            incoming->info.type != source.type ||
            incoming->definitionBlock != block->id)
          return false;
        const MirInstruction *producer = nullptr;
        for (std::size_t i = 0; i < stagePosition; ++i)
          if (block->instructions[i].id == incoming->definition)
            producer = &block->instructions[i];
        if (!producer || producer->tombstone ||
            producer->result != source.value)
          return false;
      }
      if (source.kind == MirOperandKind::Copy ||
          source.kind == MirOperandKind::Move) {
        const auto *incoming = body->findPlace(source.place);
        if (!incoming || incoming->id != source.place ||
            incoming->type != source.type || incoming->foreignStorage ||
            std::ranges::any_of(
                incoming->projections, [](const auto &projection) {
                  return projection.kind == MirProjectionKind::RawDereference ||
                         projection.kind == MirProjectionKind::RawIndex;
                }))
          return false;
      }
    }
    observed.occurrences.push_back({role, index, formal, stage->id,
                                    actual.value, stage->callInputKind, source,
                                    access});
    return true;
  };
  const bool hasReceiver =
      !contract->inputs.empty() &&
      contract->inputs.front().source == AsyncTaskInput::Source::Receiver;
  if (hasReceiver != bool(call->receiver))
    return std::nullopt;
  if (hasReceiver && !bind(*call->receiver, MirCallInputRole::Receiver, 0,
                           contract->inputs.front().type))
    return std::nullopt;
  for (std::size_t i = 0; i < parameters.size(); ++i)
    if (!bind(call->operands[i], MirCallInputRole::Argument, i, parameters[i]))
      return std::nullopt;
  // No live preparation belonging to this call can be dropped from the map.
  for (const auto &one : body->blocks)
    for (const auto &instruction : one.instructions)
      if (!instruction.tombstone &&
          instruction.kind == MirInstructionKind::CallInput &&
          instruction.callSite == call->callSite &&
          !stages.contains(instruction.id))
        return std::nullopt;
  for (const auto &input : contract->inputs) {
    const std::size_t index = input.source == AsyncTaskInput::Source::Receiver
                                  ? 0
                                  : input.parameter + std::size_t(hasReceiver);
    if (index >= observed.occurrences.size() ||
        observed.occurrences[index].formal != input.type ||
        observed.occurrences[index].borrowedAccess != input.access)
      return std::nullopt;
    observed.retained.push_back(index);
  }
  return observed;
}
} // namespace lang::mir_detail
