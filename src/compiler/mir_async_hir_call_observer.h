#pragma once
#include "mir_async_call_observer.h"

namespace lang::mir_detail {

// Reconstruct a bounded ordinary source place; never trust its cached key
// alone. Dynamic indexing, globals, temporaries, loan/value roots and base
// adjustment need their own correspondence proof and deliberately have no
// result here.
inline std::optional<PlaceKey> asyncSourcePlace(const HirBody &hir,
                                                const MirPlace &place) {
  if (!hir.placeDomain.snapshot || !hir.placeDomain.body)
    return std::nullopt;
  PlaceKey key{.domain = hir.placeDomain};
  if (place.root == MirPlaceRootKind::Binding) {
    const HirBinding *binding = nullptr;
    for (const auto &candidate : hir.bindings)
      if (candidate.id == place.binding) {
        if (binding)
          return std::nullopt;
        binding = &candidate;
      }
    if (!binding || !binding->info.symbol ||
        (place.symbol && place.symbol != binding->info.symbol))
      return std::nullopt;
    key.root = binding->info.symbol;
  } else if (place.root == MirPlaceRootKind::This) {
    key.receiver = true;
  } else {
    return std::nullopt;
  }
  for (const auto &projection : place.projections) {
    if (projection.index || projection.selection ||
        (projection.kind != MirProjectionKind::Index &&
         projection.constantIndex))
      return std::nullopt;
    switch (projection.kind) {
    case MirProjectionKind::Field:
      if (!projection.field)
        return std::nullopt;
      key.projections.push_back(
          {.kind = PlaceProjectionKind::Field, .field = projection.field});
      break;
    case MirProjectionKind::Dereference:
      key.projections.push_back({.kind = PlaceProjectionKind::Dereference});
      break;
    case MirProjectionKind::Index:
      if (!projection.constantIndex)
        return std::nullopt;
      key.projections.push_back({.kind = PlaceProjectionKind::ConstantIndex,
                                 .index = *projection.constantIndex});
      break;
    default:
      return std::nullopt;
    }
  }
  if (!place.key || *place.key != key)
    return std::nullopt;
  return key;
}

// Independent HIR correspondence for the narrow MIR observer's occurrences.
// Requires verified HIR and MIR from one lowering snapshot. Still not a body,
// liveness, scheduling or cleanup certificate; no checker authority consumes
// it.
inline std::optional<AsyncRampCall>
observeAsyncRampCallFromHir(const HirProgram &hir, const MirProgram &mir,
                            MirBodyAddress caller, MirInstructionId id) {
  auto observed = observeDirectAsyncRampCall(mir, caller, id);
  if (!observed)
    return std::nullopt;
  const HirBody *source = nullptr;
  if (caller.kind == MirBodyKind::Function) {
    const auto *h = hir.findFunctionInstance(caller.owner);
    const auto *m = mir.findFunctionInstance(caller.owner);
    if (!h || !m || h->id != caller.owner || h->declaration != m->declaration ||
        h->parameterTypes != m->parameterTypes ||
        h->typeArguments != m->typeArguments ||
        h->valueArguments != m->valueArguments ||
        h->parameterBindings != m->parameterBindings || h->owner != m->owner ||
        h->returnType != m->returnType)
      return std::nullopt;
    source = &h->body;
  } else if (caller.kind == MirBodyKind::Lambda) {
    const auto *h = hir.findLambda(caller.owner);
    const auto *m = mir.findLambda(caller.owner);
    if (!h || !m || h->id != caller.owner || h->declaration != m->declaration ||
        h->type != m->type || h->parameterTypes != m->parameterTypes ||
        h->parameterBindings != m->parameterBindings ||
        h->capability != m->capability)
      return std::nullopt;
    source = &h->body;
  } else
    return std::nullopt;
  const auto *body = findMirBody(mir, caller);
  if (!body || !source->placeDomain.snapshot || !source->placeDomain.body ||
      source->placeDomain != body->placeDomain)
    return std::nullopt;
  const MirInstruction *call = nullptr;
  for (const auto &block : body->blocks)
    for (const auto &instruction : block.instructions)
      if (instruction.id == id)
        call = &instruction;
  if (!call)
    return std::nullopt;
  const auto *written = source->findValue(call->hirValue);
  if (!written || written->id != call->hirValue ||
      written->kind != HirValueKind::Call || !written->callPlan ||
      !written->callPlan->designatedOrder.empty() ||
      written->functionTarget != call->functionTarget ||
      written->lambdaTarget != call->lambdaTarget ||
      written->dispatch != CallDispatch::Static || written->nativeCalleeType ||
      written->functionPointerFunctionTarget ||
      written->functionPointerLambdaTarget ||
      written->info.type != call->info.type ||
      written->parameterTypes != call->parameterTypes ||
      written->callPlan->arguments.size() != call->operands.size() ||
      bool(written->callPlan->receiver) != bool(call->receiver))
    return std::nullopt;
  // Targets must be present in this verified paired snapshot; imported or
  // omitted HIR cannot be inferred from a matching numeric MIR id alone.
  if (call->functionTarget) {
    const auto *h = hir.findFunctionInstance(*call->functionTarget);
    const auto *m = mir.findFunctionInstance(*call->functionTarget);
    if (!h || !m || h->id != m->id || h->declaration != m->declaration ||
        h->bodyOmitted || m->definitionKind != MirDefinitionKind::Source ||
        !h->async || h->asyncResultType != observed->contract.resultType ||
        h->returnType != m->returnType ||
        h->parameterTypes != m->parameterTypes ||
        h->typeArguments != m->typeArguments ||
        h->valueArguments != m->valueArguments ||
        h->parameterBindings != m->parameterBindings || h->owner != m->owner ||
        h->staticMember != m->staticMember ||
        h->receiverMutability != m->receiverMutability)
      return std::nullopt;
  } else if (call->lambdaTarget) {
    const auto *h = hir.findLambda(*call->lambdaTarget);
    const auto *m = mir.findLambda(*call->lambdaTarget);
    if (!h || !m || h->id != m->id || h->declaration != m->declaration ||
        !h->async || h->asyncResultType != observed->contract.resultType ||
        h->returnType != m->returnType || h->type != m->type ||
        h->parameterTypes != m->parameterTypes ||
        h->parameterBindings != m->parameterBindings ||
        h->capability != m->capability)
      return std::nullopt;
  } else
    return std::nullopt;
  const auto &plan = *written->callPlan;
  for (const auto &occurrence : observed->occurrences) {
    HirValueId inputId = 0;
    HirCallInputKind kind = HirCallInputKind::Value;
    bool defaultArgument = false;
    if (occurrence.role == MirCallInputRole::Receiver) {
      if (!plan.receiver)
        return std::nullopt;
      inputId = plan.receiver->value;
      kind = plan.receiver->kind;
      if (plan.receiver->type != occurrence.formal &&
          (occurrence.formal.kind != SemanticType::Reference ||
           occurrence.formal.arguments.size() != 1 ||
           plan.receiver->type != occurrence.formal.arguments.front()))
        return std::nullopt;
    } else {
      if (occurrence.parameter >= plan.arguments.size())
        return std::nullopt;
      const auto &argument = plan.arguments[occurrence.parameter];
      if (argument.parameterIndex != occurrence.parameter ||
          argument.parameterType != occurrence.formal)
        return std::nullopt;
      inputId = argument.value;
      kind = argument.kind;
      defaultArgument = argument.defaultArgument;
    }
    const auto *input = source->findValue(inputId);
    const auto *value = body->findValue(occurrence.value);
    const MirInstruction *stage = nullptr;
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions)
        if (instruction.id == occurrence.stage)
          stage = &instruction;
    if (!input || input->id != inputId || !stage ||
        stage->hirValue != inputId || !value || value->id != occurrence.value ||
        value->sourceValue != inputId || kind != occurrence.preparation ||
        stage->defaultArgument != defaultArgument)
      return std::nullopt;
    if (occurrence.role == MirCallInputRole::Receiver &&
        plan.receiver->type != stage->info.type)
      return std::nullopt;
    // First checkpoint: material source places only. SSA expressions and
    // literals require independent producer semantics, not just source tags.
    const auto &actual = occurrence.source;
    if (actual.kind != MirOperandKind::Loan &&
        actual.kind != MirOperandKind::BorrowRead &&
        actual.kind != MirOperandKind::BorrowWrite &&
        actual.kind != MirOperandKind::Copy &&
        actual.kind != MirOperandKind::Move)
      return std::nullopt;
    const auto *place = body->findPlace(actual.place);
    if (!place || place->id != actual.place || !input->place ||
        !input->place->valid())
      return std::nullopt;
    // A forwarded reference has one physical dereference verified by
    // observeDirectAsyncRampCall. Its semantic place is the input binding.
    const auto *origin = place;
    if (actual.kind == MirOperandKind::Loan) {
      const auto *loan = body->findLoan(actual.loan);
      if (!loan || !(origin = body->findPlace(loan->source)) || !place->key ||
          *place->key != *input->place)
        return std::nullopt;
    }
    const auto key = asyncSourcePlace(*source, *origin);
    if (!key || *key != *input->place)
      return std::nullopt;
  }
  return observed;
}
} // namespace lang::mir_detail
