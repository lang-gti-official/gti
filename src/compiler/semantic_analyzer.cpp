#include "semantic_analyzer_impl.h"
#include <llvm/ADT/ScopeExit.h>

namespace lang {

SemanticVisitor::SemanticVisitor(
    TargetInfo target, const SourceGraph *sourceGraph, bool toolingOccurrences,
    FrontendWorkMetrics *workMetrics, const SourceManager *sources,
    RawPointerAuditMode rawPointerAudit, bool requireFunctionDefinitions,
    TrustedBodyAnalysis trustedBodies, SourceDebugProfile sourceDebugProfile,
    CompileLimits compileLimits)
    : impl(std::make_unique<Impl>(
          std::move(target), sourceGraph, toolingOccurrences, workMetrics,
          sources, rawPointerAudit, requireFunctionDefinitions, trustedBodies,
          sourceDebugProfile, compileLimits)) {}

SemanticVisitor::~SemanticVisitor() = default;
SemanticVisitor::SemanticVisitor(SemanticVisitor &&) noexcept = default;
SemanticVisitor &
SemanticVisitor::operator=(SemanticVisitor &&) noexcept = default;

auto SemanticVisitor::Impl::freshRequest() const -> std::unique_ptr<Impl> {
  auto fresh = std::make_unique<Impl>(target, sourceGraph, toolingOccurrences,
                                      workMetrics, sources, rawPointerAudit,
                                      requireFunctionDefinitions, trustedBodies,
                                      sourceDebugProfile, compileLimits);
  fresh->suggestEnumSwitchCases = suggestEnumSwitchCases;
  fresh->cancellation = cancellation;
  fresh->memberCompletionQuery = memberCompletionQuery;
  fresh->reuseConstantEvaluations = reuseConstantEvaluations;
  fresh->recordsLambdaSchemes = recordsLambdaSchemes;
  fresh->recordsProjectedStores = recordsProjectedStores;
  fresh->constantInstances = constantInstances;
  fresh->constantUses = constantUses;
  fresh->nativeBorrowCheck = nativeBorrowCheck;
  fresh->proceduralVerificationCache = proceduralVerificationCache;
  fresh->proceduralBodyJobs = proceduralBodyJobs;
  fresh->deferConstexprBodies = deferConstexprBodies;
  fresh->declarationsOnly = declarationsOnly;
  fresh->requiredFunctionBodies = requiredFunctionBodies;
  fresh->requiredConstructorBodies = requiredConstructorBodies;
  return fresh;
}

void SemanticVisitor::Impl::finishLimitedAnalysis() {
  for (auto &held : heldDiagnostics)
    diagnostics.insert(diagnostics.end(), std::make_move_iterator(held.begin()),
                       std::make_move_iterator(held.end()));
  heldDiagnostics.clear();
  settleOmittedRefusals();
  enforceErrorLimit = false;
}

bool SemanticVisitor::check(const Program &program,
                            const EntryDiagnosticObserver &observer,
                            const std::function<void()> &onRegistered) {
  // The lexical pass starts only after a preamble has passed admission.
  if (observer)
    impl->entryDiagnosticObserver = &observer;
  if (onRegistered)
    impl->registrationObserver = &onRegistered;
  llvm::scope_exit clear([this] {
    impl->entryDiagnosticObserver = nullptr;
    impl->registrationObserver = nullptr;
  });
  return check(program);
}

void SemanticVisitor::setMemberCompletionQuery(bool enabled) {
  impl->memberCompletionQuery = enabled;
  impl->concreteMemberCapture.reset();
}

bool SemanticVisitor::check(const Program &program) {
  impl->enforceErrorLimit = true;
  try {
    const bool resuming = impl->adoptedPreamble != nullptr;
    const bool valid = impl->check(program);
    if (!valid && resuming && impl->adoptedPreamble == nullptr) {
      // A resumed declaration invalidated an already analyzed prefix global.
      // Discard every partial semantic/value/effect fact and request journal;
      // the immutable cached prefix itself remains available to later edits.
      impl = impl->freshRequest();
      impl->enforceErrorLimit = true;
      const bool valid = impl->check(program);
      impl->enforceErrorLimit = false;
      return valid;
    }
    impl->enforceErrorLimit = false;
    return valid;
  } catch (const Impl::ErrorLimitReached &) {
    impl->finishLimitedAnalysis();
    return false;
  } catch (const Impl::AnalysisCancelled &) {
    impl->enforceErrorLimit = false;
    impl->analysisCancelled = true;
    return false;
  }
}

void SemanticVisitor::setEnumSwitchCaseSuggestions(bool enabled) {
  impl->suggestEnumSwitchCases = enabled;
}

void SemanticVisitor::setCancellation(const std::atomic<bool> *cancellation) {
  impl->cancellation = cancellation;
}

void SemanticVisitor::setApplicationBodies(ApplicationBodyRequest *request) {
  impl->applicationBodies = request;
}

void SemanticVisitor::setLambdaSchemeRecording(bool record) {
  impl->recordsLambdaSchemes = record;
}

void SemanticVisitor::setProjectedStoreRecording(bool record) {
  impl->setProjectedStoreRecording(record);
}

void SemanticVisitor::setConstantEvaluationReuse(bool reuse) {
  impl->reuseConstantEvaluations = reuse;
}

void SemanticVisitor::setConstantInstanceRecording(bool record) {
  impl->constantInstances =
      record ? std::make_shared<HirConstantInstances>() : nullptr;
}

void SemanticVisitor::recordConstantUses(std::shared_ptr<ConstantUses> uses) {
  impl->constantUses = std::move(uses);
}

void SemanticVisitor::setNativeBorrowCheck(bool native) {
  impl->nativeBorrowCheck = native;
  impl->setProceduralVerificationCache(impl->proceduralVerificationCache);
}

bool SemanticVisitor::nativeBorrowCheck() const {
  return impl->nativeBorrowCheck;
}

void SemanticVisitor::Impl::setProceduralVerificationCache(
    std::shared_ptr<MirVerificationCache> cache) {
  proceduralVerificationCache = nativeConstants() ? nullptr : std::move(cache);
}

const HirConstantInstances *SemanticVisitor::constantInstances() const {
  return impl->constantInstances.get();
}

std::vector<GenericBody> SemanticVisitor::genericBodies() const {
  return impl->genericBodies();
}

void SemanticVisitor::setMacroUnitObserver(MacroUnitObserver observer) {
  impl->onMacroUnit = std::move(observer);
}

void SemanticVisitor::setProceduralVerificationCache(
    std::shared_ptr<MirVerificationCache> cache, unsigned bodyJobs) {
  impl->proceduralBodyJobs = bodyJobs;
  impl->setProceduralVerificationCache(std::move(cache));
}

void SemanticVisitor::setDeclarationsOnly(bool enabled) {
  impl->declarationsOnly = enabled;
}

void SemanticVisitor::setConstexprBodyDeferral(bool defer) {
  impl->deferConstexprBodies = defer;
}

bool SemanticVisitor::cancelled() const { return impl->analysisCancelled; }

void SemanticVisitor::requireFunctionBodies(
    const std::unordered_set<const FunctionDecl *> &bodies) {
  impl->requiredFunctionBodies = bodies;
}

void SemanticVisitor::requireConstructorBodies(
    const std::unordered_set<const ConstructorDecl *> &bodies) {
  impl->requiredConstructorBodies = bodies;
}

bool SemanticVisitor::check(const Expr &expr) { return impl->check(expr); }

bool SemanticVisitor::analyzeDemandedPrimaryBody(const FunctionDecl &body) {
  const FunctionDecl *roots[] = {&body};
  return impl->analyzeLateDemand(roots);
}

DeclaredLambda SemanticVisitor::declareLambda(LambdaInfo info) {
  return impl->declareLambda(std::move(info));
}

bool SemanticVisitor::lateDemandFailed() const {
  return impl->lateDemandFailed;
}

std::vector<const FunctionDecl *> SemanticVisitor::unmetBodyDemands() const {
  return impl->unmetBodyDemandList();
}

std::unordered_set<const ConstructorDecl *>
SemanticVisitor::unmetConstructorDemands() const {
  return impl->unmetConstructorDemandList();
}

std::vector<const FunctionDecl *>
SemanticVisitor::bodiesMissingInConstants() const {
  return impl->bodiesMissingInConstants();
}

std::vector<const FunctionDecl *> SemanticVisitor::lateDemandedBodies() const {
  return impl->lateDemandedBodies;
}

bool SemanticVisitor::applyProgramRequest(const Program &program,
                                          const ProgramRequest &request) {
  return impl->applyProgramRequest(program, request);
}

bool SemanticVisitor::hadError() const { return impl->hadError(); }

const std::vector<SemanticDiagnostic> &SemanticVisitor::errors() const {
  // Whatever path reported last, no omitted refusal leaves the analysis.
  impl->settleOmittedRefusals();
  return impl->errors();
}

std::vector<Diagnostic>
SemanticVisitor::constantRefusals(std::span<const Diagnostic> reported) const {
  return impl->constantRefusals(reported);
}

SemanticType SemanticVisitor::expressionType() const {
  return impl->expressionType();
}

const SemanticModel &SemanticVisitor::model() const { return impl->model(); }

const RegionScheme &SemanticVisitor::regionScheme(const SchemeOwner &owner) {
  return impl->regionScheme(owner);
}

std::optional<RegionStorageDeclaration>
SemanticVisitor::storageDeclaration(SymbolId symbol) const {
  return impl->storageDeclaration(symbol);
}
std::optional<std::string>
SemanticVisitor::storageMemberIdentity(SymbolId symbol) const {
  return impl->storageMemberIdentity(symbol);
}

PersistentInstanceIdentities
SemanticVisitor::instanceIdentities(const HirProgram &program) const {
  return persistentInstanceIdentities(model(), program);
}

RegionTypes SemanticVisitor::substituteRegionTypes(
    const std::vector<RegionType> &types,
    const RegionSubstitution &substitution,
    const std::unordered_set<SchemeRegion> &repeated,
    const RegionSource &fresh) {
  return impl->substituteRegionTypes(types, substitution, repeated, fresh);
}

RegionTypes SemanticVisitor::freshRegionType(const SemanticType &type,
                                             const RegionSource &fresh) {
  return impl->freshRegionType(type, fresh);
}

RegionTypes SemanticVisitor::instanceRegionType(const SemanticType &type,
                                                const RegionSource &fresh) {
  return impl->instanceRegionType(type, fresh);
}

const RegionScheme &SemanticVisitor::lambdaScheme(const SemanticType &type) {
  return impl->lambdaScheme(type);
}

WrittenLocal SemanticVisitor::writtenLocalType(const SchemeOwner &body,
                                               const VariableDecl &local,
                                               const RegionSource &fresh) {
  return impl->writtenLocalType(body, local, fresh);
}

WrittenRegions SemanticVisitor::writtenRegions(const SchemeOwner &body,
                                               const Expr &expression,
                                               const RegionSource &fresh) {
  return impl->writtenRegions(body, expression, fresh);
}

std::optional<std::vector<std::optional<WrittenLocal>>>
SemanticVisitor::typeDefaults(const SchemeOwner &function,
                              const RegionSource &fresh) {
  return impl->typeDefaults(function, fresh);
}

std::vector<SchemeOwner>
SemanticVisitor::intrinsicDeclarations(IntrinsicKind kind) {
  return impl->intrinsicDeclarations(kind);
}

std::vector<const Stmt *> SemanticVisitor::declarations() {
  return impl->regionDeclarations();
}

std::vector<SchemeOwner>
SemanticVisitor::regionSchemeOwners(SourceUnitId unit) {
  return impl->regionSchemeOwners(unit);
}

SemanticModel SemanticVisitor::takeModel() { return impl->takeModel(); }

void SemanticVisitor::detachBodyQueryContext() {
  impl->detachFromCaller();
  impl->analyzedProgram = nullptr;
}

std::optional<std::vector<Diagnostic>> SemanticVisitor::diagnoseEditedBody(
    const EditedFunctionBody &input,
    const std::atomic<bool> *cancellation) const {
  return impl->diagnoseEditedBody(input, cancellation);
}

const CompileLimits &SemanticVisitor::compileLimits() const {
  return impl->limits();
}

std::optional<std::vector<Diagnostic>>
SemanticVisitor::diagnoseRegisteredLookup(
    const Program &program, const SourceManager &sources, const Token &token,
    const FunctionDecl *function, const std::atomic<bool> *cancellation,
    const SourceSpan *requiredLocal) const {
  return impl->diagnoseRegisteredLookup(program, sources, token, function,
                                        cancellation, requiredLocal);
}

std::optional<std::vector<Diagnostic>>
SemanticVisitor::Impl::diagnoseRegisteredLookup(
    const Program &program, const SourceManager &sources, const Token &token,
    const FunctionDecl *function, const std::atomic<bool> *cancellation,
    const SourceSpan *requiredLocal) const {
  if (function) {
    if (function->isConstexpr() || function->isMacro() ||
        function->isProceduralMacro())
      return std::nullopt;
    EditedFunctionBody input{program, model(),   *sourceGraph,
                             sources, *function, *function->body(),
                             {}};
    return diagnoseEditedBody(input, cancellation, &token, requiredLocal);
  }
  if (requiredLocal) {
    return std::nullopt;
  }
  for (const auto &check : conformanceTypeChecks) {
    const auto &extent = check.declaration->extent();
    if (check.sourceUnit != sourceGraph->entryUnit() || !extent ||
        token.position < extent->start || token.position >= extent->end)
      continue;
    // The ordinary validator establishes this block's binders, enclosing
    // namespace, requirements and associated types in the isolated worker.
    auto worker = unevaluatedExpressionWorker(&model());
    worker->conformanceTypeChecks = {check};
    worker->cancellation = cancellation;
    DeclarationOrderScope order(*worker, *check.declaration);
    try {
      worker->validateConformanceTypes(*check.declaration);
    } catch (const AnalysisCancelled &) {
      return std::nullopt;
    } catch (const ErrorLimitReached &) {
      return std::nullopt;
    }
    return worker->lookupDiagnosticAt(token, check.sourceUnit);
  }
  return std::nullopt;
}

std::optional<std::vector<Diagnostic>>
SemanticVisitor::Impl::lookupDiagnosticAt(const Token &token,
                                          SourceUnitId unit) {
  if (!unmetBodyDemandList().empty())
    return std::nullopt;
  const auto site = tokenSpan(token);
  if (token.kind == TokenKind::RIGHT_PAREN) {
    if (model().hasResolvedConstructionAt(site) &&
        std::ranges::none_of(diagnostics, [&](const auto &d) {
          return d.severity == DiagnosticSeverity::Error && d.primary == site;
        }))
      return std::vector<Diagnostic>{};
    return std::nullopt;
  }
  const auto first = std::ranges::find(diagnostics, DiagnosticSeverity::Error,
                                       &Diagnostic::severity);
  // Recovery from an earlier error can change which expression is checked.
  if (first != diagnostics.end() && first->primary == site &&
      (first->localNameRepair ||
       ((first->missingIncludeName == token.lexeme ||
         first->missingEnumerator) &&
        first->related.empty() && first->fixes.empty())))
    return std::vector<Diagnostic>{*first};
  // A resolved reference can withdraw only a missing-name finding for this
  // occurrence. Later errors, including pending consteval work, belong to
  // their own expressions and the ordinary full check.
  semanticModel.finalizeOccurrences();
  const auto *bound = model().database().findOccurrence(unit, token.position);
  if (bound && bound->span == site && bound->symbol &&
      hasRole(bound->roles, OccurrenceRole::Reference))
    return std::vector<Diagnostic>{};
  return std::nullopt;
}

std::optional<std::vector<Diagnostic>>
SemanticVisitor::Impl::diagnoseEditedBody(
    const EditedFunctionBody &input, const std::atomic<bool> *cancellation,
    const Token *lookup, const SourceSpan *requiredLocal) const {
  const auto *function = input.model.findFunction(input.declaration);
  if (!function || function->declaration != &input.declaration ||
      function->bodyDeclaration() != &input.declaration)
    return std::nullopt;
  const bool generic =
      !function->genericParameters.empty() ||
      (function->ownerClass &&
       !classInfo(function->ownerClass).genericParameters.empty());
  // One open generic body can have different overload selections at the
  // same source token in different instances.
  if (generic && lookup && lookup->kind == TokenKind::RIGHT_PAREN)
    return std::nullopt;
  const bool borrowedResult =
      function->returnBorrowOrigin != BorrowOriginKind::None ||
      !function->returnBorrowFields.empty() || function->dependentTextReturn;
  const bool viewResult = !generic && borrowedResult &&
                          function->returnType.kind == SemanticType::StringView;
  if (!generic && (!function->requirements.empty() ||
                   function->returnType.kind == SemanticType::Reference ||
                   (borrowedResult && (!viewResult || lookup))))
    return std::nullopt;
  auto worker = unevaluatedExpressionWorker(&input.model);
  worker->sourceGraph = &input.graph;
  worker->sources = &input.sources;
  configureEditedBodyProofs(*worker);
  worker->suggestEnumSwitchCases = suggestEnumSwitchCases && !lookup;
  worker->analyzedProgram = &input.program;
  worker->cancellation = cancellation;
  const std::optional<ClassId> owner =
      function->ownerClass ? std::optional<ClassId>(function->ownerClass)
                           : std::nullopt;
  worker->enterDeclarationContext(function->namespaceScope,
                                  function->sourceUnit, owner);
  Impl::DeclarationOrderScope order(*worker, input.declaration);
  try {
    if (lookup && input.body.extent() &&
        lookup->position < input.body.extent()->start) {
      // A parameter type is independent of the statements and their
      // deferred demands. Validate the actual edited type in its owning
      // declaration context. A successful lookup here cannot clear an error.
      if (generic || requiredLocal || lookup->kind != TokenKind::IDENTIFIER)
        return std::nullopt;
      for (const Parameter &parameter : input.declaration.parameters()) {
        const auto &type = parameter.type;
        if (type.name.segments.empty() || !type.arguments.empty() ||
            type.qualifiedOwner ||
            tokenSpan(type.name.last()) != tokenSpan(*lookup))
          continue;
        worker->validateType(type);
        auto answer = worker->lookupDiagnosticAt(*lookup, function->sourceUnit);
        if (answer && !answer->empty())
          return answer;
        break;
      }
      return std::nullopt;
    }
    if (generic) {
      worker->beginTypeParameterScope(
          definitionOwnerParametersFor(input.declaration));
      worker->beginTypeParameterScope(genericParametersFor(input.declaration));
      if (!worker->beginRequirementScope(function))
        return std::nullopt;
    }
    worker->analyzeFunctionBody(input.declaration, function, false, true, false,
                                &input.body);
  } catch (const Impl::AnalysisCancelled &) {
    return std::nullopt;
  } catch (const Impl::ErrorLimitReached &) {
    return std::nullopt;
  }
  worker->settleConstantRefusals();
  if (lookup) {
    auto answer = worker->lookupDiagnosticAt(*lookup, function->sourceUnit);
    if (!requiredLocal)
      return answer;
    // A completed diagnostic requires more than a successful lookup.
    // Open generics and bodies with outstanding errors cannot discharge it.
    if (!answer || !answer->empty() || generic ||
        !worker->diagnostics.empty() || lookup->kind != TokenKind::IDENTIFIER)
      return std::nullopt;
    const auto &db = worker->model().database();
    const auto *binding =
        db.findSymbolAt(function->sourceUnit, lookup->position);
    if (!binding || binding->generated || binding->expansion ||
        binding->nameSpan != *requiredLocal ||
        binding->name != lookup->lexeme ||
        (binding->kind != SymbolKind::LocalVariable &&
         binding->kind != SymbolKind::Parameter))
      return std::nullopt;
    return answer;
  }
  const auto &checked = *input.body.extent();
  // This worker reparsed the body and reused an unchanged header. Accept a
  // lexical spelling repair only if the recorded binding still spells the
  // replacement inside that function in the edited text.
  const auto localEvidence = [&](const Diagnostic &d) {
    if (d.related.empty() && d.fixes.empty())
      return true;
    if (!generic && !d.localNameRepair) {
      // Candidate and field declarations can come from the retained catalog.
      // A later declaration in this file may have shifted, even when the
      // spelling is unchanged. Never index its old location in edited text.
      const auto stable = [&](const SourceSpan &span) {
        const auto *text = input.sources.find(span.source);
        return text && span.start <= span.end && span.end <= text->size() &&
               (span.source != checked.source || span.end <= checked.start ||
                // Consteval can attach the evaluation trace to the
                // very expression this worker just diagnosed.
                (d.code == "GTI-S2057" && span == d.primary &&
                 span.start >= checked.start && span.end <= checked.end));
      };
      if (!std::ranges::all_of(d.related, stable, &RelatedDiagnostic::span))
        return false;
      if (d.fixes.empty())
        return true;
      // A field spelling suggestion edits exactly the failed name. Check
      // its target spelling against the unchanged declaration as well.
      if (d.related.size() != 1 || d.fixes.size() != 1 ||
          d.fixes.front().span != d.primary ||
          d.primary.start < checked.start || d.primary.end > checked.end)
        return false;
      const auto &span = d.related.front().span;
      return std::string_view(*input.sources.find(span.source))
                 .substr(span.start, span.end - span.start) ==
             d.fixes.front().replacement;
    }
    if (!d.localNameRepair || d.related.size() != 1 || d.fixes.size() != 1 ||
        d.fixes.front().span != d.primary)
      return false;
    const auto &declaration = d.related.front().span;
    const auto *text = input.sources.find(checked.source);
    return text && input.declaration.extent() &&
           declaration.source == checked.source &&
           declaration.start >= input.declaration.extent()->start &&
           declaration.start <= declaration.end &&
           declaration.end <= checked.end && declaration.end <= text->size() &&
           std::string_view(*text).substr(
               declaration.start, declaration.end - declaration.start) ==
               d.fixes.front().replacement;
  };
  if (generic) {
    // An open generic can diagnose failed lexical lookup. Only a concrete
    // instance can establish that its instantiated body passes verification.
    std::vector<Diagnostic> missing;
    for (const auto &d : worker->diagnostics) {
      if ((d.code == "GTI-S2001" || d.missingEnumerator) &&
          d.severity == DiagnosticSeverity::Error &&
          d.primary.source == checked.source &&
          d.primary.start >= checked.start && d.primary.end <= checked.end &&
          localEvidence(d))
        missing.push_back(d);
    }
    if (missing.empty())
      return std::nullopt;
    return missing;
  }
  // A text operation can have an operand error independent of the
  // function's inferred result lifetime. Do not reuse that lifetime to
  // certify a repair or report a contract error. Require fresh body MIR
  // before returning an empty answer.
  if (viewResult) {
    if (worker->diagnostics.empty()) {
      if (!input.verify)
        return std::nullopt;
      auto verified = input.verify(worker->model(), *worker, function->id);
      if (!verified || !verified->empty())
        return std::nullopt;
      return verified;
    }
    if (!std::ranges::all_of(worker->diagnostics, [](const auto &d) {
          return d.code == "GTI-S2035";
        }))
      return std::nullopt;
  }
  // Some body checks point at the function name (for example a path
  // that falls through). The declaration header has identical source.
  const auto &name = input.declaration.operatorName()
                         ? input.declaration.operatorName()->keyword
                         : input.declaration.name();
  for (const auto &diagnostic : worker->diagnostics) {
    // Diagnostics about other bodies, contracts or generated inputs belong
    // to the authoritative whole-snapshot run.
    const bool inBody = diagnostic.primary.start >= checked.start &&
                        diagnostic.primary.end <= checked.end;
    // The scalar switch hint is proved by this reparse. Its only edit must
    // insert inside the same body; it cannot stand in for borrow verification.
    if (diagnostic.code == "GTI-S2130" && inBody &&
        diagnostic.primary.source == checked.source &&
        diagnostic.related.empty() && diagnostic.fixes.size() == 1) {
      const auto &edit = diagnostic.fixes.front().span;
      if (edit.source == checked.source && edit.start == edit.end &&
          edit.start >= checked.start && edit.end <= checked.end)
        continue;
    }
    if (diagnostic.severity != DiagnosticSeverity::Error ||
        diagnostic.primary.source != checked.source ||
        (!inBody && diagnostic.primary != tokenSpan(name)) ||
        !localEvidence(diagnostic))
      return std::nullopt;
  }
  if (!hasErrorDiagnostics(worker->diagnostics)) {
    if (input.verify) {
      auto verified = input.verify(worker->model(), *worker, function->id);
      // Match full publication order: semantic findings precede MIR findings.
      if (verified)
        verified->insert(verified->begin(), worker->diagnostics.begin(),
                         worker->diagnostics.end());
      return verified;
    }
    if (!worker->diagnostics.empty())
      return std::nullopt;
  }
  return worker->diagnostics;
}

std::size_t SemanticVisitor::genericInstanceLimit() const {
  return impl->genericInstanceLimit();
}

SemanticTypeTraits SemanticVisitor::traitsFor(const SemanticType &type) const {
  return impl->traitsFor(type);
}

bool SemanticVisitor::requiresActiveCleanupFor(const SemanticType &type) const {
  return impl->requiresActiveCleanupFor(type);
}

bool SemanticVisitor::lifecycleBoundBorrowCarrierFor(
    const SemanticType &type) const {
  return impl->lifecycleBoundBorrowCarrierFor(type);
}

std::optional<EnumTypeInfo>
SemanticVisitor::enumTypeFor(const SemanticType &type) const {
  return impl->enumTypeFor(type);
}

SemanticType SemanticVisitor::computedType(SemanticType type) const {
  return impl->computedType(std::move(type));
}

std::optional<ScopedThreadTaskShape>
SemanticVisitor::scopedThreadTaskShapeFor(const SemanticType &type) {
  return impl->scopedThreadTaskShapeFor(type);
}

void SemanticVisitor::useInstanceAnalysisCache(
    std::shared_ptr<InstanceAnalysisCache> cache, std::string context,
    bool buildLocal, bool withLocal) {
  impl->localInstances =
      withLocal ? std::make_shared<InstanceAnalysisCache>() : nullptr;
  impl->instanceCache = std::move(cache);
  impl->instanceCacheContext = std::move(context);
  impl->buildLocalInstanceReuse = buildLocal;
}

void SemanticVisitor::publishInstanceAnalyses() {
  impl->finishInstanceDiscovery();
}

SemanticInstanceAnalysis SemanticVisitor::analyzeFunctionInstance(
    FunctionId functionId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &functionTypeArguments,
    const std::vector<CompileTimeValue> &functionValueArguments) {
  InstanceAnalysisKey key{.kind = InstanceAnalysisKind::Function,
                          .declaration = functionId,
                          .classTypes = classTypeArguments,
                          .classValues = classValueArguments,
                          .types = functionTypeArguments,
                          .values = functionValueArguments};
  return impl->analyzeReusableInstance(std::move(key), [&] {
    return impl->analyzeFunctionInstance(
        functionId, classTypeArguments, classValueArguments,
        functionTypeArguments, functionValueArguments);
  });
}

std::optional<FunctionInfo> SemanticVisitor::functionInstanceSignature(
    FunctionId functionId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &functionTypeArguments,
    const std::vector<CompileTimeValue> &functionValueArguments) {
  return impl->functionInstanceSignature(
      functionId, classTypeArguments, classValueArguments,
      functionTypeArguments, functionValueArguments);
}

SemanticInstanceAnalysis SemanticVisitor::analyzeConstructorInstance(
    ConstructorId constructorId,
    const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &constructorTypeArguments,
    const std::vector<CompileTimeValue> &constructorValueArguments) {
  InstanceAnalysisKey key{.kind = InstanceAnalysisKind::Constructor,
                          .declaration = constructorId,
                          .classTypes = classTypeArguments,
                          .classValues = classValueArguments,
                          .types = constructorTypeArguments,
                          .values = constructorValueArguments};
  return impl->analyzeReusableInstance(std::move(key), [&] {
    return impl->analyzeConstructorInstance(
        constructorId, classTypeArguments, classValueArguments,
        constructorTypeArguments, constructorValueArguments);
  });
}

std::optional<SemanticInstanceAnalysis>
SemanticVisitor::analyzeFunctionDefaults(
    FunctionId functionId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &functionTypeArguments,
    const std::vector<CompileTimeValue> &functionValueArguments) {
  return impl->analyzeInstanceDefaults([&] {
    return impl->analyzeFunctionInstance(
        functionId, classTypeArguments, classValueArguments,
        functionTypeArguments, functionValueArguments);
  });
}

std::optional<SemanticInstanceAnalysis>
SemanticVisitor::analyzeConstructorDefaults(
    ConstructorId constructorId,
    const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &constructorTypeArguments,
    const std::vector<CompileTimeValue> &constructorValueArguments) {
  return impl->analyzeInstanceDefaults([&] {
    return impl->analyzeConstructorInstance(
        constructorId, classTypeArguments, classValueArguments,
        constructorTypeArguments, constructorValueArguments);
  });
}

SemanticInstanceAnalysis SemanticVisitor::analyzeDestructorInstance(
    ClassId classId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments) {
  InstanceAnalysisKey key{.kind = InstanceAnalysisKind::Destructor,
                          .declaration = classId,
                          .classTypes = classTypeArguments,
                          .classValues = classValueArguments};
  return impl->analyzeReusableInstance(std::move(key), [&] {
    return impl->analyzeDestructorInstance(classId, classTypeArguments,
                                           classValueArguments);
  });
}

SemanticInstanceAnalysis SemanticVisitor::analyzeClassFieldInitializers(
    ClassId classId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments) {
  InstanceAnalysisKey key{.kind = InstanceAnalysisKind::ClassFieldInitializers,
                          .declaration = classId,
                          .classTypes = classTypeArguments,
                          .classValues = classValueArguments};
  return impl->analyzeReusableInstance(std::move(key), [&] {
    return impl->analyzeClassFieldInitializers(classId, classTypeArguments,
                                               classValueArguments);
  });
}

} // namespace lang
