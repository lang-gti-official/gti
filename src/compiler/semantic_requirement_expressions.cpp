#include "semantic_analyzer_impl.h"

#include <algorithm>

namespace lang {
namespace {
SemanticType referent(SemanticType type) {
  if (type.kind == SemanticType::Reference && type.arguments.size() == 1) {
    SemanticType value = type.arguments.front();
    return value;
  }
  return type;
}

// Reconstruct lexical type bindings from already resolved query arguments.
// No expression lookup or language policy is inferred from a public name.
void bindQueryType(const TypeRef &syntax, SemanticType type,
                   std::unordered_map<std::string, SemanticType> &bindings) {
  if (syntax.reference && type.kind == SemanticType::Reference &&
      type.arguments.size() == 1)
    type = referent(std::move(type));
  for (std::size_t index = 0; index < syntax.arrayExtents.size(); ++index) {
    if (type.kind != SemanticType::Array || type.arguments.empty())
      return;
    SemanticType element = type.arguments.front();
    type = std::move(element);
  }
  for (std::size_t index = 0; index < syntax.pointers.size(); ++index) {
    if (type.kind != SemanticType::RawPointer || type.arguments.empty())
      return;
    SemanticType pointee = type.arguments.front();
    type = std::move(pointee);
  }
  if (syntax.name.segments.size() == 1 && syntax.arguments.empty() &&
      syntax.name.last().kind == TokenKind::IDENTIFIER)
    bindings.insert_or_assign(syntax.name.last().lexeme, type);
  if (syntax.arguments.size() == type.arguments.size())
    for (std::size_t index = 0; index < syntax.arguments.size(); ++index)
      bindQueryType(syntax.arguments[index], type.arguments[index], bindings);
}

bool closedPrimitive(const SemanticType &type) {
  if (type.kind == SemanticType::Reference)
    return type.arguments.size() == 1 &&
           closedPrimitive(type.arguments.front());
  switch (type.kind) {
  case SemanticType::Int8:
  case SemanticType::Int16:
  case SemanticType::Int32:
  case SemanticType::Int64:
  case SemanticType::UInt8:
  case SemanticType::UInt16:
  case SemanticType::UInt32:
  case SemanticType::UInt64:
  case SemanticType::Float:
  case SemanticType::Double:
  case SemanticType::Bool:
  case SemanticType::Char:
  case SemanticType::Void:
    return true;
  default:
    return false;
  }
}

// This is cache eligibility, not a second expression checker. Only operations
// on the query's own primitive parameters qualify; ordinary analysis supplies
// the first proof, including operator legality, mutability and exact result.
bool primitiveQueryExpression(const Expr *expression,
                              const MemberRequirement &query) {
  if (const auto *variable = exprAs<Variable>(expression))
    return std::any_of(query.bindings().begin(), query.bindings().end(),
                       [&](const Token &binding) {
                         return binding.lexeme == variable->name().lexeme;
                       });
  if (const auto *group = exprAs<Grouping>(expression))
    return primitiveQueryExpression(group->expression().get(), query);
  if (const auto *unary = exprAs<Unary>(expression))
    return primitiveQueryExpression(unary->right().get(), query);
  if (const auto *binary = exprAs<Binary>(expression))
    return primitiveQueryExpression(binary->left().get(), query) &&
           primitiveQueryExpression(binary->right().get(), query);
  return false;
}
} // namespace

auto SemanticVisitor::Impl::collectIterationRequirementTypeArguments(
    const MemberRequirement &query, std::vector<const TypeRef *> &types)
    -> void {
  const auto *loop = stmtAs<RangeForStmt>(query.iteration().get());
  const auto *body = loop ? stmtAs<BlockStmt>(loop->sourceBody()) : nullptr;
  if (body)
    for (const auto &statement : body->statements())
      if (const auto *check = stmtAs<StaticAssertDecl>(statement.get()))
        collectRequirementTypeArguments(check->condition().get(), types);
}

auto SemanticVisitor::Impl::collectRequirementTypeArguments(
    const Expr *expression, std::vector<const TypeRef *> &types) -> void {
  // Keep the same pre-order as Parser::collectRequirementTypes: applied
  // requirement arguments carry these types after parameters and the result.
  if (const auto *call = exprAs<Call>(expression)) {
    for (const auto &argument : call->typeArguments())
      types.push_back(&argument);
    collectRequirementTypeArguments(call->callee().get(), types);
    for (const auto &argument : call->arguments())
      collectRequirementTypeArguments(argument.get(), types);
  } else if (const auto *binary = exprAs<Binary>(expression)) {
    collectRequirementTypeArguments(binary->left().get(), types);
    collectRequirementTypeArguments(binary->right().get(), types);
  } else if (const auto *assignment = exprAs<Assign>(expression)) {
    collectRequirementTypeArguments(assignment->value().get(), types);
  } else if (const auto *logical = exprAs<Logical>(expression)) {
    collectRequirementTypeArguments(logical->left().get(), types);
    collectRequirementTypeArguments(logical->right().get(), types);
  } else if (const auto *conditional = exprAs<ConditionalExpr>(expression)) {
    collectRequirementTypeArguments(conditional->condition().get(), types);
    collectRequirementTypeArguments(conditional->thenExpression().get(), types);
    collectRequirementTypeArguments(conditional->elseExpression().get(), types);
  } else if (const auto *conversion = exprAs<Conversion>(expression)) {
    types.push_back(&conversion->targetType());
    collectRequirementTypeArguments(conversion->value().get(), types);
  } else if (const auto *layout = exprAs<LayoutQuery>(expression)) {
    types.push_back(&layout->type());
  } else if (const auto *qualified = exprAs<QualifiedName>(expression)) {
    if (qualified->ownerType())
      types.push_back(&*qualified->ownerType());
  } else if (const auto *index = exprAs<Index>(expression)) {
    collectRequirementTypeArguments(index->object().get(), types);
    collectRequirementTypeArguments(index->index().get(), types);
  } else if (const auto *unary = exprAs<Unary>(expression)) {
    collectRequirementTypeArguments(unary->right().get(), types);
  } else if (const auto *group = exprAs<Grouping>(expression)) {
    collectRequirementTypeArguments(group->expression().get(), types);
  } else if (const auto *get = exprAs<Get>(expression)) {
    collectRequirementTypeArguments(get->object().get(), types);
  } else if (const auto *test = exprAs<ConceptTest>(expression)) {
    for (const auto &argument : test->application().arguments)
      types.push_back(&argument);
  } else if (const auto *query = exprAs<MemberRequirement>(expression)) {
    if (!query->isExpressionRequirement())
      types.push_back(&query->receiver());
    for (const auto &parameter : query->parameters())
      types.push_back(&parameter);
    if (!query->inferredResult())
      types.push_back(&query->result());
    collectRequirementTypeArguments(query->expression().get(), types);
    collectIterationRequirementTypeArguments(*query, types);
  }
}

SemanticVisitor::Impl::UnevaluatedWorker::~UnevaluatedWorker() {
  if (!impl || !idleCatalogs)
    return;
  // Only the sealed declaration tables survive. In particular a new
  // predicate still constructs its own worker, visibility sets and delta.
  const auto recycle = [&](SemanticCatalog &source) {
    if (source.sealed && idleCatalogs->size() < 4) {
      source.assertUnchangedSinceSeal();
      idleCatalogs->push_back(std::move(source));
    }
  };
  recycle(impl->catalog);
  if (impl->stagedWorker.impl)
    recycle(impl->stagedWorker.impl->catalog);
  for (auto &spare : impl->idleQueryCatalogs)
    recycle(spare);
}

auto SemanticVisitor::Impl::takeIdleQueryCatalog() const
    -> std::optional<SemanticCatalog> {
  if (!catalog.sealed)
    return std::nullopt;
  while (!idleQueryCatalogs.empty()) {
    auto &candidate = idleQueryCatalogs.back();
    if (&candidate.callables() == &catalog.callables() &&
        candidate.sealedShape == catalog.sealedShape) {
      auto result = std::move(candidate);
      idleQueryCatalogs.pop_back();
      return result;
    }
    idleQueryCatalogs.pop_back();
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::unevaluatedExpressionWorker(
    const SemanticModel *publishedBase) const -> UnevaluatedWorker {
  auto worker = std::make_unique<Impl>(
      target, sourceGraph, false, nullptr, sources, RawPointerAuditMode::Off,
      false, trustedBodies, sourceDebugProfile, compileLimits);
  worker->nativeBorrowCheck = nativeConstants();
  if (workMetrics != nullptr)
    ++workMetrics->semanticQueryWorkers;
  // The catalog is the bulk of the request session. Once it is sealed, the
  // worker takes an idle copy of it instead of copying it with the session.
  std::optional<SemanticCatalog> workerCatalog;
  if (catalog.sealed) {
    workerCatalog = takeIdleQueryCatalog();
    if (workerCatalog) {
      if (workMetrics != nullptr)
        ++workMetrics->semanticQueryCatalogReuses;
    } else {
      workerCatalog.emplace(catalog.snapshotForInstanceAnalysis());
    }
  }
  {
    // Only while the session is copied is the caller's catalog moved aside.
    // No analysis runs meanwhile, and its callable records, which the
    // session's symbols point to, keep their addresses.
    struct SetCatalogAside {
      SemanticCatalog &caller;
      SemanticCatalog held;
      bool active;
      SetCatalogAside(SemanticCatalog &caller, bool active)
          : caller(caller), active(active) {
        if (active)
          std::swap(held, caller);
      }
      SetCatalogAside(const SetCatalogAside &) = delete;
      SetCatalogAside &operator=(const SetCatalogAside &) = delete;
      ~SetCatalogAside() {
        if (active)
          std::swap(held, caller);
      }
    };
    // A nested query suspends the caller's flow until its worker dies.
    // Give it the same copy-on-write namespace indexes as a raw audit.
    // Keep editor snapshots and registration-time forks independent.
    struct SetFlowAside {
      ValueFlowState &caller;
      ValueFlowState held;
      bool active;
      SetFlowAside(ValueFlowState &caller, bool active)
          : caller(caller), active(active) {
        static_assert(std::is_nothrow_swappable_v<ValueFlowState>);
        if (active)
          std::swap(held, caller);
      }
      SetFlowAside(const SetFlowAside &) = delete;
      SetFlowAside &operator=(const SetFlowAside &) = delete;
      ~SetFlowAside() {
        if (active)
          std::swap(held, caller);
      }
    } flow(valueFlow, workerCatalog && !publishedBase &&
                          valueFlow.namespaceSeal == catalog.sealedShape);
    SetCatalogAside aside(catalog, workerCatalog.has_value());
    // The query is logically const, but its fork temporarily suspends and
    // restores request-local expression scratch before any probe work
    // begins.
    const_cast<Impl *>(this)->copyRequestSessionForSpeculativeModel(*worker);
    if (flow.active) {
      worker->valueFlow.assignSharingNamespaces(flow.held);
      if (workMetrics && worker->valueFlow.namespaceSymbols.sharesStorage())
        ++workMetrics->semanticQueryNamespaceShares;
    }
  }
  if (workerCatalog)
    worker->catalog = std::move(*workerCatalog);
  worker->macroLookupBase = this;
  worker->nextExpansion = nextExpansion;
  worker->macroExpansionDepth = macroExpansionDepth;
  worker->macroExpandedBodies = macroExpandedBodies;
  worker->macroOutermostInvocation = macroOutermostInvocation;
  worker->macroLimitReported = macroLimitReported;
  worker->macroActiveBodies = macroActiveBodies;
  worker->semanticModel.beginSpeculativeDelta(publishedBase ? *publishedBase
                                                            : semanticModel);
  worker->semanticModel.setFunctionDemandSink(nullptr);
  worker->semanticModel.setCallJournal(nullptr);
  worker->diagnostics.clear();
  if (publishedBase) {
    // A new syntax tree lives only for this editor query. Neither its node
    // addresses nor conclusions about its body can enter the original
    // snapshot's staging, effect, borrow or layout caches.
    auto &session = worker->requestSession;
    session.constexprWork.reset();
    session.stagedConstants.reset();
    if (nativeConstants()) {
      // Its workers have to share what the lifetime check refused.
      session.stagedConstants = std::make_shared<StagedConstantResults>();
      session.stagedConstants->enabled = reuseConstantEvaluations;
      session.stagedConstants->nativeBorrowCheck = true;
    }
    session.layoutAssertionWork.reset();
    session.programConcreteEffects.reset();
    session.completeReturnQueries.reset();
    session.rawResultQueries.reset();
    session.collectingRawResult.reset();
    session.openReanalyses.reset();
    session.bodyContext = std::make_shared<BodyContext>(worker.get());
    return {std::move(worker), nullptr};
  }
  if (requestSession.openReanalyses)
    worker->requestSession.openReanalyses =
        std::make_shared<std::vector<InstanceAnalysisKey>>(
            *requestSession.openReanalyses);
  if (requestSession.programConcreteEffects)
    worker->requestSession.programConcreteEffects =
        std::make_shared<ProgramConcreteEffectState>(
            *requestSession.programConcreteEffects);
  if (const auto &queries = requestSession.completeReturnQueries)
    worker->requestSession.completeReturnQueries = queries->fork();
  if (const auto &queries = requestSession.rawResultQueries) {
    auto copy = std::make_shared<RawResultQueryState>();
    copy->depth = queries->depth;
    copy->nextIdentity = queries->nextIdentity;
    copy->hasRawGlobals = queries->hasRawGlobals;
    copy->charged = queries->charged;
    copy->deepest = queries->deepest;
    copy->runningSince = queries->runningSince;
    copy->reaching = queries->reaching;
    std::unordered_map<const RawResultQuery *, std::shared_ptr<RawResultQuery>>
        entries;
    const auto clone = [&](const std::shared_ptr<RawResultQuery> &entry) {
      auto [found, inserted] = entries.try_emplace(entry.get());
      if (inserted)
        found->second = std::make_shared<RawResultQuery>(*entry);
      return found->second;
    };
    // Only the running family's entries (and the collecting one among them)
    // are still written. Interned evidence and cached roots are complete, and
    // a root is reused only at the top level, which never charges it; share
    // them, as the independent results below.
    copy->entries = queries->entries;
    copy->cachedRoots = queries->cachedRoots;
    for (const auto &entry : queries->familyEntries)
      copy->familyEntries.push_back(clone(entry));
    // Completed independent results are immutable; share them.
    copy->independentEntries = queries->independentEntries;
    copy->reusedAt = queries->reusedAt;
    if (requestSession.collectingRawResult)
      worker->requestSession.collectingRawResult =
          clone(requestSession.collectingRawResult);
    worker->requestSession.rawResultQueries = std::move(copy);
  } else if (requestSession.collectingRawResult) {
    worker->requestSession.collectingRawResult =
        std::make_shared<RawResultQuery>(*requestSession.collectingRawResult);
  }
  // Deferred loop evidence can be shared by several pointer arguments and by
  // an active loop. Preserve those aliases within the probe, never with the
  // caller: completing speculative demand must not retire its pending use.
  std::unordered_map<const RawPointerLoopUse *,
                     std::shared_ptr<RawPointerLoopUse>>
      loopUses;
  const auto cloneLoopUse = [&](std::shared_ptr<RawPointerLoopUse> &entry) {
    if (!entry)
      return;
    auto [found, inserted] = loopUses.try_emplace(entry.get());
    if (inserted)
      found->second = std::make_shared<RawPointerLoopUse>(*entry);
    entry = found->second;
  };
  for (auto &loop : worker->valueFlow.rawPointerLoops)
    for (auto &access : loop.accesses)
      cloneLoopUse(access.deferred);
  for (auto &call : worker->requestSession.rawBorrowCallUses) {
    for (auto &argument : call.arguments)
      cloneLoopUse(argument.loopUse);
    if (call.receiver)
      cloneLoopUse(call.receiver->loopUse);
  }
  worker->expressionRequirementDepth = expressionRequirementDepth;
  worker->requirementQueryWork = requirementQueryWork;
  worker->activeRequirementQueries = activeRequirementQueries;
  worker->activePayloadComparisons = activePayloadComparisons;
  worker->requestSession.trackAssertionDiagnostics = false;
  worker->requestSession.trackedAssertionFailed = false;
  worker->requestSession.assertionDiagnostics.clear();
  // This query runs synchronously. Lend the remaining copies to any
  // nested queries until the caller resumes. Published editor probes
  // returned above and keep their own pool.
  if (workerCatalog)
    worker->idleQueryCatalogs.swap(idleQueryCatalogs);
  return {std::move(worker), &idleQueryCatalogs};
}

auto SemanticVisitor::Impl::prepareRequirementLookup(
    const std::vector<std::string> *lookupScope, SourceUnitId unit) -> void {
  // A requirement checks whether an expression is well-formed. Its reads
  // and calls do not execute as part of the surrounding initializer.
  currentProgramEffectOwner = {};
  if (lookupScope) {
    // A declaration's query cannot capture the caller's locals, generic
    // spelling, proofs, or contextual result expectations. Direct body queries
    // intentionally keep their own lexical state, isolated by the worker.
    scopes.clear();
    typeParameterScopes.clear();
    valueParameterScopes.clear();
    typePackScopes.clear();
    requirementScopes.clear();
    instanceTypeSubstitution.clear();
    instanceValueSubstitution.clear();
    requestSession.lambdaUncapturedLocals.clear();
    contextualInitializerType.reset();
    contextualInitializerExpression = nullptr;
    contextualReturnValue = nullptr;
    contextualOperatorIntegerType.reset();
    contextualCallableResult.reset();
    contextualResultUse.reset();
    currentFunctionDeclaration = nullptr;
    currentConstructorDeclaration = nullptr;
    currentReturnType = SemanticType::Unknown;
    currentNamespace = *lookupScope;
    currentClass.reset();
  }
  currentSourceUnit = unit;
}

auto SemanticVisitor::Impl::expressionRequirementFact(
    const MemberRequirement &query,
    std::span<const SemanticType> arguments) const
    -> std::optional<ExpandedStructuralRequirement> {
  if (!query.isExpressionRequirement() ||
      arguments.size() <= query.parameters().size())
    return std::nullopt;
  const auto binding = [&](const Token &name) -> std::optional<std::size_t> {
    for (std::size_t index = 0; index < query.bindings().size(); ++index)
      if (query.bindings()[index].lexeme == name.lexeme)
        return index;
    return std::nullopt;
  };
  const auto parameter =
      [&](const Expr *expression) -> std::optional<std::size_t> {
    const auto *variable = exprAs<Variable>(expression);
    return variable ? binding(variable->name()) : std::nullopt;
  };
  const Expr *expression = query.expression().get();
  bool requiresUnsafe = query.unsafeKeyword().has_value();
  while (const auto *group = exprAs<Grouping>(expression)) {
    requiresUnsafe = requiresUnsafe || group->unsafeKeyword().has_value();
    expression = group->expression().get();
  }
  ExpandedStructuralRequirement fact{.kind =
                                         StructuralConstraintKind::ReadMember,
                                     .requiresUnsafe = requiresUnsafe};
  if (const auto *loop = stmtAs<RangeForStmt>(query.iteration().get())) {
    const auto range = parameter(expression);
    // The current symbolic loop carrier has no unsafe operation bit. An
    // explicitly unsafe iteration query is therefore a concrete filter only,
    // never permission to use its operations in a safe generic body.
    if (requiresUnsafe || !range ||
        arguments[*range].kind != SemanticType::Reference)
      return std::nullopt;
    fact.kind = StructuralConstraintKind::Iteration;
    fact.mutableReceiver = loop->bindingMutability() == Mutability::Mutable &&
                           loop->bindingType().reference.has_value();
    if (fact.mutableReceiver &&
        arguments[*range].referenceAccess != AccessMode::Mutable)
      return std::nullopt;
    fact.arguments = {referent(arguments[*range])};
    if (arguments[query.parameters().size()] != SemanticType::Void)
      fact.arguments.push_back(referent(arguments[query.parameters().size()]));
    return fact;
  }
  std::optional<std::size_t> receiver;
  std::optional<OverloadedOperator> operation;
  std::vector<std::size_t> operands;
  if (const auto *binary = exprAs<Binary>(expression)) {
    receiver = parameter(binary->left().get());
    const auto right = parameter(binary->right().get());
    operation = binaryOperator(binary->oper().kind);
    if (!right)
      return std::nullopt;
    operands.push_back(*right);
  } else if (const auto *unary = exprAs<Unary>(expression)) {
    receiver = parameter(unary->right().get());
    operation = unary->oper().kind == TokenKind::PLUS_PLUS
                    ? std::optional(OverloadedOperator::PreIncrement)
                : unary->oper().kind == TokenKind::MINUS_MINUS
                    ? std::optional(OverloadedOperator::PreDecrement)
                : unary->oper().kind == TokenKind::STAR
                    ? std::optional(OverloadedOperator::Dereference)
                    : unaryValueOperator(unary->oper().kind);
  } else if (const auto *index = exprAs<Index>(expression)) {
    receiver = parameter(index->object().get());
    const auto offset = parameter(index->index().get());
    if (!offset)
      return std::nullopt;
    operation = OverloadedOperator::Subscript;
    operands.push_back(*offset);
  } else if (const auto *assignment = exprAs<Assign>(expression)) {
    if (assignment->path().segments.size() != 1)
      return std::nullopt;
    receiver = binding(assignment->name());
    operation = compoundOperator(assignment->oper().kind);
    const auto value = parameter(assignment->value().get());
    if (!operation || !value)
      return std::nullopt;
    operands.push_back(*value);
  } else if (const auto *call = exprAs<Call>(expression)) {
    // A typed call has extra selection facts not represented by the existing
    // unparameterized structural call proof. Concrete probing still supports
    // it; do not silently prove a different call in an open body.
    if (!call->typeArguments().empty())
      return std::nullopt;
    if (const auto *get = exprAs<Get>(call->callee().get())) {
      receiver = parameter(get->object().get());
      fact.memberName = get->name().lexeme;
      if (!receiver) {
        // A move in an unevaluated requirement has no recorded call yet.
        // Resolve the intrinsic, never a user function with the same name.
        const auto movedParameter =
            [&](const ExprPtr &value) -> std::optional<std::size_t> {
          const auto *move = exprAs<Call>(value.get());
          if (!move || !move->typeArguments().empty() ||
              move->arguments().size() != 1)
            return std::nullopt;
          // Concepts resolve before ordinary function registration. Use
          // declaration-site lookup and require an unambiguous intrinsic.
          if (!exprAs<QualifiedName>(move->callee().get()))
            return std::nullopt;
          const auto *target = constraintCallDeclaration(*move);
          if (!target ||
              trustedIntrinsicKind(target->sourceUnit, target->namespaceScope,
                                   target->syntax->name().lexeme) !=
                  IntrinsicKind::Move)
            return std::nullopt;
          return parameter(move->arguments().front().get());
        };
        const auto moved = movedParameter(get->object());
        if (!moved || get->access().kind != TokenKind::DOT ||
            arguments[*moved].kind == SemanticType::Reference ||
            query.inferredResult() || query.borrowedFrom() ||
            arguments[query.parameters().size()].kind ==
                SemanticType::Reference)
          return std::nullopt;
        fact.arguments = {arguments[*moved],
                          arguments[query.parameters().size()]};
        fact.consumingOperands.emplace();
        std::vector<bool> used(query.parameters().size());
        used[*moved] = true;
        for (const auto &argument : call->arguments()) {
          const auto transfer = movedParameter(argument);
          const auto bound = transfer ? transfer : parameter(argument.get());
          if (!bound || used[*bound] ||
              arguments[*bound].kind == SemanticType::Reference)
            return std::nullopt;
          used[*bound] = true;
          fact.arguments.push_back(arguments[*bound]);
          fact.consumingOperands->push_back(transfer.has_value());
        }
        return fact;
      }
    } else if (const auto bound = parameter(call->callee().get())) {
      receiver = bound;
      operation = OverloadedOperator::Call;
    } else if (const auto *target = exprAs<Variable>(call->callee().get());
               target && query.result().name.segments.size() == 1 &&
               target->name().lexeme == query.result().name.last().lexeme) {
      fact.memberName = "$construct";
      fact.arguments = {arguments[query.parameters().size()],
                        arguments[query.parameters().size()]};
    } else if (const auto *target = exprAs<Variable>(call->callee().get());
               target && !requiresUnsafe && !query.inferredResult() &&
               !query.borrowedFrom() && !macroContext(target->name()) &&
               !query.parameters().empty() &&
               call->arguments().size() == query.parameters().size() &&
               arguments.size() == query.parameters().size() + 1) {
      // This slice proves a direct call on its written read-only bindings, in
      // declaration order. Other expression shapes remain validity queries.
      for (std::size_t index = 0; index < call->arguments().size(); ++index) {
        if (parameter(call->arguments()[index].get()) != index ||
            arguments[index].kind != SemanticType::Reference ||
            arguments[index].referenceAccess != AccessMode::ReadOnly)
          return std::nullopt;
      }
      if (arguments.back().kind == SemanticType::Reference)
        return std::nullopt;
      fact.kind = StructuralConstraintKind::FreeCall;
      fact.memberName = target->name().lexeme;
      fact.arguments.assign(arguments.begin(), arguments.end());
      fact.freeCallQuery = &query;
      return fact;
    } else {
      return std::nullopt;
    }
    for (const auto &argument : call->arguments()) {
      const auto bound = parameter(argument.get());
      if (!bound)
        return std::nullopt;
      operands.push_back(*bound);
    }
  } else {
    return std::nullopt;
  }
  if (receiver) {
    // A plain owned binding cannot establish borrowed receiver access.
    if (arguments[*receiver].kind != SemanticType::Reference)
      return std::nullopt;
    fact.arguments = {referent(arguments[*receiver]),
                      arguments[query.parameters().size()]};
    // An inferred checked reference keeps its reference shape with a deferred
    // referent. An inferred borrow-carrying value is a deferred value, never a
    // reference: concrete instantiation supplies its type and dependencies.
    if (query.inferredResult())
      fact.arguments[1] =
          query.borrowedFrom() && query.result().reference
              ? SemanticType::referenceTo(SemanticType::Unknown,
                                          query.result().referenceMutability
                                              ? AccessMode::Mutable
                                              : AccessMode::ReadOnly)
              : SemanticType::Unknown;
    fact.mutableReceiver =
        arguments[*receiver].kind == SemanticType::Reference &&
        arguments[*receiver].referenceAccess == AccessMode::Mutable;
  } else if (fact.memberName != "$construct") {
    return std::nullopt;
  }
  if (operation)
    fact.memberName = operatorFunctionName(*operation);
  if (fact.memberName.empty())
    return std::nullopt;
  for (const auto operand : operands)
    fact.arguments.push_back(arguments[operand]);
  if (query.borrowedFrom()) {
    const auto origin = binding(*query.borrowedFrom());
    const auto &result = fact.arguments[1];
    // A checked reference result states its access in its type. A
    // borrow-carrying value's access belongs to its carrier type, whose
    // stored references may not be resolved while concepts are declared;
    // the open-body consumer checks that access against the origin.
    if (!receiver || !origin ||
        arguments[*origin].kind != SemanticType::Reference ||
        (result.kind == SemanticType::Reference &&
         result.referenceAccess == AccessMode::Mutable &&
         arguments[*origin].referenceAccess != AccessMode::Mutable))
      return std::nullopt;
    if (*origin == *receiver) {
      fact.borrowSource = 0;
    } else {
      const auto found = std::find(operands.begin(), operands.end(), *origin);
      if (found == operands.end())
        return std::nullopt;
      fact.borrowSource =
          2 + static_cast<std::size_t>(found - operands.begin());
    }
  }
  return fact;
}

auto SemanticVisitor::Impl::chargeRequirementQueryTypes(
    std::span<const SemanticType> arguments) const -> bool {
  // Depth alone does not bound queries whose argument doubles at each step.
  // Unevaluated workers share this root query's monotonically charged budget.
  if (expressionRequirementDepth == 0 || !requirementQueryWork)
    requirementQueryWork = std::make_shared<std::size_t>(0);
  const auto charge = [&](const auto &self, const SemanticType &type) -> bool {
    if (++*requirementQueryWork > 16384)
      return false;
    for (const auto &argument : type.arguments)
      if (!self(self, argument))
        return false;
    return true;
  };
  return std::all_of(arguments.begin(), arguments.end(),
                     [&](const auto &type) { return charge(charge, type); });
}

auto SemanticVisitor::Impl::requirementQueryIdentity(
    const void *syntax, std::span<const SemanticType> arguments) const
    -> ActiveRequirementQuery {
  ActiveRequirementQuery identity{
      .syntax = syntax,
      .arguments = {arguments.begin(), arguments.end()},
      .types = instanceTypeSubstitution,
      .values = instanceValueSubstitution};
  return identity;
}

// A pending body the query needs is completed by the context's owner and
// the query repeated (withBodyDemands), never analysed privately.
auto SemanticVisitor::Impl::expressionRequirementSatisfied(
    const MemberRequirement &query,
    std::span<const SemanticType> inputArguments, std::string *reason,
    const std::vector<std::string> *lookupScope,
    SemanticConstraintGuidance *guidance, FunctionId *selectedFreeCall) const
    -> bool {
  return constraintQueryAttempts(reason, guidance, [&] {
    if (selectedFreeCall)
      *selectedFreeCall = 0;
    return expressionRequirementSatisfiedOnce(
        query, inputArguments, reason, lookupScope, guidance, selectedFreeCall);
  });
}

auto SemanticVisitor::Impl::expressionRequirementSatisfiedOnce(
    const MemberRequirement &query,
    std::span<const SemanticType> inputArguments, std::string *reason,
    const std::vector<std::string> *lookupScope,
    SemanticConstraintGuidance *guidance, FunctionId *selectedFreeCall) const
    -> bool {
  if (!chargeRequirementQueryTypes(inputArguments)) {
    if (reason)
      *reason = "Expression requirements exceed the 16384-node type-expansion "
                "budget.";
    return false;
  }
  // A constraint on a forwarded open pack is universally quantified over
  // its elements. Probe one symbolic element with that pack's identity and
  // established facts, not a runtime pack value. Ordinary expressions outside
  // this unevaluated query retain all pack-expansion restrictions.
  const auto elementType = [](const auto &self,
                              SemanticType type) -> SemanticType {
    if (type.kind == SemanticType::TypePack && !type.concretePack)
      return SemanticType::typeParameter(type.genericParameterId);
    for (auto &argument : type.arguments)
      argument = self(self, std::move(argument));
    return type;
  };
  std::vector<SemanticType> elementArguments;
  elementArguments.reserve(inputArguments.size());
  for (const auto &argument : inputArguments)
    elementArguments.push_back(elementType(elementType, argument));
  const std::span<const SemanticType> arguments(elementArguments);
  const auto reject = [&](std::string message) {
    if (reason)
      *reason = std::move(message);
    return false;
  };
  if (arguments.size() <= query.parameters().size())
    return reject("The required expression has unresolved parameter types.");
  std::vector<const TypeRef *> extraTypes;
  collectRequirementTypeArguments(query.expression().get(), extraTypes);
  collectIterationRequirementTypeArguments(query, extraTypes);
  if (arguments.size() != query.parameters().size() + 1 + extraTypes.size())
    return reject(
        "The required expression has incomplete explicit type arguments.");
  const bool cacheable =
      !selectedFreeCall && !query.inferredResult() && !query.borrowedFrom() &&
      !query.iteration() && !macroContext(query.keyword()) &&
      std::all_of(arguments.begin(), arguments.end(), closedPrimitive) &&
      primitiveQueryExpression(query.expression().get(), query);
  if (cacheable) {
    const auto cached = primitiveRequirementProofs.find(&query);
    if (cached != primitiveRequirementProofs.end())
      for (const auto &proof : cached->second)
        if (std::equal(arguments.begin(), arguments.end(), proof.begin(),
                       proof.end()))
          return true;
  }
  if (std::any_of(arguments.begin(), arguments.end(),
                  containsOpenTypeParameter)) {
    const auto wanted = expressionRequirementFact(query, arguments);
    const auto *loop = stmtAs<RangeForStmt>(query.iteration().get());
    const auto *body = loop ? stmtAs<BlockStmt>(loop->sourceBody()) : nullptr;
    // An iteration fact proves that the loop can bind its element, not that
    // additional checks inside this particular query succeed.
    if (wanted && (!body || body->statements().empty()))
      for (const auto &active : activeStructuralRequirements())
        if (active.kind == wanted->kind &&
            (wanted->kind != StructuralConstraintKind::FreeCall ||
             (active.freeCallQuery == &query && lookupScope &&
              active.freeCallScope == *lookupScope)) &&
            active.arguments == wanted->arguments &&
            active.memberName == wanted->memberName &&
            active.mutableReceiver == wanted->mutableReceiver &&
            active.consumingOperands == wanted->consumingOperands &&
            active.borrowSource == wanted->borrowSource &&
            (wanted->requiresUnsafe || !active.requiresUnsafe))
          return true;
    // Ordinary symbolic analysis can also prove built-in operations from
    // classification facts (for example integer comparisons). Do not invent
    // an operation from the query being asked: only the enclosing worker's
    // existing constraints participate, and concrete instances recheck it.
  }
  ActiveRequirementQuery identity = requirementQueryIdentity(&query, arguments);
  if (std::find(activeRequirementQueries.begin(),
                activeRequirementQueries.end(),
                identity) != activeRequirementQueries.end())
    return reject("Expression requirements contain a recursive query cycle.");
  if (expressionRequirementDepth >= 64)
    return reject(
        "Expression requirements exceed the 64-query recursion limit.");
  ++expressionRequirementDepth;
  activeRequirementQueries.push_back(std::move(identity));
  struct PopDepth {
    std::size_t &depth;
    std::vector<ActiveRequirementQuery> &active;
    ~PopDepth() {
      active.pop_back();
      --depth;
    }
  } pop{expressionRequirementDepth, activeRequirementQueries};
  auto worker = unevaluatedExpressionWorker();
  std::unordered_map<std::string, SemanticType> bindings;
  for (std::size_t index = 0; index < query.parameters().size(); ++index)
    bindQueryType(query.parameters()[index], arguments[index], bindings);
  if (!query.inferredResult())
    bindQueryType(query.result(), arguments[query.parameters().size()],
                  bindings);
  for (std::size_t index = 0; index < extraTypes.size(); ++index)
    bindQueryType(*extraTypes[index],
                  arguments[query.parameters().size() + 1 + index], bindings);
  worker->prepareRequirementLookup(lookupScope, sourceUnitFor(query.keyword()));
  // Declaration lookup must not capture caller scopes, but substituted type
  // arguments still carry their proven primitive facts. Preserve those facts
  // explicitly rather than lending the query the caller's entire requires
  // clause or allowing it to assume its own desired expression.
  auto &retained = worker->requestSession.queryArgumentConstraints;
  const auto retainArgumentFacts = [&](const auto &self,
                                       const SemanticType &type) -> void {
    if (type.kind == SemanticType::TypeParameter)
      retained[type.genericParameterId] |= constraintOf(type);
    for (const auto &argument : type.arguments)
      self(self, argument);
  };
  for (const auto &argument : arguments)
    retainArgumentFacts(retainArgumentFacts, argument);
  worker->typeParameterScopes.push_back(std::move(bindings));
  worker->typePackScopes.emplace_back();
  worker->beginScope();
  if (!query.parameters().empty() && macroContext(query.keyword())) {
    // Caller syntax retains its independent macro lookup domain. Admit only
    // the query's newly introduced frame in addition to that domain's original
    // caller range, never the macro-local frames between them. Frame identity
    // prevents this permission from surviving a fresh callable scope stack.
    auto &scope = worker->scopes.back();
    scope.identity = std::make_shared<ScopeIdentity>();
    const MacroLookupContext::ScopeOverlay overlay{worker->scopes.size() - 1,
                                                   scope.identity};
    AstCloneOptions inspection;
    inspection.token = [&](const Token &token) {
      if (const auto *context = worker->macroContext(token)) {
        MacroLookupContext local = *context;
        if (std::none_of(local.queryScopes.begin(), local.queryScopes.end(),
                         [&](const auto &entry) {
                           return entry.identity == overlay.identity;
                         }))
          local.queryScopes.push_back(overlay);
        worker->macroLookup.insert_or_assign(token.expansion, std::move(local));
      }
      return token;
    };
    (void)cloneExpr(*query.expression(), 0, inspection);
    if (query.iteration())
      (void)cloneStmt(*query.iteration(), 0, inspection);
  }
  worker->unsafeDepth = query.unsafeKeyword() ? 1 : 0;
  if (!worker->valueFlow.extendBody(worker->catalog) && workMetrics != nullptr)
    ++workMetrics->semanticQueryNamespaceReuses;
  std::vector<SymbolId> parameterIdentities;
  for (std::size_t index = 0; index < query.parameters().size(); ++index) {
    const auto &binding = query.bindings()[index];
    Symbol symbol;
    symbol.type = arguments[index];
    symbol.declaration = binding;
    symbol.sourceUnit = sourceUnitFor(binding);
    symbol.assignable = symbol.type.kind == SemanticType::Reference &&
                        symbol.type.referenceAccess == AccessMode::Mutable;
    symbol.bindingKind = SemanticBindingKind::Parameter;
    symbol.toolingSymbol = worker->recordToolingSymbol(
        binding, SymbolKind::RequirementParameter, binding.lexeme, symbol.type);
    parameterIdentities.push_back(symbol.toolingSymbol);
    worker->scopes.back().emplace(binding.lexeme, std::move(symbol));
  }
  if (const auto *loop = stmtAs<RangeForStmt>(query.iteration().get())) {
    // Query bindings and the loop's synthetic owners are local even when the
    // requirement is declared at namespace scope. No executable function or
    // caller-owned state is published by this isolated worker.
    worker->functionDepth = std::max<std::size_t>(worker->functionDepth, 1);
    worker->analyze(query.iteration());
    for (const auto &diagnostic : worker->diagnostics)
      if (diagnostic.severity == DiagnosticSeverity::Error) {
        if (guidance)
          guidance->retain(diagnostic.hints);
        return reject(diagnostic.message);
      }
    const auto *iteration = worker->semanticModel.findRangeIteration(*loop);
    const auto &required = arguments[query.parameters().size()];
    if (!iteration || (required != SemanticType::Void &&
                       iteration->elementType != referent(required)))
      return reject("The range does not have the exact required element type.");
    return true;
  }
  const SemanticType actual = worker->analyze(query.expression());
  if (worker->semanticModel.requiresNativeObjectLayout())
    semanticModel.requireNativeObjectLayout();
  for (const auto &diagnostic : worker->diagnostics)
    if (diagnostic.severity == DiagnosticSeverity::Error) {
      if (guidance)
        guidance->retain(diagnostic.hints);
      return reject(diagnostic.message);
    }
  if (query.inferredResult() && actual == SemanticType::Unknown)
    return reject("The expression's operation remains unresolved. An inferred "
                  "result does not prove an unresolved compound operation.");
  // `-> auto<x>` infers a borrow-carrying value; `-> auto&`
  // infers a checked reference's referent.
  const bool inferredCarrier = query.inferredResult() && query.borrowedFrom() &&
                               !query.result().reference;
  const auto required =
      inferredCarrier ? actual
      : query.inferredResult() && query.borrowedFrom()
          ? SemanticType::referenceTo(actual, query.result().referenceMutability
                                                  ? AccessMode::Mutable
                                                  : AccessMode::ReadOnly)
          : arguments[query.parameters().size()];
  if (query.borrowedFrom()) {
    const auto origin =
        std::find_if(query.bindings().begin(), query.bindings().end(),
                     [&](const Token &binding) {
                       return binding.lexeme == query.borrowedFrom()->lexeme;
                     });
    if (origin == query.bindings().end())
      return reject("The borrow origin is not a requirement parameter.");
    const auto index =
        static_cast<std::size_t>(origin - query.bindings().begin());
    if (required.kind != SemanticType::Reference)
      return borrowedCarrierResultSatisfied(*worker, query, actual, required,
                                            arguments[index],
                                            parameterIdentities[index], reason);
    if (required.arguments.size() != 1 ||
        arguments[index].kind != SemanticType::Reference)
      return reject("A borrowed requirement result needs a checked reference "
                    "result and a borrowed parameter origin.");
    const auto *info =
        worker->semanticModel.findExpression(*query.expression());
    if (actual != required.arguments.front() || !info ||
        info->category != ValueCategory::Place ||
        info->access != required.referenceAccess)
      return reject("The expression does not produce the exact required "
                    "checked reference access and referent.");
    if (required.referenceAccess == AccessMode::Mutable &&
        arguments[index].referenceAccess != AccessMode::Mutable)
      return reject("A mutable result requires a mutable borrowed origin.");
    const auto places = worker->loanPlaces(query.expression());
    if (places.empty() || parameterIdentities[index] == 0 ||
        std::any_of(places.begin(), places.end(),
                    [&](const SemanticLoanPlace &place) {
                      return !place.valid() || place.receiver ||
                             place.root != parameterIdentities[index];
                    }))
      return reject("The checked result is not borrowed from the named "
                    "requirement parameter.");
    // A selected signature may name several suppliers. The result may be any
    // of them, so each one must belong to the named parameter.
    const Expr *selected = query.expression().get();
    while (const auto *group = exprAs<Grouping>(selected))
      selected = group->expression().get();
    if (const auto *call = exprAs<Call>(selected)) {
      const auto suppliedElsewhere =
          [&](const std::vector<std::size_t> &suppliers) {
            return std::any_of(
                suppliers.begin(), suppliers.end(), [&](std::size_t supplier) {
                  if (supplier >= call->arguments().size())
                    return true;
                  const auto sources =
                      worker->loanPlaces(call->arguments()[supplier]);
                  return sources.empty() ||
                         std::any_of(sources.begin(), sources.end(),
                                     [&](const SemanticLoanPlace &place) {
                                       return place.receiver ||
                                              place.root !=
                                                  parameterIdentities[index];
                                     });
                });
          };
      const auto *function = worker->semanticModel.findCall(*call);
      const auto *invoked = worker->semanticModel.findOperator(*call);
      if ((function != nullptr && function->argumentReceiver == nullptr &&
           suppliedElsewhere(function->borrowArguments)) ||
          (invoked != nullptr && suppliedElsewhere(invoked->borrowArguments)))
        return reject("The checked result may also borrow another argument "
                      "than the named requirement parameter.");
    }
    return true;
  }
  if (query.inferredResult())
    return true;
  // Call expressions expose their referent as the ordinary expression type.
  // That value-facing view must not erase a selected declaration's borrowed
  // result when proving an exact owned-result requirement.
  if (required.kind == SemanticType::Reference)
    return reject("A reference result must name the parameter it borrows: bind "
                  "a region on that parameter and repeat it on the result, as "
                  "in 'requires(F& call, mut T&<a> value) { { call(value) } -> "
                  "mut U&<a>; }'.");
  const Expr *resultExpression = query.expression().get();
  while (const auto *group = exprAs<Grouping>(resultExpression))
    resultExpression = group->expression().get();
  const auto borrowedResult = [](const auto *resolved) {
    return resolved && (resolved->returnType.kind == SemanticType::Reference ||
                        resolved->borrowOrigin != BorrowOriginKind::None);
  };
  if (borrowedResult(worker->semanticModel.findOperator(*resultExpression)))
    return reject(
        "The selected operation returns a borrow, not an owned result.");
  if (const auto *call = exprAs<Call>(resultExpression);
      call && (borrowedResult(worker->semanticModel.findCall(*call)) ||
               borrowedResult(worker->semanticModel.findLambdaCall(*call))))
    return reject("The selected call returns a borrow, not an owned result.");
  if (actual != required)
    return reject(
        "The expression does not have the exact required owned result type.");
  if (actual.kind == SemanticType::Reference ||
      worker->containsBorrowedState(actual))
    return reject("An unannotated result must be owned and non-borrowed; name "
                  "a borrow-carrying result's origin with a region, as in "
                  "'-> int&<parameter>'.");
  if (selectedFreeCall) {
    const auto *call = exprAs<Call>(resultExpression);
    const auto *selected =
        call ? worker->semanticModel.findCall(*call) : nullptr;
    if (selected && selected->declaration && selected->function != 0 &&
        selected->intrinsic == IntrinsicKind::None &&
        selected->declaration->genericParameters().empty() &&
        selected->declaration->parameters().size() ==
            call->arguments().size() &&
        std::ranges::equal(selected->parameterTypes,
                           arguments.first(query.parameters().size()))) {
      *selectedFreeCall = selected->function;
    }
  }
  if (cacheable && primitiveRequirementProofCount < 1024) {
    primitiveRequirementProofs[&query].emplace_back(arguments.begin(),
                                                    arguments.end());
    ++primitiveRequirementProofCount;
  }
  return true;
}

auto SemanticVisitor::Impl::borrowedCarrierResultSatisfied(
    Impl &worker, const MemberRequirement &query, const SemanticType &actual,
    const SemanticType &required, const SemanticType &origin,
    SymbolId originIdentity, std::string *reason) -> bool {
  const auto reject = [&](std::string message) {
    if (reason)
      *reason = std::move(message);
    return false;
  };
  // The same origin rule as a checked reference result, applied to the
  // dependencies a binding of this value retains. Whether a type carries
  // borrowed state is the general type trait, never a type's spelling.
  if (origin.kind != SemanticType::Reference)
    return reject("A borrow-carrying requirement result needs a borrowed "
                  "parameter origin.");
  // A place exposes its referent as the expression type; it is a reference
  // to a carrier, not a carrier value, and has its own checked form.
  const auto *info = worker.semanticModel.findExpression(*query.expression());
  if (!info || info->category == ValueCategory::Place)
    return reject("The expression designates an existing borrow-carrying "
                  "object, not a new value; require it as a checked "
                  "reference result.");
  if (actual != required)
    return reject("The expression does not have the exact required "
                  "borrow-carrying result type.");
  if (!worker.containsBorrowedState(required))
    return reject("The required result carries no borrowed state; an owned "
                  "result is named without a region.");
  // These are the dependencies a binding of the value would retain, so the
  // query accepts exactly what concrete initialization would protect. An
  // empty set is unproven, not ownerless, and is rejected.
  const auto dependencies = worker.storedBorrowDependencies(query.expression());
  if (dependencies.empty() || originIdentity == 0 ||
      !worker.hasStableBorrowStorage(query.expression()) ||
      std::any_of(dependencies.begin(), dependencies.end(),
                  [&](const SemanticLoanDependency &dependency) {
                    return !dependency.place.valid() ||
                           dependency.place.receiver ||
                           dependency.place.root != originIdentity;
                  }))
    return reject("The borrow-carrying result is not borrowed solely from "
                  "the named requirement parameter.");
  // Access comes from the carrier's own capabilities: a value that retains a
  // mutable dependency needs a mutable origin.
  if (origin.referenceAccess != AccessMode::Mutable &&
      std::any_of(dependencies.begin(), dependencies.end(),
                  [](const SemanticLoanDependency &dependency) {
                    return dependency.access == AccessMode::Mutable;
                  }))
    return reject("A borrow-carrying result with mutable access requires a "
                  "mutable borrowed origin.");
  return true;
}

auto SemanticVisitor::Impl::constraintPredicateSatisfied(
    const ConceptApplication &application,
    const std::vector<SemanticType> &arguments, std::string *reason,
    const std::vector<std::string> *lookupScope,
    SemanticConstraintGuidance *guidance) const -> bool {
  return constraintQueryAttempts(reason, guidance, [&] {
    return constraintPredicateSatisfiedOnce(application, arguments, reason,
                                            lookupScope, guidance);
  });
}

auto SemanticVisitor::Impl::constraintPredicateSatisfiedOnce(
    const ConceptApplication &application,
    const std::vector<SemanticType> &arguments, std::string *reason,
    const std::vector<std::string> *lookupScope,
    SemanticConstraintGuidance *guidance) const -> bool {
  const auto reject = [&](std::string message) {
    if (reason)
      *reason = std::move(message);
    return false;
  };
  const auto *call = exprAs<Call>(application.predicate.get());
  if (!call)
    return reject("A constraint predicate must be a constexpr boolean call.");
  if (!chargeRequirementQueryTypes(arguments))
    return reject(
        "Constraint predicates exceed the 16384-node type-expansion budget.");
  if (const auto capability =
          predicateCapabilityFor(application, arguments, lookupScope)) {
    if (capability->atomic != GenericConstraintKind::None)
      return satisfiesConstraint(capability->arguments.front(),
                                 constraintBit(capability->atomic)) ||
             reject("The compiler-verified type fact is not satisfied.");
    if (capability->structural != StructuralConstraintKind::None)
      return structuralConstraintSatisfied(capability->structural,
                                           capability->arguments) ||
             reject(
                 "The compiler-verified type relationship is not satisfied.");
  }
  ActiveRequirementQuery identity =
      requirementQueryIdentity(&application, arguments);
  if (std::find(activeRequirementQueries.begin(),
                activeRequirementQueries.end(),
                identity) != activeRequirementQueries.end())
    return reject("Constraint predicates contain a recursive query cycle.");
  if (expressionRequirementDepth >= constraintQueryDepthLimit)
    return reject("Constraint predicates exceed the " +
                  std::to_string(constraintQueryDepthLimit) +
                  "-query recursion limit.");
  ++expressionRequirementDepth;
  activeRequirementQueries.push_back(std::move(identity));
  struct PopDepth {
    std::size_t &depth;
    std::vector<ActiveRequirementQuery> &active;
    ~PopDepth() {
      active.pop_back();
      --depth;
    }
  } pop{expressionRequirementDepth, activeRequirementQueries};
  auto worker = unevaluatedExpressionWorker();
  worker->prepareRequirementLookup(lookupScope,
                                   sourceUnitFor(application.name.last()));
  auto &retained = worker->requestSession.queryArgumentConstraints;
  const auto retainArgumentFacts = [&](const auto &self,
                                       const SemanticType &type) -> void {
    if (type.kind == SemanticType::TypeParameter)
      retained[type.genericParameterId] |= constraintOf(type);
    for (const auto &argument : type.arguments)
      self(self, argument);
  };
  for (const auto &argument : arguments)
    retainArgumentFacts(retainArgumentFacts, argument);
  worker->unsafeDepth = 0;
  std::unordered_map<std::string, SemanticType> bindings;
  for (std::size_t index = 0;
       index < application.arguments.size() && index < arguments.size();
       ++index)
    bindQueryType(application.arguments[index], arguments[index], bindings);
  worker->typeParameterScopes.push_back(std::move(bindings));
  worker->typePackScopes.emplace_back();
  worker->analyzingDependentConstantCondition = true;
  worker->constantConditionGenericDependency = false;
  const auto type = worker->analyze(*application.predicate);
  for (const auto &diagnostic : worker->diagnostics)
    if (diagnostic.severity == DiagnosticSeverity::Error) {
      if (guidance)
        guidance->retain(diagnostic.hints);
      return reject(diagnostic.message);
    }
  if (type != SemanticType::Bool)
    return reject("A constraint predicate must have exact type 'bool'.");
  auto context = worker->makeConstexprInterpreter();
  // Without a proof for an open type the question stays open. It is asked again
  // for each concrete type.
  context.dispensable =
      std::ranges::any_of(arguments, containsOpenTypeParameter);
  const auto evaluated =
      worker->evaluateConstexprExpression(*application.predicate, context);
  if (worker->semanticModel.requiresNativeObjectLayout())
    semanticModel.requireNativeObjectLayout();
  for (const auto &diagnostic : worker->diagnostics)
    if (diagnostic.severity == DiagnosticSeverity::Error) {
      if (guidance)
        guidance->retain(diagnostic.hints);
      return reject(diagnostic.message);
    }
  const bool *value =
      evaluated ? std::get_if<bool>(&*evaluated.value) : nullptr;
  if (!value)
    return reject(evaluated.detail.empty()
                      ? "The predicate is not a valid constant expression."
                      : evaluated.detail);
  return *value || reject("The compile-time predicate evaluated to false.");
}

auto SemanticVisitor::Impl::predicateCapabilityFor(
    const ConceptApplication &application,
    const std::vector<SemanticType> &arguments,
    const std::vector<std::string> *lookupScope, bool forImplication) const
    -> std::optional<PredicateCapability> {
  const auto *call = exprAs<Call>(application.predicate.get());
  if (!call)
    return std::nullopt;
  // Implication discovery temporarily enters declaration-owned lexical scopes;
  // it neither evaluates code nor mutates the semantic catalog or caller flow.
  auto &context = *const_cast<Impl *>(this);
  const auto enclosingUnit = context.currentSourceUnit;
  auto enclosingNamespace = context.currentNamespace;
  if (lookupScope)
    context.currentNamespace = *lookupScope;
  context.currentSourceUnit = sourceUnitFor(application.name.last());
  std::unordered_map<std::string, SemanticType> bindings;
  for (std::size_t index = 0;
       index < application.arguments.size() && index < arguments.size();
       ++index)
    bindQueryType(application.arguments[index], arguments[index], bindings);
  context.typeParameterScopes.push_back(std::move(bindings));
  context.typePackScopes.emplace_back();
  auto capability =
      context.constraintPredicateCapability(*call, arguments, forImplication);
  context.typePackScopes.pop_back();
  context.typeParameterScopes.pop_back();
  context.currentSourceUnit = enclosingUnit;
  context.currentNamespace = std::move(enclosingNamespace);
  return capability;
}
} // namespace lang
