#include "gti/application_functions.h"
#include "gti/instance_requests.h"
#include "semantic_analyzer_impl.h"

#include <cstdio>
#include <cstdlib>

#include <iterator>
#include <set>

namespace lang {

bool validTestCaseLabel(std::string_view label) {
  return !label.empty() && label.size() <= 256 &&
         !source_text::firstInvalidUtf8(label) &&
         std::none_of(label.begin(), label.end(), [](unsigned char c) {
           return c < 32 || c == 127 || c == '/';
         });
}

namespace {
// Whether checking a body added nothing to what its declaration states, but
// for what a CheckedBody records.
[[nodiscard]] bool sameDeclaredFacts(const FunctionInfo &declared,
                                     const FunctionInfo &checked) {
  const auto facts = [](const FunctionInfo &function) {
    return std::tie(
        function.returnType, function.parameterTypes,
        function.rawBorrowContracts, function.returnedTextReference,
        function.dependentTextReturn, function.returnBorrowOrigin,
        function.explicitReturnBorrowOrigin, function.returnBorrowParameter,
        function.returnBorrowAccess, function.returnBorrowParameters,
        function.returnBorrowFields, function.completeReturnBorrow,
        function.returnBorrowPlace, function.restoresReferenceResult,
        function.restoredBorrowFields, function.ownedPointeeProjection);
  };
  return facts(declared) == facts(checked) && !declared.taskInputs &&
         !checked.taskInputs;
}

struct SyntaxTypeScope {
  bool &flag;
  bool saved;
  ~SyntaxTypeScope() { flag = saved; }
};

// Only layout comes from source text. The parser owns the insertion token and
// semantic coverage supplies the exact missing alternatives.
std::optional<FixIt>
missingSwitchCasesFix(const SwitchStmt &stmt, const SourceManager *sources,
                      const std::vector<std::string> &variants) {
  const Token &close = stmt.closingBrace();
  const Token &keyword = stmt.keyword();
  const std::string *source =
      sources ? sources->find(close.source.text()) : nullptr;
  if (!source || variants.empty() || close.kind != TokenKind::RIGHT_BRACE ||
      close.generated || keyword.generated || close.expansion != 0 ||
      keyword.expansion != 0 || close.source != keyword.source ||
      keyword.position >= close.position || close.position >= source->size() ||
      source->compare(keyword.position, 6, "switch") != 0 ||
      (*source)[close.position] != '}')
    return std::nullopt;

  const auto lineStart = [&](std::size_t position) {
    const auto previous =
        position == 0 ? std::string::npos : source->rfind('\n', position - 1);
    return previous == std::string::npos ? 0 : previous + 1;
  };
  const auto indentation = [&](std::size_t position) {
    const auto start = lineStart(position);
    auto end = start;
    while (end < position && ((*source)[end] == ' ' || (*source)[end] == '\t'))
      ++end;
    return source->substr(start, end - start);
  };
  std::string caseIndent = indentation(keyword.position);
  for (const auto &arm : stmt.arms()) {
    if (arm.labels.empty())
      continue;
    const auto &label = arm.labels.front().keyword;
    if (!label.generated && label.source == close.source &&
        label.position < close.position) {
      const auto indent = indentation(label.position);
      if (lineStart(label.position) + indent.size() == label.position)
        caseIndent = indent;
    }
    break;
  }
  const std::string bodyIndent =
      caseIndent + (caseIndent.find('\t') == std::string::npos ? "  " : "\t");
  const std::string newline =
      source->find("\r\n") == std::string::npos ? "\n" : "\r\n";
  SourceSpan insertion = tokenSpan(close);
  const std::string closeIndent = indentation(close.position);
  const bool ownLine =
      lineStart(close.position) + closeIndent.size() == close.position;
  if (ownLine)
    insertion.start = lineStart(close.position);
  insertion.end = insertion.start;
  std::string replacement = ownLine ? "" : newline;
  for (const auto &variant : variants)
    replacement += caseIndent + "case " + variant + ":" + newline + bodyIndent +
                   "// TODO: Handle this case." + newline + bodyIndent +
                   "break;" + newline;
  if (!ownLine)
    replacement += indentation(keyword.position);
  return FixIt{.span = std::move(insertion),
               .replacement = std::move(replacement),
               .message = "Insert missing switch cases",
               .preferred = false,
               .applicability = RepairApplicability::RequiresReview};
}
} // namespace

void SemanticVisitor::Impl::validateCodegenAttributes(
    const std::vector<FunctionAttribute> &attributes, bool sourceBody,
    bool lifecycle) {
  std::unordered_set<std::string> names;
  const bool hasInline = std::any_of(
      attributes.begin(), attributes.end(),
      [](const auto &attribute) { return attribute.name.lexeme == "inline"; });
  for (const auto &attribute : attributes) {
    const auto &name = attribute.name.lexeme;
    const auto invalid = [&](std::string message) {
      diagnostics.push_back(
          makeDiagnostic(DiagnosticId::InvalidFunctionContract, attribute.name,
                         {std::move(message)}));
    };
    if (name != "inline" && name != "noinline" && name != "cold") {
      if (lifecycle)
        invalid("Only [[inline]], [[noinline]] and [[cold]] apply to a "
                "constructor or destructor.");
      continue;
    }
    if (!names.insert(name).second)
      invalid("Duplicate function attribute '" + name + "'.");
    else if (name == "noinline" && hasInline)
      invalid("[[inline]] and [[noinline]] cannot be combined on the same "
              "function.");
    else if (attribute.argument || !sourceBody)
      invalid("Code-generation attributes require a source-defined GTI "
              "function, method, constructor or destructor.");
  }
}

auto SemanticVisitor::Impl::resetRequestState(const Program *program) -> void {
  regionSchemes.reset();
  reflectedMethodTargets.clear();
  macroLookup.clear();
  macroLookupBase = nullptr;
  declarationNames.reset();
  macroExpansionDepth = 0;
  macroExpandedBodies = 0;
  macroActiveBodies.clear();
  proceduralNameKinds.clear();
  proceduralExpansions.clear();
  proceduralPortableExpansions.clear();
  proceduralCacheBytes = 0;
  proceduralActive.clear();
  proceduralWork.reset();
  proceduralSyntaxBudget.reset();
  diagnostics.clear();
  catalog.clear();
  valueFlow.clear();
  reportedCompilerPrivateAccess.clear();
  defaultArgumentSyntax.clear();
  defaultArgumentDependencies.clear();
  reportedDefaultArgumentCycles.clear();
  externCSymbols.clear();
  requestSession.externCVariables.clear();
  requestSession.foreignAddressPlaces.clear();
  constexprDefinitionsAnalyzed.clear();
  constexprConstructorsAnalyzed.clear();
  requestSession.constexprWork.reset();
  requestSession.deferredFlowOwners.clear();
  genericDefaultConstants.clear();
  genericDefaultConstantUses.clear();
  conformanceTypeChecks.clear();
  requirementScopes.clear();
  requestSession.mutableLocalCandidates.clear();
  requestSession.mutableBindingUses.clear();
  requestSession.unsafeBlockCandidates.clear();
  requestSession.activeUnsafeBlocks.clear();
  requestSession.usedUnsafeBlocks.clear();
  typeParameterScopes.clear();
  valueParameterScopes.clear();
  typePackScopes.clear();
  instanceTypeSubstitution.clear();
  instanceValueSubstitution.clear();
  nextLambdaId = 1;
  requestSession.sourceLambdaIdentities.clear();
  requestSession.keptClosures.clear();
  requestSession.instanceLambdaCalls.reset();
  requestSession.specializedLambdaCalls.reset();
  nextPlaceSelectionId = 1;
  instanceSymbolCeiling = 0;
  instanceLambdaCeiling = 0;
  lateDemandReady = false;
  lateDemandFailed = false;
  lateDemandedBodies.clear();
  resetInstanceReuse();
  deferredBodyIndex.clear();
  initializerEffectOwners.clear();
  lateAnalyzedBodies = nullptr;
  lateFinalization = nullptr;
  requestSession.invalidOrdinaryLayouts.clear();
  requestSession.preambleBodies.clear();
  requestSession.preambleBodyOrder.clear();
  requestSession.preambleForwardings = 0;
  requestSession.preambleCThreadCallUses = 0;
  requestSession.preambleUnsafeBlockCandidates = 0;
  requestSession.preambleMutableLocalCandidates = 0;
  requestSession.preambleGenericDefaultConstantUses = 0;
  requestSession.preambleOccurrenceCounts.clear();
  requestSession.preambleFirstLambda = 0;
  requestSession.cAbiRecordShapes.clear();
  requestSession.cAbiRecordStates.clear();
  requestSession.unionShapes.clear();
  requestSession.unionStates.clear();
  resumeDeclarations.clear();
  requestSession.bodyContext = std::make_shared<BodyContext>(this);
  requestSession.bodyContext->requireConstructors(requiredConstructorBodies);
  registrationFloor = {};
  stagedWorker = {};
  primitiveRequirementProofs.clear();
  primitiveRequirementProofCount = 0;
  idleQueryCatalogs.clear();
  currentNamespace.clear();
  currentSourceUnit = 0;
  structuredBindingElements.clear();
  requestSession.recoveredExhaustiveSwitches.clear();
  deferredBodies.clear();
  demandedFunctions.clear();
  visitedFunctionDeclarations.clear();
  analyzedBodies.clear();
  bodiesInProgress.clear();
  bodyPhaseActive = false;
  onDemandBodyAnalysis = false;
  declarationOrders.clear();
  declarationOrderCounter = 0;
  currentDeclarationOrder = 0;
  lexicalFrames.clear();
  lexicalFrameVersion = 0;
  lexicalLoanFlow = {};
  lexicalBodyFlow = {};
  heldDiagnostics.clear();
  lexicallyReachableFunctions.reset();
  semanticModel.clear();
  semanticModel.setExecutionProfile(target.executionProfile);
  semanticModel.setSourceDebugProfile(sourceDebugProfile);
  semanticModel.setPlaceSnapshot(acquirePlaceSnapshotIdentity());
  semanticModel.setAnalysisSeal(
      program != nullptr
          ? makeSemanticAnalysisSeal(*program, target, sourceGraph)
          : SemanticAnalysisSeal{.target = target});
  semanticModel.setToolingOccurrencesEnabled(toolingOccurrences);
  measureTopLevelStatements = false;
  currentType = SemanticType::Unknown;
  currentClass.reset();
  analyzingFieldInitializer = false;
  analyzingConstructorInitializer = false;
  analyzingDefaultArgument = false;
  currentDefaultArgumentRoot = nullptr;
  currentDefaultParameterNames.clear();
  analyzingCallCallee = false;
  analyzingPackFoldElement = false;
  analyzingDependentConstantCondition = false;
  constantConditionGenericDependency = false;
  allowPayloadEnumeratorReference = false;
  currentStaticMemberFunction = false;
  allowPackTypeReference = false;
  deferringTypeAliasConstraints = false;
  deferringNominalDefaultConstraints = false;
  loanFlow = {};
  bodyFlow = {};
  instanceClassContextActive = false;
  instanceAnalysisActive = false;
  instanceBaseModel = nullptr;
  reanalysisBase = nullptr;
  reanalysisKey = nullptr;
  currentFunctionDeclaration = nullptr;
  currentConstructorDeclaration = nullptr;
  currentProgramEffectOwner = {};
  programEffects.clear();
  requestSession.programExpressionCache = {};
  requestSession.fullExpressionStates.clear();
  requestSession.programConcreteEffects =
      std::make_shared<ProgramConcreteEffectState>();
  requestSession.stagedConstants = std::make_shared<StagedConstantResults>();
  requestSession.stagedConstants->enabled = reuseConstantEvaluations;
  requestSession.stagedConstants->instances = constantInstances;
  requestSession.stagedConstants->uses = constantUses;
  requestSession.stagedConstants->nativeBorrowCheck = nativeBorrowCheck;
  requestSession.stagedConstants->proceduralBodyJobs = proceduralBodyJobs;
  requestSession.stagedConstants->proceduralVerificationCache =
      proceduralVerificationCache;
  requestSession.cThreadCallUses.clear();
  requestSession.keptThreadLambdas = 0;
  requestSession.rawBorrowCallUses.clear();
  requestSession.rawResultQueries.reset();
  requestSession.openReanalyses.reset();
  requestSession.assertionsOwnedUpChain = false;
  requestSession.classAssertionOutcomes.clear();
  requestSession.trackAssertionDiagnostics = false;
  requestSession.trackedAssertionFailed = false;
  requestSession.assertionDiagnostics.clear();
  requestSession.collectingRawResult.reset();
  requestSession.rawAccessObservation = 0;
  requestSession.hasCThreadRequirements = false;
  programStoragePlaceUseDepth = 0;
  preferReadOnlySubscriptReceiverDepth = 0;
  contextualInitializerType.reset();
  contextualInitializerExpression = nullptr;
  contextualReturnValue = nullptr;
  contextualOperatorIntegerType.reset();
  contextualCallableResult.reset();
  contextualResultUse.reset();
  currentReceiverMutability = ReceiverMutability::ReadOnly;
  suppressedProjectedPlaceReads.clear();
  constructorDepth = 0;
  destructorDepth = 0;
  functionDepth = 0;
  loopDepth = 0;
  switchDepth = 0;
  lambdaDepth = 0;
  unsafeDepth = 0;
  suppressLoanPlaceAccessDepth = 0;
  lambdaUncapturedLocals.clear();
  currentReturnType = SemanticType::Unknown;
  currentLambdaReturn.reset();
}

auto SemanticVisitor::Impl::check(const Program &program) -> bool {
  if (adoptedPreamble != nullptr)
    return checkResumed(program);
  resetRequestState(&program);
  analyzedProgram = &program;
  validateModuleExports(program.declarations());

  const auto registrationStart = std::chrono::steady_clock::now();
  registerDeclarations(program.declarations());
  // Registration may have asked for an enum before its payloads were complete.
  for (const SemanticType &type : semanticModel.recordedEnumInstances())
    (void)enumTypeFor(type);
  catalog.seal();
  registrationSymbolCeiling = semanticModel.database().symbolIdentityCeiling();
  valueFlow.beginBody(catalog);
  throwIfCancelled();
  if (workMetrics != nullptr) {
    workMetrics->semanticRegistrationMicroseconds += static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - registrationStart)
            .count());
  }
  if (registrationObserver)
    (*registrationObserver)();
  const auto bodyStart = std::chrono::steady_clock::now();
  analyzeBodies(program.declarations(), nullptr);
  recordLifetimeNames(program);
  if (workMetrics != nullptr) {
    workMetrics->semanticBodyMicroseconds += static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - bodyStart)
            .count());
  }
  throwIfCancelled();
  if (capturedMemberQuery())
    return false;
  const auto finalizationStart = std::chrono::steady_clock::now();
  bindRecordedCallables();
  declareRecordedStatics();
  discoverOwnedCallableContracts();
  semanticModel.finalizeCallableForwardings();
  finalizeOwnerlessTextContracts();
  finalizeTextDependentValues();
  discoverOwnedCallableValueParameters();
  validateOnceCallableForwardings();
  validateOwnedCallableArguments();
  validateProvisionalCallableArguments();
  validateConfinedCallableContracts();
  validateConfinedCallableUses();
  semanticModel.finalizeCallableArguments();
  finalizeCThreadRequirements();
  finalizeRawBorrowContracts();
  // A prefix is not a program: initialization and the hosted entry are
  // planned by the analysis that resumes from it.
  if (!buildingPreamble)
    finalizeProgramInitialization(program);
  semanticModel.finalizeOccurrences();
  finalizeAdvisoryDiagnostics();
  catalog.assertUnchangedSinceSeal();
  if (workMetrics != nullptr) {
    workMetrics->semanticFinalizationMicroseconds += static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - finalizationStart)
            .count());
  }
  // A staged worker copied the model part way through the analysis; the
  // concrete requests that follow stage against the completed model.
  stagedWorker = {};
  lateDemandReady = trustedBodies == TrustedBodyAnalysis::Reachable;
  settleConstantRefusals();
  settleOmittedRefusals();
  return !hadError();
}

auto SemanticVisitor::Impl::registerDeclarations(const StmtList &declarations)
    -> void {
  const RegistrationFloor &floor = registrationFloor;
  registerNamespaces(declarations, {});
  throwIfCancelled();
  registerNamespaceAliases(declarations, {});
  throwIfCancelled();
  registerConstraintPredicateDeclarations(declarations, {});
  throwIfCancelled();
  registerTypeAliases(declarations, {});
  throwIfCancelled();
  registerEnums(declarations, {});
  throwIfCancelled();
  registerConcepts(declarations, {});
  throwIfCancelled();
  registerEnumGenericParameters();
  throwIfCancelled();
  genericDefaultConstants.clear();
  registerClasses(declarations, {});
  throwIfCancelled();
  for (ClassId id = floor.classes + 1; id <= classes.size(); ++id)
    resolveClassGenericDefaults(id);
  for (EnumId id = floor.enums + 1; id <= enums.size(); ++id)
    resolveEnumGenericDefaults(id);
  resolveTypeAliases();
  throwIfCancelled();
  for (ClassId id = floor.classes + 1; id <= classes.size(); ++id) {
    resolveClassArgumentPatterns(id);
  }
  registerClassSpecializations(declarations, {});
  throwIfCancelled();
  resolveConcepts();
  throwIfCancelled();
  // Class and enum generic parameters register before type aliases resolve
  // and before later classes exist, so their inline concept constraints
  // resolve only now.
  resolveDeferredInlineConceptConstraints();
  throwIfCancelled();
  registerConformances(declarations, {});
  throwIfCancelled();
  refreshTypeAliasProjections();
  throwIfCancelled();
  recordClassTypeIdentities();
  throwIfCancelled();
  resolveEnumPayloads();
  throwIfCancelled();
  resolveClassInheritance();
  throwIfCancelled();
  genericDefaultConstants.clear();
  registerFunctionGenericParameters(declarations, {}, false);
  throwIfCancelled();
  // The constants recorded here stay known: signatures and their schemes are
  // resolved before the bindings are evaluated.
  // Neither this nor the steps after the classes' members are known change what
  // a type is.
  const auto rememberTypes = [&] {
    catalog.typeFacts =
        std::make_shared<typename decltype(catalog.typeFacts)::element_type>();
  };
  rememberTypes();
  registerNamespaceSymbols(declarations, {});
  catalog.typeFacts.reset();
  throwIfCancelled();
  bindConformanceOperations();
  throwIfCancelled();
  collectRootNativeStorageSymbols(declarations);
  throwIfCancelled();
  collectClassMembers(declarations, {});
  throwIfCancelled();
  bindOutOfClassDefinitions(declarations, {});
  throwIfCancelled();
  if (requireFunctionDefinitions) {
    for (const auto &owner : registering(classes, floor.classes)) {
      for (const auto &[name, member] : owner.members) {
        for (const auto &candidate : member.symbol.overloads) {
          if (candidate.virtualMethod && !candidate.pureVirtual &&
              candidate.bodyDeclaration() != nullptr &&
              !candidate.bodyDeclaration()->body()) {
            requireFunctionDefinition(candidate, candidate.declaration->name());
          }
        }
      }
    }
  }
  recordClassFieldSymbols();
  throwIfCancelled();
  validateOrdinaryClassLayouts();
  registerGlobalBorrowStorage(declarations, {});
  throwIfCancelled();
  resolveInheritedMembers();
  throwIfCancelled();
  validateNativeRecords();
  validateNativeFacingNamespaces(declarations);
  validateStoredReferenceContracts();
  rememberTypes();
  resolveFunctionBorrowSummaries();
  throwIfCancelled();
  validateInterfaceCapabilities();
  recordClassTypes();
  if (compilerTypeClasses.contains(CompilerTypeKind::SyntaxTokens))
    semanticModel.classifySyntaxRecords();
  throwIfCancelled();
  rememberTypes();
  recordClassLifecycles();
  throwIfCancelled();
  registerDesignatedConstructors();
  throwIfCancelled();
  const auto checkOverloads = [&](const Symbol &symbol) {
    for (std::size_t right = 1; right < symbol.overloads.size(); ++right)
      for (std::size_t left = 0; left < right; ++left)
        warnCheckedOverloadOverlap(symbol.overloads[left],
                                   symbol.overloads[right]);
  };
  catalog.namespaceSymbols.forEachValue(checkOverloads);
  for (auto &[_, symbols] : catalog.internalNamespaceSymbols)
    symbols.forEachValue(checkOverloads);
  for (const auto &owner : classes)
    for (const auto &[_, member] : owner.members)
      checkOverloads(member.symbol);
}

bool SemanticVisitor::Impl::capturedMemberQuery() const {
  if (!concreteMemberCapture.value_or(false))
    return false;
  const auto &context = semanticModel.completionContext();
  return context && context->kind == SemanticCompletionKind::Member &&
         sourceGraph && context->sourceUnit == sourceGraph->entryUnit();
}

auto SemanticVisitor::Impl::analyzeBodies(const StmtList &declarations,
                                          const LateFinalizationScope *scope)
    -> void {
  beginScope();
  measureTopLevelStatements = workMetrics != nullptr;
  bodyPhaseActive = true;
  analyzeDeclarationAttributes();
  // A resumed analysis adds to the prefix it started from.
  auto reachable = std::make_shared<std::unordered_set<const FunctionDecl *>>();
  if (lexicallyReachableFunctions)
    *reachable = *lexicallyReachableFunctions;
  indexLexicallyReachableFunctions(declarations, *reachable);
  lexicallyReachableFunctions = std::move(reachable);
  {
    FunctionDemandScope demandScope(
        semanticModel, trustedBodies == TrustedBodyAnalysis::Reachable
                           ? &demandedFunctions
                           : nullptr);
    runLexicalPass(declarations);
    measureTopLevelStatements = false;
    // All declarations have supplied their signatures, visibility and docs.
    // The member candidates already contain the compiler's selected receiver
    // access and substituted types. Unrelated deferred bodies and the
    // program-wide diagnostic and lowering passes consume other facts.
    if (capturedMemberQuery()) {
      bodyPhaseActive = false;
      endScope();
      return;
    }
    analyzeDeferredBodies();
    recordAsks();
  }
  // Named rows use ordinary call resolution, but must invoke the declaration
  // carrying the row rather than silently selecting another overload.
  if (!hadError()) {
    for (const FunctionInfo *function : semanticModel.testFunctions()) {
      const auto *wrapper = function->declaration;
      if (!wrapper || !wrapper->generatedTestCaseTarget())
        continue;
      const auto *statement =
          stmtAs<ExpressionStmt>(wrapper->body()->statements().front().get());
      const auto *call = exprAs<Call>(statement->expression().get());
      const auto *resolved = semanticModel.findCall(*call);
      const auto *target =
          semanticModel.findFunction(*wrapper->generatedTestCaseTarget());
      if (!resolved || !target || resolved->function != target->id)
        diagnostics.push_back(makeDiagnostic(
            DiagnosticId::InvalidFunctionContract, statement->expressionStart(),
            {"Test case arguments must select the annotated function, not "
             "another overload."}));
    }
  }
  bodyPhaseActive = false;
  // A resumed analysis records and validates only what it added.
  lateFinalization = scope;
  recordGenericDefaultConstantUses();
  validateDefaultArgumentCycles();
  lateFinalization = nullptr;
  endScope();
}

auto SemanticVisitor::Impl::check(const Expr &expr) -> bool {
  resetRequestState(nullptr);
  beginScope();
  analyze(expr);
  endScope();
  semanticModel.finalizeOccurrences();
  settleConstantRefusals();
  settleOmittedRefusals();
  return !hadError();
}

auto SemanticVisitor::Impl::settleOmittedRefusals() -> void {
  if (hadError()) {
    std::erase_if(diagnostics, std::mem_fn(&Diagnostic::omittedRefusal));
    return;
  }
  for (auto &diagnostic : diagnostics)
    if (std::exchange(diagnostic.omittedRefusal, false))
      diagnostic.severity = DiagnosticSeverity::Error;
}

auto SemanticVisitor::Impl::hadError() const -> bool {
  return std::any_of(diagnostics.begin(), diagnostics.end(),
                     [](const Diagnostic &diagnostic) {
                       return diagnostic.severity == DiagnosticSeverity::Error;
                     });
}

auto SemanticVisitor::Impl::errors() const
    -> const std::vector<SemanticDiagnostic> & {
  return diagnostics;
}

auto SemanticVisitor::Impl::expressionType() const -> SemanticType {
  return currentType;
}

auto SemanticVisitor::Impl::model() const -> const SemanticModel & {
  return semanticModel;
}

auto SemanticVisitor::Impl::takeModel() -> SemanticModel {
  semanticModel.adoptExpansionArena(std::move(expansionArena),
                                    std::move(synthesizedExpressions));
  expansionArena.clear();
  synthesizedExpressions.clear();
  return std::move(semanticModel);
}

auto SemanticVisitor::Impl::traitsFor(const SemanticType &type) const
    -> SemanticTypeTraits {
  return typeTraits(type);
}

auto SemanticVisitor::Impl::containsOwningPayloadEnum(
    const SemanticType &type) const -> bool {
  if (type.kind == SemanticType::Enum) {
    return requiresActiveCleanupFor(type);
  }
  if (type.kind == SemanticType::Class || type.kind == SemanticType::Lambda) {
    // Nominal values and closure environments own their concrete fields through
    // their ordinary lifecycle contracts. Type arguments are not stored
    // ownership edges: nominal metadata and callable signatures may name T.
    // Direct enum fields and captures are validated at their declarations.
    return false;
  }
  if (type.kind == SemanticType::Reference ||
      type.kind == SemanticType::RawPointer) {
    // An indirection does not transport the referent's ownership state.
    // Referent construction and storage retain their own lifecycle checks.
    return false;
  }
  return std::any_of(type.arguments.begin(), type.arguments.end(),
                     [&](const SemanticType &argument) {
                       return containsOwningPayloadEnum(argument);
                     });
}

auto SemanticVisitor::Impl::validateOwningPayloadEnumByValueBoundary(
    const SemanticType &type, const Token &location, std::string_view boundary,
    bool directTransport) -> void {
  if (type.kind == SemanticType::TypePack) {
    // A concrete parameter pack expands into independent formals, not an
    // aggregate that contains their ownership. Apply the ordinary boundary
    // contract to every element, retaining the callable's eligibility.
    for (const auto &element : type.arguments) {
      validateOwningPayloadEnumByValueBoundary(element, location, boundary,
                                               directTransport);
    }
    return;
  }
  if (!containsOwningPayloadEnum(type)) {
    return;
  }
  if (directTransport && type.kind == SemanticType::Enum) {
    return;
  }
  Diagnostic diagnostic =
      makeDiagnostic("GTI-S2067", DiagnosticPhase::Semantics, location,
                     "Owning payload enum type '" + typeSpelling(type) +
                         "' cannot cross a by-value " + std::string(boundary) +
                         " boundary in this slice.");
  diagnostic.hints.emplace_back(
      type.kind == SemanticType::Enum
          ? "Use an ordinary non-polymorphic GTI callable definition for "
            "direct owning payload-enum transport, or pass it by checked "
            "reference."
          : "Use an ordinary class or struct with a verified owning field "
            "lifecycle, or pass the enum directly by checked reference; "
            "this structural transport family is not yet supported.");
  diagnostics.emplace_back(std::move(diagnostic));
}

auto SemanticVisitor::Impl::attachDeclarationDocumentation(
    SymbolId symbol, const Stmt &declaration) -> void {
  const std::optional<std::string> &documentation =
      declaration.documentationMarkdown();
  if (symbol != 0 && documentation && !documentation->empty()) {
    semanticModel.setSymbolDocumentation(symbol, *documentation);
  }
}

auto SemanticVisitor::Impl::attachTokenDocumentation(SymbolId symbol,
                                                     const Token &declaration)
    -> void {
  if (symbol != 0 && declaration.leadingDocumentationMarkdown &&
      !declaration.leadingDocumentationMarkdown->empty()) {
    semanticModel.setSymbolDocumentation(
        symbol, *declaration.leadingDocumentationMarkdown);
  }
}

// What the current instance of `function` states before its body is checked.
auto SemanticVisitor::Impl::concreteSignature(const FunctionInfo &function)
    -> FunctionInfo {
  FunctionInfo concreteFunction = function;
  concreteFunction.completeReturnBorrow.reset();
  concreteFunction.restoresReferenceResult = false;
  concreteFunction.restoredBorrowFields.clear();
  // This concrete body records its own relays.
  concreteFunction.publishedTextFields.clear();
  const GenericSubstitution substitution{.types = instanceTypeSubstitution,
                                         .values = instanceValueSubstitution};
  concreteFunction.returnType =
      substituteType(concreteFunction.returnType, substitution);
  for (SemanticType &parameter : concreteFunction.parameterTypes) {
    parameter = substituteType(parameter, substitution);
  }
  for (AppliedConceptRequirement &requirement : concreteFunction.requirements) {
    for (SemanticType &argument : requirement.arguments) {
      argument = substituteType(argument, substitution);
    }
  }
  // A callable pattern's result this instance makes borrowed states its
  // invocation lanes as its contract.
  if (const FunctionDecl *syntax = function.bodyDeclaration();
      syntax != nullptr &&
      patternResultContract(*syntax, concreteFunction.returnType))
    concreteFunction.explicitReturnBorrowOrigin = true;
  // A contract over a pack names expanded lanes, which exist only here. An
  // async task's suppliers are the parameters this instance makes borrowing.
  if (concreteFunction.explicitReturnBorrowOrigin &&
      (containsOpenTypeParameter(function.returnType) || function.isAsync ||
       relaysTask(function) ||
       std::any_of(
           concreteFunction.parameterTypes.begin(),
           concreteFunction.parameterTypes.end(), [](const SemanticType &type) {
             return type.kind == SemanticType::TypePack && type.concretePack;
           }))) {
    resolveGenericReturnBorrowContract(function, concreteFunction);
  }
  // A generic class method relays its receiver's fields as this instance's
  // types make them text (L-OWN-02).
  const SemanticType concreteOwner =
      concreteFunction.ownerClass == 0
          ? SemanticType::Unknown
          : substituteType(openClassType(concreteFunction.ownerClass),
                           substitution);
  concreteFunction.returnedTextReference =
      textReferenceReturnSummary(concreteFunction, concreteOwner);
  // Text-view relays (L-OWN-02) keep their own derivation until text views
  // get a signature rule; stored-field refinement is body inference.
  if (!concreteFunction.explicitReturnBorrowOrigin) {
    if (const std::optional<FunctionReturnBorrowSummary> dynamicText =
            dynamicTextReturnBorrowSummary(concreteFunction, concreteOwner)) {
      concreteFunction.returnBorrowOrigin = dynamicText->origin;
      concreteFunction.returnBorrowParameter = dynamicText->parameter;
      concreteFunction.returnBorrowAccess = dynamicText->access;
      concreteFunction.returnBorrowPlace = dynamicText->place;
      if (!dynamicText->fields.empty())
        concreteFunction.returnBorrowFields = dynamicText->fields;
    } else if (concreteFunction.returnBorrowOrigin == BorrowOriginKind::None) {
      const FunctionReturnBorrowSummary borrow = functionReturnBorrowSummary(
          concreteFunction.returnType, concreteFunction.parameterTypes,
          concreteFunction.ownerClass, concreteFunction.staticMember,
          concreteFunction.intrinsic, exactMovedReturnParameter(function),
          false, function.bodyDeclaration());
      concreteFunction.returnBorrowOrigin = borrow.origin;
      concreteFunction.returnBorrowParameter = borrow.parameter;
      concreteFunction.returnBorrowAccess = borrow.access;
      concreteFunction.returnBorrowParameters = borrow.parameters;
      concreteFunction.returnBorrowPlace = borrow.place;
    }
  }
  // RFC 0004: contracts come only from signatures. The base origin is the
  // signature's elision; an unannotated borrowed result is bounded by every
  // eligible input, and MIR checks the body against that bound.
  if (!concreteFunction.explicitReturnBorrowOrigin &&
      concreteFunction.returnBorrowOrigin == BorrowOriginKind::None) {
    const FunctionReturnBorrowSummary borrow = functionReturnBorrowSummary(
        concreteFunction.returnType, concreteFunction.parameterTypes,
        concreteFunction.ownerClass, concreteFunction.staticMember,
        concreteFunction.intrinsic, exactMovedReturnParameter(function), false,
        function.bodyDeclaration());
    concreteFunction.returnBorrowOrigin = borrow.origin;
    concreteFunction.returnBorrowParameter = borrow.parameter;
    concreteFunction.returnBorrowAccess = borrow.access;
    concreteFunction.returnBorrowParameters = borrow.parameters;
    concreteFunction.returnBorrowPlace = borrow.place;
  }
  narrowToTypeParameterSuppliers(concreteFunction, function);
  if (!concreteFunction.explicitReturnBorrowOrigin &&
      concreteFunction.returnBorrowOrigin == BorrowOriginKind::None &&
      implicitStaticCarrierResult(
          concreteFunction.returnType, concreteFunction.parameterTypes,
          concreteFunction.ownerClass, concreteFunction.staticMember,
          concreteFunction.intrinsic)) {
    concreteFunction.returnBorrowOrigin = BorrowOriginKind::Global;
    concreteFunction.returnBorrowAccess = AccessMode::ReadOnly;
    concreteFunction.returnBorrowPlace.reset();
  }
  if (concreteFunction.declaration)
    concreteFunction.referenceResultSuppliers = referenceResultSuppliers(
        *concreteFunction.declaration, concreteFunction);
  if (const FunctionDecl *syntax = concreteFunction.bodyDeclaration())
    if (auto complete = signatureCompleteReturnBorrow(
            concreteFunction, syntax->receiverMutability(), concreteOwner)) {
      // The complete contract also owns the field mapping call lowering
      // publishes for a carrier (or member reference) result.
      if (concreteFunction.returnType.kind == SemanticType::Class ||
          (concreteFunction.returnType.kind == SemanticType::Reference &&
           concreteFunction.ownerClass))
        concreteFunction.returnBorrowFields = complete->dependencies;
      concreteFunction.completeReturnBorrow = std::move(*complete);
    }
  return concreteFunction;
}

auto SemanticVisitor::Impl::functionInstanceSignature(
    FunctionId functionId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &functionTypeArguments,
    const std::vector<CompileTimeValue> &functionValueArguments)
    -> std::optional<FunctionInfo> {
  InstanceAnalysisScope scope(*this, {.kind = InstanceAnalysisKind::Function,
                                      .declaration = functionId,
                                      .classTypes = classTypeArguments,
                                      .classValues = classValueArguments,
                                      .types = functionTypeArguments,
                                      .values = functionValueArguments});
  std::optional<FunctionInfo> signature;
  if (const FunctionInfo *function = scope.baseModel.findFunction(functionId);
      function && function->declaration) {
    prepareInstanceAnalysis();
    instanceAnalysisActive = true;
    instanceBaseModel = &scope.baseModel;
    if (prepareInstanceContext(*function, classTypeArguments,
                               classValueArguments, functionTypeArguments,
                               functionValueArguments)) {
      signature = concreteSignature(*function);
      finishInstanceContext(*function);
    }
  }
  const auto checked = scope.finish();
  return hasErrorDiagnostics(checked.diagnostics) ? std::nullopt : signature;
}

auto SemanticVisitor::Impl::analyzeFunctionInstance(
    FunctionId functionId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &functionTypeArguments,
    const std::vector<CompileTimeValue> &functionValueArguments)
    -> SemanticInstanceAnalysis {
  const bool defaultsOnly = std::exchange(defaultArgumentsOnly, false);
  if (!defaultsOnly)
    recordInstanceWork(WorkKind::SemanticFunctionInstance);
  InstanceAnalysisScope scope(*this, {.kind = InstanceAnalysisKind::Function,
                                      .declaration = functionId,
                                      .classTypes = classTypeArguments,
                                      .classValues = classValueArguments,
                                      .types = functionTypeArguments,
                                      .values = functionValueArguments});
  const FunctionInfo *function = scope.baseModel.findFunction(functionId);
  if (function == nullptr || function->declaration == nullptr) {
    return scope.finish();
  }

  prepareInstanceAnalysis();
  instanceAnalysisActive = true;
  instanceBaseModel = &scope.baseModel;
  if (!prepareInstanceContext(*function, classTypeArguments,
                              classValueArguments, functionTypeArguments,
                              functionValueArguments)) {
    return scope.finish();
  }
  const bool ownerRejected =
      function->ownerClass != 0 &&
      concreteClassAssertionsFail(function->ownerClass, classTypeArguments,
                                  classValueArguments);
  beginAssertionTracking();
  semanticModel.record(*function->declaration, concreteSignature(*function));
  defaultArgumentsOnly = defaultsOnly;
  function->bodyDeclaration()->accept(*this);
  validateDefaultArgumentCycles(false);
  finalizeOwnerlessTextContracts();
  finalizeTextDependentValues();
  finalizeRawBorrowContracts();
  semanticModel.finalizeCallableArguments();
  endAssertionTracking(ownerRejected);
  finishInstanceContext(*function);
  return scope.finish();
}

auto SemanticVisitor::Impl::analyzeConstructorInstance(
    ConstructorId constructorId,
    const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &constructorTypeArguments,
    const std::vector<CompileTimeValue> &constructorValueArguments)
    -> SemanticInstanceAnalysis {
  const bool defaultsOnly = std::exchange(defaultArgumentsOnly, false);
  const ConstructorInfo *constructor = nullptr;
  for (const ClassInfo &owner : classes) {
    if (owner.designatedConstructor &&
        owner.designatedConstructor->id == constructorId) {
      constructor = &*owner.designatedConstructor;
      break;
    }
    if (owner.reversedDesignatedConstructor &&
        owner.reversedDesignatedConstructor->id == constructorId) {
      constructor = &*owner.reversedDesignatedConstructor;
      break;
    }
    const auto found =
        std::find_if(owner.constructors.begin(), owner.constructors.end(),
                     [constructorId](const ConstructorInfo &candidate) {
                       return candidate.id == constructorId;
                     });
    if (found != owner.constructors.end()) {
      constructor = &*found;
      break;
    }
  }
  InstanceAnalysisScope scope(*this, {.kind = InstanceAnalysisKind::Constructor,
                                      .declaration = constructorId,
                                      .classTypes = classTypeArguments,
                                      .classValues = classValueArguments,
                                      .types = constructorTypeArguments,
                                      .values = constructorValueArguments});
  if (constructor == nullptr || constructor->declaration == nullptr) {
    return scope.finish();
  }

  prepareInstanceAnalysis();
  instanceAnalysisActive = true;
  instanceBaseModel = &scope.baseModel;
  if (!prepareClassInstanceContext(constructor->owner, classTypeArguments,
                                   classValueArguments)) {
    return scope.finish();
  }
  std::size_t typeIndex = 0;
  std::size_t valueIndex = 0;
  for (const GenericParameterInfo &parameter : constructor->genericParameters) {
    if (parameter.pack) {
      std::vector<SemanticType> elements(
          constructorTypeArguments.begin() +
              static_cast<std::ptrdiff_t>(typeIndex),
          constructorTypeArguments.end());
      instanceTypeSubstitution.insert_or_assign(
          parameter.id,
          SemanticType::concreteTypePack(parameter.id, std::move(elements)));
      typeIndex = constructorTypeArguments.size();
    } else if (parameter.value) {
      if (valueIndex >= constructorValueArguments.size()) {
        finishClassInstanceContext();
        return scope.finish();
      }
      instanceValueSubstitution.insert_or_assign(
          parameter.id, constructorValueArguments[valueIndex++]);
    } else {
      if (typeIndex >= constructorTypeArguments.size()) {
        finishClassInstanceContext();
        return scope.finish();
      }
      instanceTypeSubstitution.insert_or_assign(
          parameter.id, constructorTypeArguments[typeIndex++]);
    }
  }
  const bool ownerRejected = concreteClassAssertionsFail(
      constructor->owner, classTypeArguments, classValueArguments);
  beginAssertionTracking();
  defaultArgumentsOnly = defaultsOnly;
  constructor->declaration->accept(*this);
  validateDefaultArgumentCycles(false);
  semanticModel.finalizeCallableArguments();
  endAssertionTracking(ownerRejected);
  finishClassInstanceContext();
  return scope.finish();
}

auto SemanticVisitor::Impl::analyzeDestructorInstance(
    ClassId classId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments)
    -> SemanticInstanceAnalysis {
  InstanceAnalysisScope scope(*this, {.kind = InstanceAnalysisKind::Destructor,
                                      .declaration = classId,
                                      .classTypes = classTypeArguments,
                                      .classValues = classValueArguments});
  const ClassTypeInfo *classType = scope.baseModel.findClassType(classId);
  const ClassLifecycleInfo *lifecycle =
      classType == nullptr || classType->declaration == nullptr
          ? nullptr
          : scope.baseModel.findClassLifecycle(*classType->declaration);
  if (lifecycle == nullptr || !lifecycle->declaredDestructor ||
      lifecycle->declaredDestructor->declaration == nullptr) {
    return scope.finish();
  }

  prepareInstanceAnalysis();
  if (!prepareClassInstanceContext(classId, classTypeArguments,
                                   classValueArguments)) {
    return scope.finish();
  }
  const bool ownerRejected = concreteClassAssertionsFail(
      classId, classTypeArguments, classValueArguments);
  beginAssertionTracking();
  lifecycle->declaredDestructor->declaration->accept(*this);
  endAssertionTracking(ownerRejected);
  finishClassInstanceContext();
  return scope.finish();
}

auto SemanticVisitor::Impl::analyzeClassFieldInitializers(
    ClassId classId, const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments)
    -> SemanticInstanceAnalysis {
  InstanceAnalysisScope scope(
      *this, {.kind = InstanceAnalysisKind::ClassFieldInitializers,
              .declaration = classId,
              .classTypes = classTypeArguments,
              .classValues = classValueArguments});
  const ClassTypeInfo *classType = scope.baseModel.findClassType(classId);
  if (classType == nullptr || classType->declaration == nullptr) {
    return scope.finish();
  }

  prepareInstanceAnalysis();
  if (!prepareClassInstanceContext(classId, classTypeArguments,
                                   classValueArguments)) {
    return scope.finish();
  }
  // A failed assertion states why the instance is invalid. The rest of the
  // instance is still analyzed so its facts stay complete, but only static
  // assertions report (see beginAssertionTracking).
  beginAssertionTracking();
  // A member analysis that needed the outcome first may already know that
  // the instance's assertions hold; holding assertions report nothing.
  if (const std::optional<bool> fails = knownConcreteClassAssertionOutcome(
          classId, classTypeArguments, classValueArguments);
      !fails || *fails) {
    const auto assertionStart = static_cast<std::ptrdiff_t>(diagnostics.size());
    const std::uint64_t needsBefore = bodyNeedSerial();
    analyzeConcreteClassStaticAssertions(classType->declaration->members());
    const bool rejected =
        std::any_of(diagnostics.begin() + assertionStart, diagnostics.end(),
                    [](const SemanticDiagnostic &diagnostic) {
                      return diagnostic.severity == DiagnosticSeverity::Error;
                    });
    if (!classType->genericParameters.empty() &&
        declaresConcreteClassStaticAssertions(
            classType->declaration->members()))
      recordConcreteClassAssertionOutcome(classId, classTypeArguments,
                                          classValueArguments, rejected,
                                          needsBefore);
  }
  if (const auto *primary =
          semanticModel.findClassLifecycle(*classType->declaration)) {
    auto concrete = *primary;
    const SemanticType concreteType = SemanticType::classType(
        classId, classTypeArguments, classValueArguments);
    concrete.traits = typeTraits(concreteType);
    if (concrete.defaultConstructor == SpecialMemberStatus::Generated)
      concrete.defaultConstructor =
          classCanUseStructuralDefaultConstruction(concreteType)
              ? SpecialMemberStatus::Generated
              : SpecialMemberStatus::Deleted;
    else if (concrete.defaultConstructor == SpecialMemberStatus::Declared &&
             !declaredDefaultConstructorApplies(concreteType))
      concrete.defaultConstructor = SpecialMemberStatus::Deleted;
    // Absence of an open-primary operation is not an explicit '= delete'.
    // The ordinary concrete structural trait query owns availability.
    concrete.copyConstructor = concrete.traits.copyable
                                   ? SpecialMemberStatus::Generated
                                   : SpecialMemberStatus::Deleted;
    concrete.moveConstructor = concrete.traits.movable
                                   ? SpecialMemberStatus::Generated
                                   : SpecialMemberStatus::Deleted;
    concrete.copyAssignment = concrete.traits.copyAssignable
                                  ? SpecialMemberStatus::Generated
                                  : SpecialMemberStatus::Deleted;
    concrete.moveAssignment = concrete.traits.moveAssignable
                                  ? SpecialMemberStatus::Generated
                                  : SpecialMemberStatus::Deleted;
    semanticModel.record(*classType->declaration, std::move(concrete));
  }
  // Substitution can make aliases and class-owned method packs ill-formed
  // even when no method is called. Validate their types in the concrete
  // owner scope rather than deferring object-position errors to C++ emission.
  const auto validateMemberTypes = [&](const auto &self,
                                       const StmtList &members) -> void {
    for (const StmtPtr &member : members) {
      if (const auto *conditional = stmtAs<ConditionalStmt>(member.get())) {
        if (const StmtList *branch = conditional->activeBranch(target)) {
          self(self, *branch);
        }
      } else if (const auto *alias = stmtAs<TypeAliasDecl>(member.get())) {
        validateTypeWithSyntax(alias->target());
        if (const TypeAliasInfo *primary =
                semanticModel.findTypeAlias(*alias)) {
          TypeAliasInfo concrete = *primary;
          concrete.type = typeOf(alias->target());
          validateTypeAliasReference(alias->target(), concrete.type, alias);
          semanticModel.record(*alias, std::move(concrete));
        }
      } else if (const auto *function = stmtAs<FunctionDecl>(member.get());
                 function != nullptr && !function->parameters().empty() &&
                 function->parameters().back().pack) {
        const auto &parameters = genericParametersFor(*function);
        beginTypeParameterScope(parameters);
        validateFunctionPacks(*function, parameters);
        endTypeParameterScope();
      }
    }
  };
  validateMemberTypes(validateMemberTypes, classType->declaration->members());
  for (const ClassFieldTypeInfo &field : classType->fields) {
    if (field.declaration != nullptr) {
      field.declaration->accept(*this);
      if (requestSession.collectingRawResult &&
          requestSession.collectingRawResult->defaultOwner == classId &&
          field.declaration->initializer()) {
        auto fields = rawPointerFields(field.declaration->initializer().get());
        const auto *member =
            findMember(openClassType(classId), field.declaration->name());
        if (member) {
          for (auto &entry : fields)
            entry.projections.insert(
                entry.projections.begin(),
                {.kind = PlaceProjectionKind::Field,
                 .field = toolingSymbolFor(member->symbol)});
          collectRawResultFields(fields, {}, {}, true);
        }
      }
    }
  }
  for (const ClassFieldTypeInfo &field : classType->staticFields) {
    if (field.declaration != nullptr) {
      field.declaration->accept(*this);
    }
  }
  endAssertionTracking(false);
  finishClassInstanceContext();
  return scope.finish();
}

auto SemanticVisitor::Impl::visitAccessSpecifierDecl(
    const AccessSpecifierDecl &) -> void {}

auto SemanticVisitor::Impl::visitEnumDecl(const EnumDecl &stmt) -> void {
  const DeclarationOrderScope declarationOrder{*this, stmt};
  const EnumTypeInfo *info = semanticModel.findEnumType(stmt);
  if (info != nullptr) {
    beginTypeParameterScope(info->genericParameters);
    const EnumInfo &registered = enums[info->id - 1];
    if (registered.defaultsState == EnumInfo::DefaultsState::Resolved)
      validateNominalGenericDefaults(stmt.genericParameters(),
                                     registered.genericParameters);
  }
  const SemanticType type = info == nullptr ? SemanticType::Unknown
                                            : SemanticType::enumType(info->id);
  const SymbolId symbol = recordToolingSymbol(
      stmt.name(), SymbolKind::Enum,
      info == nullptr ? stmt.name().lexeme : info->qualifiedName, type);
  attachDeclarationDocumentation(symbol, stmt);
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(stmt.name()),
       .kind = SemanticOccurrenceKind::EnumType,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = stmt.name().lexeme,
       .type = type,
       .enumType = &stmt});
  for (std::size_t index = 0; index < stmt.enumerators().size(); ++index) {
    const EnumeratorDecl &enumerator = stmt.enumerators()[index];
    const SymbolId enumeratorSymbol = recordToolingSymbol(
        enumerator.name, SymbolKind::Enumerator,
        (info == nullptr ? stmt.name().lexeme : info->qualifiedName) +
            "::" + enumerator.name.lexeme,
        type);
    attachTokenDocumentation(enumeratorSymbol, enumerator.name);
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(enumerator.name),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = enumeratorSymbol,
         .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
         .name = enumerator.name.lexeme,
         .type = type});
    for (std::size_t payloadIndex = 0; payloadIndex < enumerator.payload.size();
         ++payloadIndex) {
      const Parameter &parameter = enumerator.payload[payloadIndex];
      recordTypeUse(parameter.type);
      if (parameter.defaultArgument) {
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2077", DiagnosticPhase::Semantics,
            parameter.defaultArgument->equal,
            "Default arguments are not supported on payload-enum fields.");
        diagnostic.hints.emplace_back(
            "Construct each payload variant with every field explicitly.");
        diagnostics.emplace_back(std::move(diagnostic));
      }
      if (parameter.name.lexeme.empty()) {
        continue;
      }
      const SemanticType fieldType =
          info != nullptr && index < info->enumerators.size() &&
                  payloadIndex < info->enumerators[index].payloadTypes.size()
              ? info->enumerators[index].payloadTypes[payloadIndex]
              : SemanticType::Unknown;
      const SymbolId fieldSymbol = recordToolingSymbol(
          parameter.name, SymbolKind::Field,
          (info == nullptr ? stmt.name().lexeme : info->qualifiedName) +
              "::" + enumerator.name.lexeme + "::" + parameter.name.lexeme,
          fieldType);
      semanticModel.recordOccurrence(
          {.sourceUnit = currentSourceUnit,
           .span = tokenSpan(parameter.name),
           .kind = SemanticOccurrenceKind::Symbol,
           .symbol = fieldSymbol,
           .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
           .name = parameter.name.lexeme,
           .type = fieldType});
    }
  }
  if (info != nullptr) {
    endTypeParameterScope();
  }
}

auto SemanticVisitor::Impl::enterUnsafeRegion(const Token &keyword,
                                              bool expression) -> void {
  ++unsafeDepth;
  requestSession.activeUnsafeBlocks.push_back(&keyword);
  // A generic body can acquire a required operation only after concrete
  // selection. Do not suggest removing its permission from symbolic evidence.
  const bool genericFunction =
      currentFunctionDeclaration != nullptr &&
      !currentFunctionDeclaration->genericParameters().empty();
  const bool genericClass =
      currentClass && !classInfo(*currentClass).genericParameters.empty();
  if (!instanceAnalysisActive && !genericFunction && !genericClass &&
      !isCompilerTrustedRequester(keyword)) {
    requestSession.unsafeBlockCandidates.push_back(
        {.keyword = &keyword,
         .expression = expression,
         .owner = currentProgramEffectOwner});
  }
}

auto SemanticVisitor::Impl::leaveUnsafeRegion() -> void {
  requestSession.activeUnsafeBlocks.pop_back();
  --unsafeDepth;
}

auto SemanticVisitor::Impl::visitBlockStmt(const BlockStmt &stmt) -> void {
  if (stmt.isUnsafe())
    enterUnsafeRegion(*stmt.unsafeKeyword(), false);
  beginScope();
  analyze(stmt.statements());
  endScope();
  if (stmt.isUnsafe())
    leaveUnsafeRegion();
}

// The work visitClassDecl does before its members (tooling symbol, base and
// field validation, generic scope), shared with the resumable lexical pass.
// The caller has set currentClass; this leaves the class's type-parameter
// scope open.
auto SemanticVisitor::Impl::beginClassBody(const ClassDecl &stmt,
                                           const ClassInfo &info,
                                           const SemanticType &type) -> void {
  if (stmt.exactSpecialization() &&
      stmt.exactSpecialization()->name.segments.size() > 1) {
    const NamePath namespacePath(std::vector<Token>(
        stmt.exactSpecialization()->name.segments.begin(),
        stmt.exactSpecialization()->name.segments.end() - 1));
    recordQualifiedPathUses(namespacePath, true);
  }
  const SymbolId symbol = recordToolingSymbol(
      stmt.name(),
      stmt.kind() == ClassKind::Struct ? SymbolKind::Struct : SymbolKind::Class,
      stmt.isExactSpecialization()
          ? typeSpelling(type)
          : qualifiedName(info.namespaceScope, stmt.name().lexeme),
      type, false, !stmt.isForwardDeclaration());
  attachDeclarationDocumentation(symbol, stmt);
  OccurrenceRole roles = OccurrenceRole::Declaration;
  if (!stmt.isForwardDeclaration()) {
    roles |= OccurrenceRole::Definition;
  }
  semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                  .span = tokenSpan(stmt.name()),
                                  .kind = SemanticOccurrenceKind::ClassType,
                                  .symbol = symbol,
                                  .roles = roles,
                                  .name = stmt.name().lexeme,
                                  .type = type,
                                  .traits = typeTraits(type),
                                  .classType = &stmt});
  currentNamespace = info.namespaceScope;
  beginTypeParameterScope(info.genericParameters);
  if (info.defaultsState == ClassInfo::DefaultsState::Resolved)
    validateNominalGenericDefaults(stmt.genericParameters(),
                                   info.genericParameters);
  for (const BaseSpecifier &base : stmt.bases()) {
    if (declarationChecked(stmt.name()))
      break;
    validateType(base.type);
    validateReferencePlacement(base.type, false, "base type");
  }
  if (info.constructors.empty() && !info.designatedConstructor &&
      !info.cAbiRecord && !info.cOpaqueHandle &&
      info.kind != ClassKind::Union) {
    for (const FieldInfo &field : info.fields) {
      const auto member = info.members.find(field.declaration->name().lexeme);
      const bool storedReference =
          member != info.members.end() &&
          member->second.symbol.type.kind == SemanticType::Reference;
      const bool nominalDefault =
          member != info.members.end() &&
          member->second.symbol.type.kind == SemanticType::Class &&
          isDefaultInitializable(member->second.symbol.type, true);
      if (!field.declaration->initializer() && !storedReference &&
          !nominalDefault) {
        report(field.declaration->name(),
               "Class and struct fields must have an initializer or be "
               "initialized by a constructor.");
      }
    }
  }
}

// The work visitClassDecl does after its members.
auto SemanticVisitor::Impl::endClassBody(const ClassInfo &info) -> void {
  for (const std::optional<ConstructorInfo> *generated :
       {&info.designatedConstructor, &info.reversedDesignatedConstructor}) {
    if (!*generated) {
      continue;
    }
    // Reserve declaration identities for the lowered inventory. Analyze the
    // generated body only when concrete HIR selects it, like an instance.
    const auto &constructor = **generated;
    for (std::size_t i = 0; i < constructor.parameterTypes.size(); ++i) {
      const Parameter &parameter = constructor.declaration->parameters()[i];
      const SemanticType &type = constructor.parameterTypes[i];
      BindingInfo binding = bindingInfo(type, AccessMode::ReadOnly);
      binding.symbol = recordParameterBinding(parameter, type);
      semanticModel.record(parameter, std::move(binding));
    }
  }
}

auto SemanticVisitor::Impl::visitClassDecl(const ClassDecl &stmt) -> void {
  const DeclarationOrderScope declarationOrder{*this, stmt};
  const auto registered = classDeclIds.find(&stmt);
  if (registered == classDeclIds.end()) {
    return;
  }
  const std::optional<ClassId> enclosingClass = currentClass;
  const std::vector<std::string> enclosingNamespace = currentNamespace;
  currentClass = registered->second;
  const ClassInfo &info = classInfo(*currentClass);
  const SemanticType type = openClassType(info.id);
  beginClassBody(stmt, info, type);
  beginScope();
  for (const auto &[name, member] : info.members) {
    scopes.back().emplace(name, member.symbol);
  }
  analyze(stmt.members());
  endClassBody(info);
  endScope();
  endTypeParameterScope();
  currentNamespace = enclosingNamespace;
  currentClass = enclosingClass;
}

// constexpr for ( [mut] type IDENTIFIER : sequence ) statement
//
// The sequence is a value whose class type carries exactly one type pack; its
// elements are the pack's types. Each element gets its own copy of
// `{ binding; body }`, analysed in order in a scope of its own with the
// binding initialized to a default-constructed element. A sequence type that
// with unresolved cardinality or element storage defers to concrete reanalysis.
// A fixed list of empty constexpr descriptors can already be expanded even
// when the types they describe remain symbolic.
auto SemanticVisitor::Impl::visitConstexprForStmt(const ConstexprForStmt &stmt)
    -> void {
  const PhaseTimeScope timeScope("constexpr-for");
  const SemanticType sequenceType = analyze(stmt.sequence());
  if (sequenceType == SemanticType::Unknown) {
    semanticModel.recordConstexprForExpansion(stmt, std::nullopt);
    return;
  }
  const std::optional<std::vector<SemanticType>> elements =
      compileTimeSequenceElements(sequenceType);
  const bool symbolicElementStorage =
      elements &&
      std::any_of(
          elements->begin(), elements->end(), [&](const SemanticType &element) {
            if (!containsOpenTypeParameter(element))
              return false;
            const auto *owner = classInfo(element);
            return !owner || !owner->fields.empty() || !owner->bases.empty() ||
                   !isConstexprDefaultConstructible(element);
          });
  if ((!elements || symbolicElementStorage) &&
      containsOpenTypeParameter(sequenceType)) {
    semanticModel.recordConstexprForExpansion(stmt, std::nullopt);
    bodyFlow.deferredGenericFlow = true;
    requestSession.deferredFlowOwners.insert(currentProgramEffectOwner);
    return;
  }
  if (!elements) {
    report(stmt.colon(),
           "A 'constexpr for' sequence must be a value of a class whose "
           "generic arguments are one type pack; '" +
               typeSpelling(sequenceType) + "' is not.",
           "GTI-S2107");
    semanticModel.recordConstexprForExpansion(stmt, std::nullopt);
    return;
  }
  // Both limits are checked before any copy is analysed, so an over-budget
  // statement expands nothing.
  const bool tooManyElements =
      elements->size() > compileLimits.constexprForElements;
  if (tooManyElements || constexprForExpandedBodies + elements->size() >
                             compileLimits.constexprForCopies) {
    auto CompileLimits::*const limit =
        tooManyElements ? &CompileLimits::constexprForElements
                        : &CompileLimits::constexprForCopies;
    report(stmt.forKeyword(),
           tooManyElements
               ? "This 'constexpr for' statement has " +
                     std::to_string(elements->size()) +
                     " elements, more than its limit of " +
                     std::to_string(compileLimits.constexprForElements) +
                     " elements per statement."
               : "This 'constexpr for' statement would expand " +
                     std::to_string(elements->size()) + " more bodies after " +
                     std::to_string(constexprForExpandedBodies) +
                     " already expanded in this declaration, more than its "
                     "limit of " +
                     std::to_string(compileLimits.constexprForCopies) +
                     " expanded bodies per declaration.",
           "GTI-S2108");
    diagnostics.back().hints.push_back(
        compileLimitHint(compileLimitInfo(limit), compileLimits.*limit));
    semanticModel.recordConstexprForExpansion(stmt, std::nullopt);
    return;
  }
  constexprForExpandedBodies += elements->size();

  ConstexprForExpansion expanded;
  struct EmittedDiagnostic {
    std::string code;
    SourceSpan span;
    std::string message;
  };
  std::vector<EmittedDiagnostic> emitted;
  for (std::size_t index = 0; index < elements->size(); ++index) {
    const SemanticType &element = (*elements)[index];
    // Every copy gets an expansion id stamped on its tokens, so declarations
    // inside it have identities of their own (see Token::expansion).
    const std::uint32_t expansion = ++nextExpansion;
    // The element binding: `[constexpr] auto name = <element>()`. It is
    // constexpr when the element is a constant the evaluator can produce, so
    // `if constexpr` and `static_assert` may read it; a plain value otherwise.
    ExprPtr initializer = cloneExpr(*stmt.elementInitializer(), expansion);
    const Call *initializerCopy = exprAs<Call>(initializer.get());
    const bool constantElement =
        stmt.bindingMutability() != Mutability::Mutable &&
        isConstexprDefaultConstructible(element);
    const Token &anchor = stmt.constexprKeyword();
    Token bindingName = stmt.bindingName();
    bindingName.expansion = expansion;
    AstCloneResult binding;
    binding.statement = std::make_shared<VariableDecl>(
        stmt.bindingMutability(), stmt.bindingType(), bindingName,
        std::move(initializer), std::nullopt, false,
        constantElement
            ? std::optional<Token>{Token(
                  TokenKind::CONSTEXPR, "constexpr", std::monostate{},
                  anchor.position, anchor.line, anchor.source, false, true)}
            : std::nullopt,
        false, false,
        stmt.bindingMutability() == Mutability::Mutable
            ? std::optional<Token>{Token(
                  TokenKind::MUT, "mut", std::monostate{}, anchor.position,
                  anchor.line, anchor.source, false, true)}
            : std::nullopt);
    AstCloneResult body = cloneStmt(*stmt.body(), expansion);
    if (!binding.statement || !body.statement || initializerCopy == nullptr) {
      report(stmt.forKeyword(),
             "Function, class, enum, concept, alias and namespace "
             "declarations are not supported inside a 'constexpr for' body.",
             "GTI-S2109");
      semanticModel.recordConstexprForExpansion(stmt, std::nullopt);
      return;
    }
    StmtList statements;
    statements.push_back(std::move(binding.statement));
    statements.push_back(std::move(body.statement));
    auto block = std::make_shared<BlockStmt>(std::move(statements));
    if (stmt.body()->extent()) {
      block->setExtent(*stmt.body()->extent());
    }
    const std::size_t diagnosticsBefore = diagnostics.size();
    constexprForFrames.push_back(
        {.expansion = expansion,
         .origin = {{LambdaSite::Iteration, sourceUnitFor(anchor),
                     anchor.position, index + 1},
                    anchor.expansion},
         .initializer = initializerCopy,
         .element = element});
    analyze(block);
    constexprForFrames.pop_back();
    // Name the element in every diagnostic the copy produced, and drop the
    // ones an earlier element already produced word for word.
    const std::string context = "while expanding 'constexpr for' for element " +
                                std::to_string(index) + " of type '" +
                                typeSpelling(element) + "'";
    for (std::size_t position = diagnosticsBefore;
         position < diagnostics.size();) {
      Diagnostic &diagnostic = diagnostics[position];
      const bool duplicate = std::any_of(
          emitted.begin(), emitted.end(), [&](const EmittedDiagnostic &seen) {
            return seen.code == diagnostic.code &&
                   seen.span == diagnostic.primary &&
                   seen.message == diagnostic.message;
          });
      if (duplicate) {
        diagnostics.erase(diagnostics.begin() +
                          static_cast<std::ptrdiff_t>(position));
        continue;
      }
      emitted.push_back({.code = diagnostic.code,
                         .span = diagnostic.primary,
                         .message = diagnostic.message});
      diagnostic.related.push_back(
          {.span = tokenSpan(stmt.bindingName()), .message = context});
      ++position;
    }
    expansionArena.push_back(block);
    expanded.iterations.push_back(
        {.element = element, .block = std::move(block)});
  }
  semanticModel.recordConstexprForExpansion(stmt, std::move(expanded));
}

// field.get(owner) / field.get_mut(owner) on a std::meta::field<T, I>
// metaobject: the call denotes the projected place `owner.<field>` and is
// analysed as exactly that expression, synthesized here and aliased from the
// call, so access control, borrowing, mutability and lowering are the
// ordinary field-access rules at this call site.
auto SemanticVisitor::Impl::analyzeMetaFieldAccess(
    const Call &expr, const Get &member, const SemanticType &fieldObject,
    bool mutableAccess) -> void {
  const IntrinsicKind intrinsic = mutableAccess ? IntrinsicKind::MetaFieldGetMut
                                                : IntrinsicKind::MetaFieldGet;
  if (expr.arguments().size() != 1 || !expr.typeArguments().empty() ||
      fieldObject.arguments.size() != 1 ||
      fieldObject.valueArguments.size() != 1) {
    report(expr.paren(),
           "Reflected field access takes exactly one owner argument.",
           "GTI-S2019");
    currentType = SemanticType::Unknown;
    return;
  }
  const SemanticType &owner = fieldObject.arguments.front();
  const CompileTimeValue &index = fieldObject.valueArguments.front();
  const AccessMode access =
      mutableAccess ? AccessMode::Mutable : AccessMode::ReadOnly;
  if (containsOpenTypeParameter(owner) ||
      index.kind != CompileTimeValue::UInt64) {
    // Symbolic: the exact field type is the computed compiler type, which
    // concrete reanalysis rewrites together with the access below.
    const ClassId computed = compilerTypeClass(CompilerTypeKind::MetaFieldType);
    currentType = computed == 0
                      ? SemanticType::Unknown
                      : SemanticType::classType(computed, {owner}, {index});
    semanticModel.record(
        expr, ResolvedCallInfo{.returnType = currentType,
                               .typeArguments = {owner},
                               .valueArguments = {index},
                               .intrinsic = intrinsic,
                               .borrowOrigin = BorrowOriginKind::Argument,
                               .borrowArgument = 0,
                               .borrowAccess = access});
    return;
  }
  const std::optional<MetaFieldFacts> facts =
      metaFieldFacts(owner, index.value);
  if (!facts) {
    report(expr.paren(),
           "Field index " + std::to_string(index.value) +
               " is out of range for '" + typeSpelling(owner) +
               "', which has " + std::to_string(metaFieldCount(owner)) +
               " instance field(s).",
           "GTI-S2111");
    currentType = SemanticType::Unknown;
    return;
  }
  // The owner argument must satisfy the declared `T&` parameter: the
  // descriptor names a field of `T`, and a same-named field of another type
  // is not it (GitHub #5).
  if (const SemanticType *argumentType =
          semanticModel.findType(*expr.arguments().front())) {
    SemanticType actual = *argumentType;
    if (actual.kind == SemanticType::Reference &&
        actual.arguments.size() == 1) {
      actual = SemanticType(actual.arguments.front());
    }
    if (actual != SemanticType::Unknown && !containsOpenTypeParameter(actual) &&
        !isSameOrDerivedClass(actual, owner)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2003", DiagnosticPhase::Semantics,
          expressionToken(*expr.arguments().front()),
          "Argument 1 has type '" + typeSpelling(actual) +
              "' but the field describes '" + typeSpelling(owner) +
              "'; reflected access takes the described owner.");
      diagnostic.related.push_back(
          {tokenSpan(facts->declaration->name()), "Field declared here."});
      diagnostics.emplace_back(std::move(diagnostic));
      currentType = SemanticType::Unknown;
      return;
    }
  }
  const Token &anchor = member.name();
  const auto generated = [&](TokenKind kind, std::string lexeme) {
    return Token(kind, std::move(lexeme), std::monostate{}, anchor.position,
                 anchor.line, anchor.source, false, true);
  };
  ExprPtr projected = std::make_unique<Get>(
      cloneExpr(*expr.arguments().front()), generated(TokenKind::DOT, "."),
      generated(TokenKind::IDENTIFIER, facts->name));
  // A receiver with effects (a call producing the metaobject) still runs,
  // exactly once and before the owner, as the left operand of a comma whose
  // value and place are the projection (GitHub #4).
  if (!isEffectFreeMetaReceiver(*member.object())) {
    // Grouped like the source form `(receiver, owner.field)`: a grouping is a
    // place expression for lowering, so the projection stays a place.
    projected = std::make_unique<Grouping>(std::make_unique<Binary>(
        cloneExpr(*member.object()), generated(TokenKind::COMMA, ","),
        std::move(projected)));
  }
  std::shared_ptr<const Expr> projection = std::move(projected);
  synthesizedExpressions.push_back(projection);
  const Expr &alias = semanticModel.recordExpressionAlias(expr, projection);
  const bool enclosingReflectedAccess = analyzingReflectedFieldAccess;
  analyzingReflectedFieldAccess = true;
  const SemanticType result = analyze(alias);
  analyzingReflectedFieldAccess = enclosingReflectedAccess;
  const ExpressionInfo *info = semanticModel.findExpression(alias);
  if (mutableAccess && result != SemanticType::Unknown &&
      (info == nullptr || info->category != ValueCategory::Place ||
       info->access != AccessMode::Mutable)) {
    report(expr.paren(),
           "'get_mut' requires a writable field place; '" + facts->name +
               "' is not writable here (the field is immutable or the owner "
               "is read-only).",
           "GTI-S2112");
  } else if (mutableAccess) {
    // The writable place required above is a mutable use of the owner's
    // binding for GTI-S2096, even when the access only reads the field.
    if (const SemanticPlace place = semanticPlace(&alias);
        place.root != nullptr)
      recordMutableBindingUse(toolingSymbolFor(*place.root));
  }
  currentType = result;
  // No borrow origin: the call *is* the place its alias denotes, and every
  // place-aware pass reads it through the alias.
  semanticModel.record(expr, ResolvedCallInfo{.returnType = result,
                                              .typeArguments = {owner},
                                              .valueArguments = {index},
                                              .intrinsic = intrinsic,
                                              .borrowAccess = access});
  if (const PlaceKey *place = semanticModel.findPlace(alias)) {
    semanticModel.recordPlace(expr, *place);
  }
  semanticModel.recordPlaceSelection(expr, nextPlaceSelectionId++);
}

// `field.attribute<A>()` / `type.attribute<A>()`: the constant object that the
// declaration's `[[A(...)]]` application denotes. The call carries that
// constant for compile-time readers and is aliased to a designated
// construction of `A` from the application's own arguments, so a run-time
// reader builds the same value through ordinary struct construction.
auto SemanticVisitor::Impl::analyzeMetaAttributeAccess(
    const Call &expr, const Get &member, const SemanticType &metaObject,
    bool typeSubject) -> void {
  const IntrinsicKind intrinsic = typeSubject
                                      ? IntrinsicKind::MetaTypeAttribute
                                      : IntrinsicKind::MetaFieldAttribute;
  if (!expr.arguments().empty() || expr.typeArguments().size() != 1 ||
      metaObject.arguments.size() != 1 ||
      metaObject.valueArguments.size() != (typeSubject ? 0U : 1U)) {
    report(expr.paren(),
           "'attribute' takes the attribute type as its one generic argument "
           "and no call arguments.",
           "GTI-S2019");
    currentType = SemanticType::Unknown;
    return;
  }
  validateType(expr.typeArguments().front());
  const SemanticType attribute = typeOf(expr.typeArguments().front());
  if (attribute == SemanticType::Unknown) {
    currentType = SemanticType::Unknown;
    return;
  }
  const SemanticType &subject = metaObject.arguments.front();
  const std::optional<CompileTimeValue> index =
      typeSubject ? std::nullopt
                  : std::optional(metaObject.valueArguments.front());
  const ClassInfo *attributeClass =
      attribute.kind == SemanticType::Class ? classInfo(attribute) : nullptr;
  if (!containsOpenTypeParameter(attribute) &&
      (attributeClass == nullptr || !attributeClass->attributeType)) {
    report(expr.typeArguments().front().name.last(),
           "'" + typeSpelling(attribute) + "' is not an attribute type.",
           "GTI-S2113");
    currentType = SemanticType::Unknown;
    return;
  }
  currentType = attribute;
  ResolvedCallInfo resolved{.returnType = attribute,
                            .typeArguments = {subject, attribute},
                            .intrinsic = intrinsic};
  if (index) {
    resolved.valueArguments = {*index};
  }
  if (containsOpenTypeParameter(subject) ||
      containsOpenTypeParameter(attribute) ||
      (index && index->kind != CompileTimeValue::UInt64)) {
    semanticModel.record(expr, resolved);
    return;
  }
  const std::vector<ResolvedDeclarationAttribute> *attributes =
      declarationAttributesOf(subject, index ? std::optional(index->value)
                                             : std::nullopt);
  if (attributes == nullptr) {
    if (index) {
      report(expr.paren(),
             "Field index " + std::to_string(index->value) +
                 " is out of range for '" + typeSpelling(subject) +
                 "', which has " + std::to_string(metaFieldCount(subject)) +
                 " instance field(s).",
             "GTI-S2111");
    } else {
      report(expr.paren(),
             "'" + typeSpelling(subject) + "' has no declaration attributes.",
             "GTI-S2116");
    }
    currentType = SemanticType::Unknown;
    return;
  }
  const auto found =
      std::find_if(attributes->begin(), attributes->end(),
                   [&](const ResolvedDeclarationAttribute &candidate) {
                     return candidate.type == attribute.classId;
                   });
  if (found == attributes->end() || found->syntax == nullptr) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2116", DiagnosticPhase::Semantics, expr.paren(),
        (index ? "Field " + std::to_string(index->value) + " of '" : "Type '") +
            typeSpelling(subject) + "' has no attribute '" +
            typeSpelling(attribute) + "'.");
    diagnostic.hints.emplace_back(
        "Test for the attribute with has_attribute<A>() before reading it.");
    diagnostics.emplace_back(std::move(diagnostic));
    currentType = SemanticType::Unknown;
    return;
  }
  semanticModel.record(expr, resolved);
  semanticModel.recordConstant(expr, found->value);

  // The run-time alias: `A{.field = argument, ...}` over clones of the
  // application's arguments; omitted fields take their declaration defaults.
  const Token &anchor = member.name();
  const auto generated = [&](TokenKind kind, std::string lexeme) {
    return Token(kind, std::move(lexeme), std::monostate{}, anchor.position,
                 anchor.line, anchor.source, false, true);
  };
  const DeclarationAttribute &syntax = *found->syntax;
  ExprList arguments;
  std::vector<Token> designators;
  arguments.reserve(syntax.arguments.size());
  designators.reserve(syntax.arguments.size());
  for (std::size_t position = 0; position < syntax.arguments.size();
       ++position) {
    arguments.push_back(cloneExpr(*syntax.arguments[position], 0));
    if (!syntax.designators.empty()) {
      designators.push_back(syntax.designators[position]);
    } else if (position < attributeClass->fields.size() &&
               attributeClass->fields[position].declaration != nullptr) {
      designators.push_back(generated(
          TokenKind::IDENTIFIER,
          attributeClass->fields[position].declaration->name().lexeme));
    }
  }
  auto construction = std::make_shared<DirectInitializer>(
      generated(TokenKind::LEFT_BRACE, "{"), std::move(arguments),
      generated(TokenKind::RIGHT_BRACE, "}"), std::move(designators));
  synthesizedExpressions.push_back(construction);
  const Expr &alias = semanticModel.recordExpressionAlias(expr, construction);
  const std::optional<SemanticType> enclosingType = contextualInitializerType;
  const Expr *enclosingExpression = contextualInitializerExpression;
  contextualInitializerType = attribute;
  contextualInitializerExpression = &alias;
  const SemanticType constructed = analyze(alias);
  contextualInitializerType = enclosingType;
  contextualInitializerExpression = enclosingExpression;
  currentType = constructed == SemanticType::Unknown ? constructed : attribute;
}

// `field<T, I>().default_value()`: the value of the field's declared default
// initializer, evaluated where the call is. Semantics aliases the call to a
// clone of that initializer, analysed under the field's type like the
// declaration itself; a field without an initializer is rejected.
auto SemanticVisitor::Impl::analyzeMetaFieldDefault(
    const Call &expr, const Get &member, const SemanticType &fieldObject)
    -> void {
  if (!expr.arguments().empty() || !expr.typeArguments().empty() ||
      fieldObject.arguments.size() != 1 ||
      fieldObject.valueArguments.size() != 1) {
    report(expr.paren(), "'default_value' takes no arguments.", "GTI-S2019");
    currentType = SemanticType::Unknown;
    return;
  }
  const SemanticType &owner = fieldObject.arguments.front();
  const CompileTimeValue &index = fieldObject.valueArguments.front();
  if (containsOpenTypeParameter(owner) ||
      index.kind != CompileTimeValue::UInt64) {
    // Symbolic: the field type is the computed compiler type, rewritten by
    // concrete reanalysis together with the alias below.
    const ClassId computed = compilerTypeClass(CompilerTypeKind::MetaFieldType);
    currentType = computed == 0
                      ? SemanticType::Unknown
                      : SemanticType::classType(computed, {owner}, {index});
    semanticModel.record(
        expr, ResolvedCallInfo{.returnType = currentType,
                               .typeArguments = {owner},
                               .valueArguments = {index},
                               .intrinsic = IntrinsicKind::MetaFieldDefault});
    return;
  }
  const std::optional<MetaFieldFacts> facts =
      metaFieldFacts(owner, index.value);
  if (!facts) {
    report(expr.paren(),
           "Field index " + std::to_string(index.value) +
               " is out of range for '" + typeSpelling(owner) +
               "', which has " + std::to_string(metaFieldCount(owner)) +
               " instance field(s).",
           "GTI-S2111");
    currentType = SemanticType::Unknown;
    return;
  }
  if (facts->declaration == nullptr || !facts->declaration->initializer()) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2119", DiagnosticPhase::Semantics, member.name(),
        "Field '" + facts->name + "' of '" + typeSpelling(owner) +
            "' declares no default initializer.");
    diagnostic.hints.emplace_back(
        "Test for a default with has_default() before reading it.");
    diagnostics.emplace_back(std::move(diagnostic));
    currentType = SemanticType::Unknown;
    return;
  }
  semanticModel.record(
      expr, ResolvedCallInfo{.returnType = facts->type,
                             .typeArguments = {owner},
                             .valueArguments = {index},
                             .intrinsic = IntrinsicKind::MetaFieldDefault});
  std::shared_ptr<const Expr> clone =
      cloneExpr(*facts->declaration->initializer(), 0);
  synthesizedExpressions.push_back(clone);
  const Expr &alias = semanticModel.recordExpressionAlias(expr, clone);
  // The initializer's names resolve where the field was declared, not where
  // `default_value` is called: analyse the clone in the owner's namespace,
  // source unit and class, as the declaration itself is analysed.
  const ClassInfo &ownerInfo = classInfo(owner.classId);
  const auto enclosingNamespace = currentNamespace;
  const SourceUnitId enclosingUnit = currentSourceUnit;
  const std::optional<ClassId> enclosingClass = currentClass;
  const bool enclosingFieldInitializer = analyzingFieldInitializer;
  const std::optional<SemanticType> enclosingType = contextualInitializerType;
  const Expr *enclosingExpression = contextualInitializerExpression;
  currentNamespace = ownerInfo.namespaceScope;
  currentSourceUnit = ownerInfo.sourceUnit;
  currentClass = owner.classId;
  analyzingFieldInitializer = true;
  contextualInitializerType = facts->type;
  contextualInitializerExpression = &alias;
  const SemanticType produced = analyze(alias);
  contextualInitializerType = enclosingType;
  contextualInitializerExpression = enclosingExpression;
  analyzingFieldInitializer = enclosingFieldInitializer;
  currentClass = enclosingClass;
  currentSourceUnit = enclosingUnit;
  currentNamespace = enclosingNamespace;
  currentType = produced == SemanticType::Unknown ? produced : facts->type;
}

// The descriptor selects a declaration at compile time. Alias its invocation
// to one ordinary member call, with that declaration as the only candidate.
// The ordinary call owns receiver, argument, access, loan and dispatch checks;
// its HIR/MIR lowering is unchanged.
auto SemanticVisitor::Impl::analyzeMetaMethodInvoke(
    const Call &expr, const Get &member, const SemanticType &methodObject)
    -> void {
  if (expr.arguments().empty() || methodObject.arguments.size() != 1 ||
      methodObject.valueArguments.size() != 1) {
    report(expr.paren(),
           "Reflected instance invocation requires a receiver followed by "
           "the method arguments.",
           "GTI-S2125");
    currentType = SemanticType::Unknown;
    return;
  }
  const SemanticType &owner = methodObject.arguments.front();
  const CompileTimeValue &index = methodObject.valueArguments.front();
  if (containsOpenTypeParameter(owner) ||
      index.kind != CompileTimeValue::UInt64) {
    // Concrete generic reanalysis repeats selection with a fixed identity.
    const ClassId result = compilerTypeClass(CompilerTypeKind::MetaReturnType);
    currentType = result == 0
                      ? SemanticType::Unknown
                      : SemanticType::classType(result, {owner}, {index});
    return;
  }
  const std::optional<MetaMethodFacts> facts =
      metaMethodFacts(owner, index.value);
  if (!facts) {
    report(expr.paren(),
           "Method index " + std::to_string(index.value) +
               " is out of range for '" + typeSpelling(owner) + "'.",
           "GTI-S2111");
    currentType = SemanticType::Unknown;
    return;
  }
  if (facts->staticMember || facts->operatorMethod) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2125", DiagnosticPhase::Semantics, expr.paren(),
        facts->staticMember
            ? "A static method has no instance receiver and cannot use "
              "method.invoke in this profile."
            : "An operator method cannot use method.invoke in this profile.");
    diagnostic.related.push_back({tokenSpan(facts->declaration->name()),
                                  "Reflected method declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
    currentType = SemanticType::Unknown;
    return;
  }
  const Token &anchor = member.name();
  const auto generated = [&](TokenKind kind, std::string lexeme) {
    return Token(kind, std::move(lexeme), std::monostate{}, anchor.position,
                 anchor.line, anchor.source, false, true);
  };
  ExprPtr receiver = cloneExpr(*expr.arguments().front());
  // The callee already checked the descriptor expression, including its
  // transfers and effects. Preserve that source evaluation as an alias
  // prelude instead of cloning and checking it a second time.
  const Expr *prelude = isEffectFreeMetaReceiver(*member.object())
                            ? nullptr
                            : member.object().get();
  auto selected =
      std::make_unique<Get>(std::move(receiver), generated(TokenKind::DOT, "."),
                            generated(TokenKind::IDENTIFIER, facts->name));
  const Get *selectedGet = selected.get();
  ExprList arguments;
  arguments.reserve(expr.arguments().size() - 1);
  for (std::size_t i = 1; i < expr.arguments().size(); ++i)
    arguments.push_back(cloneExpr(*expr.arguments()[i]));
  auto call = std::make_shared<Call>(std::move(selected), expr.typeArguments(),
                                     expr.paren(), std::move(arguments));
  reflectedMethodTargets.emplace(selectedGet, facts->declaration);
  synthesizedExpressions.push_back(call);
  const Expr &alias = semanticModel.recordExpressionAlias(expr, call, prelude);
  const std::size_t diagnosticStart = diagnostics.size();
  currentType = analyze(alias);
  if (prelude != nullptr) {
    validateSequencedTransientLoans(member.object(), call->callee(),
                                    expr.paren());
    for (const ExprPtr &argument : call->arguments())
      validateSequencedTransientLoans(member.object(), argument, expr.paren());
  }
  if (currentType == SemanticType::Unknown &&
      diagnostics.size() == diagnosticStart &&
      semanticModel.findCall(*call) == nullptr)
    report(expr.paren(),
           "The selected reflected method is unavailable through this "
           "receiver; use a receiver whose member set includes the "
           "selected declaration.",
           "GTI-S2125");
  if (const ResolvedCallInfo *selectedCall = semanticModel.findCall(*call)) {
    // Source-level borrow queries still visit the written invocation. Its
    // first argument is the ordinary call's receiver, so translate just the
    // selected result origin into the written argument geometry. Execution
    // and the full callable contract remain owned by the checked alias.
    const bool fromReceiver =
        selectedCall->borrowOrigin == BorrowOriginKind::Receiver;
    semanticModel.record(
        expr, ResolvedCallInfo{
                  .returnType = selectedCall->returnType,
                  .borrowOrigin = fromReceiver ? BorrowOriginKind::Argument
                                               : selectedCall->borrowOrigin,
                  .borrowArgument =
                      fromReceiver ? 0
                                   : selectedCall->borrowArgument +
                                         (selectedCall->borrowOrigin ==
                                                  BorrowOriginKind::Argument
                                              ? 1
                                              : 0),
                  .borrowAccess = selectedCall->borrowAccess,
                  .borrowPlace = selectedCall->borrowPlace});
  }
  // The source call and its checked alias denote the same returned value.
  // Preserve the selected call's exact reference/borrow origins for bindings
  // and flow checks that query the source expression before HIR lowering.
  if (const auto *dependencies = semanticModel.findBorrowDependencySet(alias))
    semanticModel.recordBorrowDependencySet(expr, *dependencies);
}

auto SemanticVisitor::Impl::isEffectFreeMetaReceiver(
    const Expr &expression) const -> bool {
  // Even an empty descriptor read can initialize lazy storage, access a
  // foreign object or invoke a conversion. Only ordinary inert places and
  // trusted empty default construction may disappear.
  const SymbolId symbol = semanticModel.findResolvedSymbol(expression);
  if (isThreadLocalStorage(symbol) ||
      semanticModel.findForeignStorage(symbol) != nullptr ||
      semanticModel.findOperator(expression) != nullptr ||
      semanticModel.findContextualConversion(expression) != nullptr)
    return false;
  switch (expression.exprKind()) {
  case ExprKind::Variable:
  case ExprKind::This:
  case ExprKind::QualifiedName:
  case ExprKind::LiteralExpr:
    return true;
  case ExprKind::Grouping:
    return isEffectFreeMetaReceiver(
        *static_cast<const Grouping &>(expression).expression());
  case ExprKind::Get: {
    const auto &member = static_cast<const Get &>(expression);
    // Arrow may execute a user-defined accessor before reaching the field.
    return member.access().kind != TokenKind::ARROW &&
           isEffectFreeMetaReceiver(*member.object());
  }
  case ExprKind::Call: {
    // Default construction of an empty metaobject has no effects.
    const auto &call = static_cast<const Call &>(expression);
    const ResolvedConstructionInfo *construction =
        semanticModel.findConstruction(call);
    const SemanticType *type = semanticModel.findType(call);
    return construction != nullptr && call.arguments().empty() &&
           type != nullptr && type->kind == SemanticType::Class &&
           type->classId != 0 && type->classId <= classes.size() &&
           classInfo(type->classId).compilerType != CompilerTypeKind::None;
  }
  default:
    return false;
  }
}

// `gti_internal::meta_construct<T>(values...)`: `T` built through its
// designated constructor from one value per instance field, in declaration
// order, under ordinary construction, ownership transfer and rollback.
auto SemanticVisitor::Impl::analyzeMetaConstructCall(const Call &expr) -> void {
  if (expr.typeArguments().size() != 1) {
    report(expr.paren(),
           "std::meta::construct takes the constructed type as its one "
           "generic argument.",
           "GTI-S2019");
    currentType = SemanticType::Unknown;
    return;
  }
  validateType(expr.typeArguments().front());
  const SemanticType subject =
      selectExactClassSpecialization(typeOf(expr.typeArguments().front()));
  std::vector<SemanticType> argumentTypes;
  bool open = containsOpenTypeParameter(subject);
  for (const ExprPtr &argument : expr.arguments()) {
    argumentTypes.push_back(analyze(argument));
    const SemanticType &argumentType = argumentTypes.back();
    if (argumentType.kind == SemanticType::TypePack) {
      // A concrete pack lists its element types; only an unexpanded pack
      // parameter is still symbolic.
      open = open || !argumentType.concretePack ||
             std::any_of(argumentType.arguments.begin(),
                         argumentType.arguments.end(),
                         [&](const SemanticType &element) {
                           return containsOpenTypeParameter(element);
                         });
    } else {
      open = open || containsOpenTypeParameter(argumentType);
    }
  }
  if (subject == SemanticType::Unknown) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (open) {
    // Symbolic: concrete reanalysis selects the construction.
    currentType = subject;
    semanticModel.record(
        expr, ResolvedCallInfo{.returnType = subject,
                               .typeArguments = {subject},
                               .intrinsic = IntrinsicKind::MetaConstruct});
    return;
  }
  const ClassInfo *owner =
      subject.kind == SemanticType::Class ? classInfo(subject) : nullptr;
  if (owner == nullptr || owner->kind != ClassKind::Struct ||
      !owner->reversedDesignatedConstructor) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2118", DiagnosticPhase::Semantics, expr.paren(),
        "std::meta::construct<" + typeSpelling(subject) +
            "> requires a struct eligible for designated construction: public "
            "value fields, no bases, and no constructors other than a "
            "structural default.");
    diagnostic.hints.emplace_back(
        "Construct other types through their own constructors; structural "
        "construction never bypasses them.");
    diagnostics.emplace_back(std::move(diagnostic));
    currentType = SemanticType::Unknown;
    return;
  }
  selectingDesignatedConstructor = true;
  analyzeConstructorCall(expr, subject.classId, subject.arguments,
                         subject.valueArguments, argumentTypes,
                         expr.arguments(), expr.paren());
  selectingDesignatedConstructor = false;
}

auto SemanticVisitor::Impl::builtinTypeToken(const SemanticType &type,
                                             const Token &anchor)
    -> std::optional<Token> {
  const auto generated = [&](TokenKind kind, std::string lexeme) {
    return Token(kind, std::move(lexeme), std::monostate{}, anchor.position,
                 anchor.line, anchor.source, false, true);
  };
  switch (type.kind) {
  case SemanticType::Int8:
    return generated(TokenKind::INT8, "int8_t");
  case SemanticType::Int16:
    return generated(TokenKind::INT16, "int16_t");
  case SemanticType::Int32:
    return generated(TokenKind::INT32, "int32_t");
  case SemanticType::Int64:
    return generated(TokenKind::INT64, "int64_t");
  case SemanticType::UInt8:
    return generated(TokenKind::UINT8, "uint8_t");
  case SemanticType::UInt16:
    return generated(TokenKind::UINT16, "uint16_t");
  case SemanticType::UInt32:
    return generated(TokenKind::UINT32, "uint32_t");
  case SemanticType::UInt64:
    return generated(TokenKind::UINT64, "uint64_t");
  case SemanticType::Float:
    return generated(TokenKind::FLOAT, "float");
  case SemanticType::Double:
    return generated(TokenKind::DOUBLE, "double");
  case SemanticType::Bool:
    return generated(TokenKind::BOOL, "bool");
  case SemanticType::Char:
    return generated(TokenKind::CHAR, "char");
  default:
    return std::nullopt;
  }
}

auto SemanticVisitor::Impl::constantLiteralExpression(
    const ConstantValue &value, const SemanticType &type,
    const Token &anchor) const -> ExprPtr {
  const auto generated = [&](TokenKind kind, std::string lexeme,
                             Literal literal = std::monostate{}) {
    return Token(kind, std::move(lexeme), std::move(literal), anchor.position,
                 anchor.line, anchor.source, false, true);
  };
  const auto literal = [&](TokenKind kind, std::string lexeme,
                           Literal content) -> ExprPtr {
    Literal copy = content;
    return std::make_unique<LiteralExpr>(
        generated(kind, std::move(lexeme), std::move(copy)),
        std::move(content));
  };
  const auto builtinToken = [&]() -> std::optional<Token> {
    return isInteger(type) ? builtinTypeToken(type, anchor) : std::nullopt;
  };
  if (const auto *text = constantText(value)) {
    if (type.kind != SemanticType::StringView &&
        type.kind != SemanticType::CString) {
      return nullptr;
    }
    return literal(TokenKind::STRING_LITERAL, "\"" + std::string(*text) + "\"",
                   Literal{std::string(*text)});
  }
  if (const auto *flag = std::get_if<bool>(&value)) {
    if (type != SemanticType::Bool) {
      return nullptr;
    }
    return literal(*flag ? TokenKind::TRUE : TokenKind::FALSE,
                   *flag ? "true" : "false", Literal{*flag});
  }
  if (const auto *character = std::get_if<CharacterLiteral>(&value)) {
    if (type != SemanticType::Char) {
      return nullptr;
    }
    return literal(TokenKind::CHARACTER_LITERAL,
                   std::string("'") + static_cast<char>(character->value) + "'",
                   Literal{*character});
  }
  if (const auto *floating = std::get_if<BinaryFloat>(&value)) {
    if ((type != SemanticType::Float && type != SemanticType::Double) ||
        (floating->format == BinaryFloatFormat::Binary32) !=
            (type == SemanticType::Float)) {
      return nullptr;
    }
    return literal(TokenKind::FLOAT_LITERAL, "0.0", Literal{*floating});
  }
  if (const auto *integer = std::get_if<ConstantInteger>(&value)) {
    const std::optional<Token> target = builtinToken();
    if (!target) {
      return nullptr;
    }
    ExprPtr magnitude =
        literal(TokenKind::INT_LITERAL, std::to_string(integer->magnitude),
                Literal{integer->magnitude});
    if (integer->negative) {
      magnitude = std::make_unique<Unary>(generated(TokenKind::MINUS, "-"),
                                          std::move(magnitude));
    }
    return std::make_unique<Conversion>(TypeRef(*target),
                                        generated(TokenKind::LEFT_PAREN, "("),
                                        std::move(magnitude));
  }
  if (const auto *enumerator = std::get_if<ConstantEnum>(&value)) {
    if (type.kind != SemanticType::Enum || enumerator->enumId == 0 ||
        enumerator->enumId > enums.size() ||
        type.enumId != enumerator->enumId) {
      return nullptr;
    }
    const EnumInfo &info = enums[enumerator->enumId - 1];
    const auto found = std::find_if(
        info.enumerators.begin(), info.enumerators.end(),
        [&](const auto &entry) {
          return entry.second.value.negative == enumerator->value.negative &&
                 entry.second.value.magnitude == enumerator->value.magnitude;
        });
    if (found == info.enumerators.end()) {
      return nullptr;
    }
    std::vector<Token> segments;
    for (const std::string &scope : info.namespaceScope) {
      segments.push_back(generated(TokenKind::IDENTIFIER, scope));
    }
    segments.push_back(generated(TokenKind::IDENTIFIER, info.name.lexeme));
    segments.push_back(generated(TokenKind::IDENTIFIER, found->first));
    return std::make_unique<QualifiedName>(NamePath(std::move(segments)));
  }
  return nullptr;
}

auto SemanticVisitor::Impl::foldAttributeMemberRead(
    const Get &expr, const SemanticType &objectType) -> bool {
  const auto *call = exprAs<Call>(expr.object().get());
  if (call == nullptr || objectType.kind != SemanticType::Class ||
      expr.name().completion) {
    return false;
  }
  const ResolvedCallInfo *resolved = semanticModel.findCall(*call);
  if (resolved == nullptr ||
      (resolved->intrinsic != IntrinsicKind::MetaFieldAttribute &&
       resolved->intrinsic != IntrinsicKind::MetaTypeAttribute)) {
    return false;
  }
  const std::optional<ConstantValue> constant =
      semanticModel.findConstant(*call);
  const auto *aggregate =
      constant ? std::get_if<ConstantAggregateValue>(&*constant) : nullptr;
  if (aggregate == nullptr || aggregate->value == nullptr) {
    return false;
  }
  const MemberInfo *member = findMember(objectType, expr.name());
  if (member == nullptr || member->access != AccessModifier::Public ||
      member->symbol.bindingKind != SemanticBindingKind::Field) {
    return false;
  }
  const SymbolId symbol = toolingSymbolFor(member->symbol);
  const auto field = std::find_if(aggregate->value->fields.begin(),
                                  aggregate->value->fields.end(),
                                  [&](const ConstantAggregateField &candidate) {
                                    return candidate.symbol == symbol;
                                  });
  if (field == aggregate->value->fields.end()) {
    return false;
  }
  ExprPtr spelled =
      constantLiteralExpression(field->value, member->symbol.type, expr.name());
  if (spelled == nullptr) {
    return false;
  }
  std::shared_ptr<const Expr> alias = std::move(spelled);
  synthesizedExpressions.push_back(alias);
  const Expr &target = semanticModel.recordExpressionAlias(expr, alias);
  currentType = analyze(target);
  semanticModel.recordConstant(expr, field->value);
  semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                  .span = tokenSpan(expr.name()),
                                  .kind = SemanticOccurrenceKind::Expression,
                                  .symbol = symbol,
                                  .roles = OccurrenceRole::Reference,
                                  .name = expr.name().lexeme,
                                  .type = member->symbol.type});
  return true;
}

auto SemanticVisitor::Impl::visitConditionalStmt(const ConditionalStmt &stmt)
    -> void {
  if (const StmtList *branch = stmt.activeBranch(target)) {
    analyze(*branch);
  }
}

auto SemanticVisitor::Impl::visitCompileErrorDirective(
    const CompileErrorDirective &stmt) -> void {
  const std::string message = stmt.message().empty()
                                  ? "Compile-time configuration error."
                                  : stmt.message();
  diagnostics.push_back(makeDiagnostic("GTI-S2047", DiagnosticPhase::Semantics,
                                       stmt.directive(), message));
}

auto SemanticVisitor::Impl::visitStaticAssertDecl(const StaticAssertDecl &stmt)
    -> void {
  // The open reanalysis further up the staging chain evaluates it.
  if (requestSession.assertionsOwnedUpChain)
    return;
  // An assertion is compile-time evaluation and accesses no raw storage at
  // run time, so it adds nothing to the raw-result summary being collected
  // for the enclosing body (its calls would otherwise count as accesses).
  struct RawResultSuspension {
    RequestSessionState &session;
    std::shared_ptr<RawResultQuery> query;
    std::size_t observation;
    ~RawResultSuspension() {
      session.collectingRawResult = std::move(query);
      session.rawAccessObservation = observation;
    }
  } rawResultSuspension{
      requestSession,
      std::exchange(requestSession.collectingRawResult, nullptr),
      requestSession.rawAccessObservation};
  const DeclarationOrderScope declarationOrder{*this, stmt};
  const std::size_t diagnosticsBefore = diagnostics.size();
  // An assertion is the author's own statement, so it still reports when an
  // instance's failed assertion silences the rest of its analysis; this
  // records what it reported (see beginAssertionTracking).
  struct AssertionDiagnostics {
    RequestSessionState &session;
    std::size_t start;
    ~AssertionDiagnostics() {
      if (!session.trackAssertionDiagnostics)
        return;
      for (std::size_t index = start; index < session.diagnostics.size();
           ++index) {
        const SemanticDiagnostic &diagnostic = session.diagnostics[index];
        session.trackedAssertionFailed =
            session.trackedAssertionFailed ||
            diagnostic.severity == DiagnosticSeverity::Error;
        session.assertionDiagnostics.push_back(diagnostic);
      }
    }
  } assertionDiagnostics{requestSession, diagnosticsBefore};
  const bool enclosingStaticAssert = analyzingDependentConstantCondition;
  const bool enclosingDependency = constantConditionGenericDependency;
  analyzingDependentConstantCondition = true;
  constantConditionGenericDependency = false;
  const SemanticType conditionType = analyze(stmt.condition());
  const bool genericDependent = constantConditionGenericDependency;
  analyzingDependentConstantCondition = enclosingStaticAssert;
  constantConditionGenericDependency = enclosingDependency;

  if (diagnostics.size() != diagnosticsBefore ||
      conditionType == SemanticType::Unknown) {
    semanticModel.recordStaticAssertResult(stmt, StaticAssertResult::Failed);
    return;
  }
  if (conditionType != SemanticType::Bool) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2080", DiagnosticPhase::Semantics,
        staticAssertConditionSpan(stmt),
        "Static assertion condition must have exact type 'bool', but found "
        "'" +
            typeSpelling(conditionType) + "'.");
    appendStaticAssertSubstitutions(diagnostic);
    diagnostics.emplace_back(std::move(diagnostic));
    semanticModel.recordStaticAssertResult(stmt, StaticAssertResult::Failed);
    return;
  }
  if (genericDependent) {
    semanticModel.recordStaticAssertResult(stmt, StaticAssertResult::Deferred);
    return;
  }

  ConstexprInterpreter context = makeConstexprInterpreter();
  ConstexprEvaluation evaluated =
      evaluateConstexprExpression(stmt.condition(), context);
  const bool *value =
      evaluated ? std::get_if<bool>(&*evaluated.value) : nullptr;
  if (value == nullptr) {
    if (evaluated) {
      evaluated.failure = ConstantEvaluationFailure::InvalidOperands;
      evaluated.value.reset();
    }
    reporter.reportStaticAssertEvaluationFailure(
        stmt, evaluated.failure, evaluated.detail, evaluated.location);
    if (!evaluated.limitHint.empty())
      diagnostics.back().hints.push_back(evaluated.limitHint);
    evaluated.trace.appendTo(diagnostics.back());
    appendStaticAssertSubstitutions(diagnostics.back());
    semanticModel.recordStaticAssertResult(stmt, StaticAssertResult::Failed);
    return;
  }
  if (!*value) {
    std::string message = "Static assertion failed.";
    if (!stmt.message().empty()) {
      message += " " + stmt.message();
    }
    Diagnostic diagnostic =
        makeDiagnostic("GTI-S2079", DiagnosticPhase::Semantics,
                       staticAssertConditionSpan(stmt), std::move(message));
    appendStaticAssertSubstitutions(diagnostic);
    diagnostics.emplace_back(std::move(diagnostic));
    semanticModel.recordStaticAssertResult(stmt, StaticAssertResult::Failed);
    return;
  }
  semanticModel.recordStaticAssertResult(stmt, StaticAssertResult::Passed);
}

auto SemanticVisitor::Impl::visitConstructorDecl(const ConstructorDecl &stmt)
    -> void {
  const bool defaultsOnly = std::exchange(defaultArgumentsOnly, false);
  const DeclarationOrderScope declarationOrder{*this, stmt};
  validateCodegenAttributes(stmt.functionAttributes(), stmt.body() != nullptr,
                            true);
  SyntaxTypeScope syntaxScope{allowProceduralSyntaxType,
                              allowProceduralSyntaxType};
  allowProceduralSyntaxType = stmt.isConstexpr();
  const std::size_t constructorDiagnosticStart = diagnostics.size();
  if (!currentClass) {
    report(stmt.name(),
           "Constructors can only be declared in a class or struct.");
    return;
  }

  const ClassInfo &owner = classInfo(*currentClass);
  const bool checked = declarationChecked(stmt.name());
  if (owner.declaration != nullptr && !instanceAnalysisActive && !checked)
    validateConstructorFieldRegions(stmt, *owner.declaration);
  const ConstructorInfo *constructorInfo = semanticModel.findConstructor(stmt);
  const bool directOwningPayloadTransport =
      stmt.body() != nullptr && constructorInfo != nullptr &&
      constructorInfo->kind == ConstructorKind::Ordinary && !owner.polymorphic;
  bool requirementsValid = true;
  if (constructorInfo != nullptr) {
    beginTypeParameterScope(constructorInfo->genericParameters);
    requirementsValid = beginRequirementScope(constructorInfo);
  }
  if (stmt.requiresClause())
    recordConstraintPredicateUses(stmt.requiresClause()->requirements());
  const SemanticType ownerType = SemanticType::classType(owner.id);
  const SymbolId symbol = recordToolingSymbol(
      stmt.name(), SymbolKind::Constructor,
      qualifiedName(owner.namespaceScope,
                    owner.name.lexeme + "::" + stmt.name().lexeme),
      ownerType, false, true, constructorAccess(owner, &stmt));
  attachDeclarationDocumentation(symbol, stmt);
  if (!stmt.name().generated) {
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(stmt.name()),
         .kind = SemanticOccurrenceKind::Constructor,
         .symbol = symbol,
         .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
         .name = stmt.name().lexeme,
         .type = ownerType,
         .constructor = &stmt});
  }
  for (const Parameter &parameter : stmt.parameters()) {
    const bool previousAllowPack = allowPackTypeReference;
    allowPackTypeReference = true;
    if (!checked) {
      const std::size_t before = diagnostics.size();
      validateType(parameter.type);
      const auto index =
          static_cast<std::size_t>(&parameter - stmt.parameters().data());
      if (constructorInfo && diagnostics.size() == before &&
          index < constructorInfo->parameterTypes.size())
        validateSignatureConstants(parameter.type, typeOf(parameter),
                                   constructorInfo->parameterTypes[index]);
    }
    allowPackTypeReference = previousAllowPack;
    const SemanticType declaredType = parameterBindingType(parameter);
    const SemanticType parameterType =
        parameter.pack && declaredType.kind == SemanticType::TypeParameter
            ? SemanticType::typePack(declaredType.genericParameterId)
            : declaredType;
    if (!checked) {
      validateOwningPayloadEnumByValueBoundary(
          parameterType, parameter.type.name.last(), "constructor parameter",
          directOwningPayloadTransport);
      validateReferencePlacement(parameter.type, true, "constructor parameter",
                                 constructorInfo != nullptr &&
                                     constructorInfo->kind ==
                                         ConstructorKind::Move,
                                 false);
    }
    const bool trustedGuardSpecialMember =
        isDefaultLibraryMutexGuardCarrier(owner) &&
        constructorInfo != nullptr &&
        (constructorInfo->kind == ConstructorKind::Copy ||
         constructorInfo->kind == ConstructorKind::Move);
    if (!checked && nestsBorrowedState(parameterType) &&
        !trustedGuardSpecialMember &&
        !isBorrowedCarrierReference(parameterType)) {
      report(parameter.sourceAnchor(),
             "Constructor parameters cannot nest borrowed state in the "
             "current lifetime model.",
             "GTI-S2045");
    }
    const SymbolId parameterSymbol =
        recordParameterBinding(parameter, parameterType);
    BindingInfo parameterInfo =
        bindingInfo(parameterType, parameter.mutability == Mutability::Mutable
                                       ? AccessMode::Mutable
                                       : AccessMode::ReadOnly);
    if (parameterType.kind == SemanticType::StringView ||
        parameterType.kind == SemanticType::CString) {
      parameterInfo.traits = ownerDependentTextInfo(parameterType).traits;
    }
    parameterInfo.symbol = parameterSymbol;
    semanticModel.record(parameter, std::move(parameterInfo));
    if (parameterType == SemanticType::Void) {
      report(parameter.type.name.last(),
             "Constructor parameters cannot have type void.");
    }
  }

  std::vector<SemanticType> parameterTypes;
  parameterTypes.reserve(stmt.parameters().size());
  for (const Parameter &parameter : stmt.parameters()) {
    parameterTypes.push_back(typeOf(parameter));
  }
  const bool ordinary = constructorInfo != nullptr &&
                        constructorInfo->kind == ConstructorKind::Ordinary;
  const bool hasPack = std::any_of(
      stmt.parameters().begin(), stmt.parameters().end(),
      [](const Parameter &parameter) { return parameter.pack.has_value(); });
  analyzeParameterDefaults(
      stmt.parameters(), parameterTypes,
      constructorInfo == nullptr
          ? std::span<const std::size_t>{}
          : std::span<const std::size_t>(
                constructorInfo->defaultArgumentEffectOwners),
      DefaultArgumentOwnerKind::Constructor, ordinary,
      ordinary ? "this constructor declaration"
               : "copy or move constructor policies",
      hasPack, !instanceClassContextActive);
  const bool constexprDeclarationValid = validateConstexprConstructor(
      stmt, constructorInfo, openClassType(owner.id));

  if (constructorInfo == nullptr ||
      constructorInfo->kind != ConstructorKind::Ordinary || !stmt.body() ||
      !requirementsValid || defaultsOnly ||
      (!concreteReanalysis() && leavesLifecycleBody(stmt))) {
    // One that was checked before has no errors, so it can run at compile time.
    // Its verified code comes from a concrete analysis.
    if (stmt.isConstexpr() && constexprDeclarationValid &&
        constructorInfo != nullptr && stmt.body() && requirementsValid &&
        !defaultsOnly && !concreteReanalysis() && leavesLifecycleBody(stmt))
      constexprConstructorsAnalyzed.insert(&stmt);
    if (constructorInfo != nullptr && stmt.body() && !concreteReanalysis() &&
        recordedAsks(stmt.name()))
      replayBody(stmt.name(), nullptr);
    if (constructorInfo != nullptr) {
      endRequirementScope();
      endTypeParameterScope();
    }
    return;
  }

  const AskerScope asking{requestSession, stmt.name()};
  if (!instanceAnalysisActive)
    requestSession.asks[&stmt.name()];
  const SemanticType enclosingReturnType = currentReturnType;
  const ReceiverMutability enclosingReceiverMutability =
      currentReceiverMutability;
  const ProgramEffectOwner enclosingEffectOwner = currentProgramEffectOwner;
  LoanFlowState enclosingLoanFlow = std::move(loanFlow);
  BodyFlowState enclosingBodyFlow = std::move(bodyFlow);
  std::vector<ValueControlFlowContext> enclosingValueControlFlow =
      std::move(valueControlFlow);
  auto enclosingRawPointerLoops = std::move(valueFlow.rawPointerLoops);
  currentReturnType = SemanticType::Void;
  currentReceiverMutability = ReceiverMutability::Mutable;
  loanFlow = {};
  bodyFlow = {};
  valueControlFlow.clear();
  ++functionDepth;
  ++constructorDepth;
  const ConstructorDecl *enclosingConstructor = currentConstructorDeclaration;
  currentConstructorDeclaration = &stmt;
  currentProgramEffectOwner = {.kind = ProgramEffectOwnerKind::Constructor,
                               .id = constructorInfo->id};
  beginScope();
  beginSourceDebugBody(SourceDebugBodyKind::Constructor, &stmt,
                       stmt.extent().value_or(tokenSpan(stmt.name())),
                       stmt.parameters(), nullptr, stmt.name().expansion);
  const bool collectingRawFields =
      requestSession.collectingRawResult &&
      requestSession.collectingRawResult->constructor == constructorInfo->id;
  auto enclosingRawProgramStorage = saveRawProgramStorage();
  if (collectingRawFields)
    declareReceiverState();

  for (const Parameter &parameter : stmt.parameters()) {
    if (!parameter.name.lexeme.empty()) {
      const SemanticType declaredType = parameterBindingType(parameter);
      const SemanticType parameterType =
          parameter.pack && declaredType.kind == SemanticType::TypeParameter
              ? SemanticType::typePack(declaredType.genericParameterId)
              : declaredType;
      recordProgramCleanupEffects(parameterType, tokenSpan(parameter.name));
      declare(parameter.name, parameterType,
              parameter.mutability == Mutability::Mutable,
              SemanticBindingKind::Parameter, nullptr, &parameter);
      recordParameterEntryDependency(parameter);
    }
  }

  if (collectingRawFields) {
    for (const auto &field : owner.fields) {
      const auto &declaration = *field.declaration;
      if (!declaration.initializer() ||
          std::any_of(stmt.initializers().begin(), stmt.initializers().end(),
                      [&](const auto &initializer) {
                        return initializer.target.name.last().lexeme ==
                               declaration.name().lexeme;
                      }))
        continue;
      const auto member = owner.members.find(declaration.name().lexeme);
      if (member == owner.members.end())
        continue;
      const auto fieldType =
          substituteSymbol(member->second.symbol, openClassType(owner.id)).type;
      analyzeInitializer(declaration.initializer(), fieldType, false, true);
      const SemanticPlace fieldPlace{
          .root = receiverStateSymbol(),
          .projections = {{.kind = PlaceProjectionKind::Field,
                           .field = toolingSymbolFor(member->second.symbol)}},
          .receiver = true};
      if (recordsDeclarationConversion(*declaration.initializer()))
        applyRawPointerFields(fieldPlace,
                              contextualConstructionRawFields(
                                  *declaration.initializer(), fieldType),
                              true);
      else
        assignRawPointerFields(fieldPlace, declaration.initializer().get());
    }
  }

  std::unordered_set<std::string> initializedFields;
  std::optional<std::size_t> previousFieldIndex;
  const ClassBaseTypeInfo *base = concreteBase(owner);
  const SemanticType baseType =
      base == nullptr
          ? SemanticType::Unknown
          : substituteType(base->type,
                           classSubstitution(openClassType(owner.id)));
  bool initializedBase = false;
  bool sawFieldInitializer = false;
  const auto ownerlessInputs = ownerlessTextConstructorInputs(
      openClassType(owner.id), &stmt, parameterTypes);
  for (const ConstructorInitializer &initializer : stmt.initializers()) {
    semanticModel.recordFullExpression(initializer);
    struct FullExpressionCleanupScope {
      Impl &analyzer;
      std::size_t frame;
      ~FullExpressionCleanupScope() {
        analyzer.finishProgramFullExpression(frame);
      }
    } fullExpression{*this, beginProgramFullExpression(initializer)};
    const Token &target = initializer.target.name.last();
    std::optional<std::size_t> fieldIndex;
    const VariableDecl *field = nullptr;
    if (initializer.target.name.segments.size() == 1 &&
        initializer.target.arguments.empty()) {
      for (std::size_t index = 0; index < owner.fields.size(); ++index) {
        if (owner.fields[index].declaration->name().lexeme == target.lexeme) {
          fieldIndex = index;
          field = owner.fields[index].declaration;
          break;
        }
      }
    }

    if (field == nullptr && base != nullptr &&
        typeOf(initializer.target, owner.namespaceScope) == baseType) {
      validateType(initializer.target);
      if (initializedBase) {
        report(target,
               "Base '" + typeSpelling(base->type) +
                   "' is initialized more than once.",
               "GTI-S2040");
      }
      if (sawFieldInitializer) {
        report(target,
               "The state-bearing base initializer must precede field "
               "initializers.",
               "GTI-S2040");
      }
      initializedBase = true;
      analyzeBaseConstructorInitializer(initializer, baseType);
      continue;
    }

    sawFieldInitializer = true;
    const auto inserted = initializedFields.insert(target.lexeme);
    if (!inserted.second) {
      report(target, "Constructor field '" + target.lexeme +
                         "' is initialized more than once.");
    }
    SymbolId fieldSymbol = 0;
    if (field != nullptr) {
      const auto member = owner.members.find(target.lexeme);
      if (member != owner.members.end()) {
        fieldSymbol = toolingSymbolFor(member->second.symbol);
        semanticModel.recordOccurrence(
            {.sourceUnit = currentSourceUnit,
             .span = tokenSpan(target),
             .kind = SemanticOccurrenceKind::Symbol,
             .symbol = fieldSymbol,
             .roles = OccurrenceRole::Reference | OccurrenceRole::Write,
             .name = target.lexeme,
             .type = member->second.symbol.type,
             .traits = typeTraits(member->second.symbol.type),
             .access = member->second.symbol.assignable ? AccessMode::Mutable
                                                        : AccessMode::ReadOnly,
             .mutableBinding = member->second.symbol.assignable,
             .bindingKind = SemanticBindingKind::Field});
        semanticModel.record(
            initializer,
            ResolvedConstructorInitializerInfo{
                .kind = ConstructorInitializerTargetKind::Field,
                .targetType = member->second.symbol.type,
                .field = fieldSymbol,
                .storesReference =
                    member->second.symbol.type.kind == SemanticType::Reference,
                .borrowAccess =
                    isDefaultLibraryMutexGuardCarrier(owner)
                        ? AccessMode::Mutable
                        : member->second.symbol.type.referenceAccess});
      }
    }
    if (field == nullptr) {
      report(target,
             "Unknown constructor initializer target '" +
                 typeRefSpelling(initializer.target) +
                 "'; expected an immediate field" +
                 (base == nullptr ? std::string(".")
                                  : " or the direct base '" +
                                        typeSpelling(base->type) + "'."));
    } else {
      if (previousFieldIndex && *fieldIndex < *previousFieldIndex) {
        report(target, "Constructor initializers must follow field declaration "
                       "order.");
      }
      previousFieldIndex = fieldIndex;
    }

    const bool enclosingConstructorInitializer =
        analyzingConstructorInitializer;
    analyzingConstructorInitializer = true;
    auto enclosingPayloadInputs =
        std::move(requestSession.constructorTextPayloadArguments);
    requestSession.constructorTextPayloadArguments.clear();
    for (const auto &input : ownerlessInputs)
      if (input.initializer == &initializer && input.payloadArgument != nullptr)
        requestSession.constructorTextPayloadArguments.push_back(
            input.payloadArgument);
    const SemanticType fieldType =
        field == nullptr ? SemanticType::Unknown
                         : typeOf(field->type(),
                                  field->isMutable() ? Mutability::Mutable
                                                     : Mutability::Immutable,
                                  owner.namespaceScope);
    SemanticType valueType = SemanticType::Unknown;
    if (initializer.arguments.size() != 1) {
      report(target,
             "A field constructor initializer requires exactly one "
             "argument.",
             "GTI-S2012");
      for (const ExprPtr &argument : initializer.arguments) {
        valueType = analyze(argument);
      }
    } else {
      const SemanticType initializerTarget =
          fieldType.kind == SemanticType::Reference &&
                  fieldType.arguments.size() == 1
              ? fieldType.arguments.front()
              : fieldType;
      valueType = field == nullptr
                      ? analyze(initializer.arguments.front())
                      : analyzeInitializer(
                            initializer.arguments.front(), initializerTarget,
                            true, fieldType.kind != SemanticType::Reference);
    }
    analyzingConstructorInitializer = enclosingConstructorInitializer;
    requestSession.constructorTextPayloadArguments =
        std::move(enclosingPayloadInputs);
    // A field initializer stores its value in the object under construction:
    // a carrier must outlive the regions the field's written type gives it,
    // and a reference in a class region must outlive that region, as a
    // method's store into `this` must. validateConstructorFieldRegions
    // checks a parameter named directly.
    if (field != nullptr && initializer.arguments.size() == 1 &&
        lambdaDepth == 0 && !unboundBorrowConstructors.contains(&stmt)) {
      const ExprPtr &argument = initializer.arguments.front();
      const TypeRef &written = field->type();
      if (written.reference && written.referenceLifetime &&
          written.referenceLifetime->name.kind == TokenKind::IDENTIFIER &&
          exprAs<Variable>(argument.get()) == nullptr) {
        bool classRegion = false;
        if (const ClassDecl *declaration = owner.declaration)
          for (const auto &binder : declaration->lifetimeParameters())
            classRegion |=
                binder.name.lexeme == written.referenceLifetime->name.lexeme;
        const RegionDemand demand{written.referenceLifetime->name.lexeme, true};
        if (classRegion)
          (void)validateReturnedCallRegion(stmt, argument, {}, &demand);
      } else if (!written.reference && containsBorrowedState(fieldType)) {
        validateConstructedRegions(stmt, argument, written, true);
      }
    }
    if (field != nullptr && initializer.arguments.size() == 1 &&
        (fieldType.kind == SemanticType::StringView ||
         fieldType.kind == SemanticType::CString))
      noteLocalTextEscape(initializer.arguments.front(),
                          LocalTextEscapeKind::Storage,
                          "stored in a constructor field");
    if (field != nullptr && initializer.arguments.size() == 1 &&
        fieldType.kind == SemanticType::Reference) {
      forceProgramStorageBoundaryAccess(initializer.arguments.front());
      validateReferenceBinding(fieldType, valueType,
                               initializer.arguments.front());
    } else if (field != nullptr && initializer.arguments.size() == 1 &&
               !recursiveLayoutFields.contains(field) &&
               !recordsDeclarationConversion(*initializer.arguments.front()) &&
               !isOwnershipAssignable(fieldType, valueType,
                                      initializer.arguments.front())) {
      if (fieldType == valueType && isMoveOnlyOwnerType(fieldType)) {
        const auto *source =
            exprAs<Variable>(initializer.arguments.front().get());
        const std::string sourceName =
            source == nullptr ? "value" : source->name().lexeme;
        Diagnostic diagnostic =
            makeDiagnostic("GTI-S2003", DiagnosticPhase::Semantics,
                           expressionToken(initializer.arguments.front()),
                           "Cannot initialize field '" + target.lexeme +
                               "' by copying move-only type '" +
                               typeSpelling(fieldType) + "'.");
        diagnostic.hints.emplace_back(
            "Transfer ownership explicitly with std::move(" + sourceName +
            "), or initialize the field from a fresh value.");
        diagnostics.emplace_back(std::move(diagnostic));
      } else {
        report(expressionToken(initializer.arguments.front()),
               "Cannot initialize field '" + target.lexeme + "' of type '" +
                   typeSpelling(fieldType) + "' with a value of type '" +
                   typeSpelling(valueType) + "'.",
               "GTI-S2003");
        if (!conversionOperatorCandidates(valueType, fieldType, false)
                 .empty() ||
            declarationConstructionApplies(initializer.arguments.front(),
                                           fieldType, valueType)) {
          diagnostics.back().hints.emplace_back(implicitConstructionHint(
              target.lexeme + "(" + typeSpelling(fieldType) + "(...))"));
        }
      }
    } else if (field != nullptr && initializer.arguments.size() == 1 &&
               fieldType != valueType && isInteger(fieldType) &&
               isInteger(valueType)) {
      // The accepted constant widening re-types the literal itself: the
      // constructor-stage lowering demands the field type on its staged
      // operand, and a range-checked constant needs no conversion
      // machinery. Only the direct (possibly grouped) literal re-types;
      // isAssignable already proved the value fits the field.
      const Expr *argument = initializer.arguments.front().get();
      std::vector<const Expr *> chain;
      while (const auto *grouping = exprAs<Grouping>(argument)) {
        chain.push_back(argument);
        argument = grouping->expression().get();
      }
      if (exprAs<LiteralExpr>(argument) != nullptr) {
        chain.push_back(argument);
        for (const Expr *node : chain) {
          if (const ExpressionInfo *info =
                  semanticModel.findExpression(*node)) {
            ExpressionInfo widened = *info;
            widened.type = fieldType;
            semanticModel.record(*node, widened);
          }
        }
      }
    }
    if (field != nullptr && fieldSymbol != 0 &&
        initializer.arguments.size() == 1) {
      if (collectingRawFields) {
        const SemanticPlace fieldPlace{
            .root = receiverStateSymbol(),
            .projections = {{.kind = PlaceProjectionKind::Field,
                             .field = fieldSymbol}},
            .receiver = true};
        if (recordsDeclarationConversion(*initializer.arguments.front()))
          applyRawPointerFields(fieldPlace,
                                contextualConstructionRawFields(
                                    *initializer.arguments.front(), fieldType),
                                true);
        else
          assignRawPointerFields(fieldPlace,
                                 initializer.arguments.front().get());
      }
      std::optional<std::size_t> ownedParameter;
      if (const ExprPtr *moved =
              explicitMoveSource(initializer.arguments.front())) {
        const auto *variable = exprAs<Variable>(moved->get());
        const Symbol *source =
            variable == nullptr ? nullptr : resolve(variable->name());
        if (source != nullptr && source->parameterDeclaration != nullptr &&
            source->type == fieldType) {
          const auto parameter =
              std::find_if(stmt.parameters().begin(), stmt.parameters().end(),
                           [&](const Parameter &candidate) {
                             return &candidate == source->parameterDeclaration;
                           });
          if (parameter != stmt.parameters().end() &&
              !parameter->type.reference && !parameter->pack) {
            ownedParameter = static_cast<std::size_t>(
                std::distance(stmt.parameters().begin(), parameter));
          }
        }
      }
      semanticModel.record(
          initializer,
          ResolvedConstructorInitializerInfo{
              .kind = ConstructorInitializerTargetKind::Field,
              .targetType = fieldType,
              .field = fieldSymbol,
              .storesReference = fieldType.kind == SemanticType::Reference,
              .borrowAccess = isDefaultLibraryMutexGuardCarrier(owner)
                                  ? AccessMode::Mutable
                                  : borrowAccess(fieldType),
              .ownedParameter = ownedParameter});
    }
  }

  if (base != nullptr && !initializedBase) {
    const ClassInfo *baseOwner = classInfo(base->type);
    if (baseOwner != nullptr &&
        defaultConstructorCandidateCount(*baseOwner) > 1) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2013", DiagnosticPhase::Semantics, stmt.name(),
          "Implicit construction of base '" + typeSpelling(base->type) +
              "' is ambiguous; multiple constructors accept zero explicit "
              "arguments.");
      for (const ConstructorInfo &candidate : baseOwner->constructors) {
        if (candidate.requiredParameterCount == 0 &&
            candidate.declaration != nullptr) {
          diagnostic.related.push_back(
              {tokenSpan(candidate.declaration->name()),
               "Candidate: " + constructorSignatureSpelling(candidate)});
        }
      }
      diagnostic.hints.emplace_back(
          "Write an explicit base initializer with arguments that select "
          "one constructor.");
      diagnostics.emplace_back(std::move(diagnostic));
    } else if (!baseHasAccessibleDefaultConstructor(*base, owner.id)) {
      report(stmt.name(),
             "Constructor must explicitly initialize base '" +
                 typeSpelling(base->type) +
                 "' because it has no accessible default constructor.",
             "GTI-S2040");
    } else {
      recordProgramDefaultConstructionEffects(base->type,
                                              tokenSpan(stmt.name()));
    }
  }

  for (const FieldInfo &field : owner.fields) {
    const SemanticType fieldType = typeOf(field.declaration->type());
    const bool nominalDefault =
        semanticModel.implicitFieldInitializer(*field.declaration) &&
        fieldType.kind == SemanticType::Class &&
        isDefaultInitializable(fieldType, true);
    if (!field.declaration->initializer() && !nominalDefault &&
        !initializedFields.contains(field.declaration->name().lexeme)) {
      report(field.declaration->name(),
             "Field must be initialized by this constructor.");
    }
  }

  analyze(stmt.body()->statements());
  if (collectingRawFields)
    recordRawConstructorResult(stmt);
  if (!hasErrorDiagnostics(
          std::span(diagnostics).subspan(constructorDiagnosticStart))) {
    recordCompleteConstructorBorrow(stmt);
    if (const auto *checked = semanticModel.findConstructor(stmt);
        !concreteReanalysis() && !collectingRawFields && checked &&
        !checked->completeBorrow)
      semanticModel.recordCheckedLifecycle(stmt.name());
  }
  (void)finalizeCapturedText();
  finalizeLoanFlow();
  endScope();
  restoreRawProgramStorage(std::move(enclosingRawProgramStorage));
  if (stmt.isConstexpr() && constexprDeclarationValid &&
      !hasErrorDiagnostics(
          std::span(diagnostics).subspan(constructorDiagnosticStart))) {
    constexprConstructorsAnalyzed.insert(&stmt);
  }
  --constructorDepth;
  --functionDepth;
  currentReceiverMutability = enclosingReceiverMutability;
  loanFlow = std::move(enclosingLoanFlow);
  bodyFlow = std::move(enclosingBodyFlow);
  valueControlFlow = std::move(enclosingValueControlFlow);
  valueFlow.rawPointerLoops = std::move(enclosingRawPointerLoops);
  currentReturnType = enclosingReturnType;
  currentConstructorDeclaration = enclosingConstructor;
  currentProgramEffectOwner = enclosingEffectOwner;
  endRequirementScope();
  endTypeParameterScope();
}

auto SemanticVisitor::Impl::visitDestructorDecl(const DestructorDecl &stmt)
    -> void {
  const DeclarationOrderScope declarationOrder{*this, stmt};
  validateCodegenAttributes(stmt.functionAttributes(), stmt.body() != nullptr,
                            true);
  if (!currentClass) {
    report(stmt.tilde(),
           "Destructors can only be declared in a class or struct.",
           "GTI-S2021");
    return;
  }

  const ClassInfo &owner = classInfo(*currentClass);
  const SymbolId symbol = recordToolingSymbol(
      stmt.name(), SymbolKind::Destructor,
      qualifiedName(owner.namespaceScope,
                    owner.name.lexeme + "::~" + stmt.name().lexeme),
      SemanticType::classType(*currentClass), false, true,
      AccessModifier::Public);
  attachDeclarationDocumentation(symbol, stmt);
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(stmt.name()),
       .kind = SemanticOccurrenceKind::Destructor,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = stmt.name().lexeme,
       .type = SemanticType::classType(*currentClass),
       .destructor = &stmt});

  // A defaulted destructor selects the compiler-generated structural
  // operation. It has no source body, cleanup effect owner, or active-drop
  // state of its own.
  if (stmt.specifier() || !stmt.body()) {
    return;
  }
  if (!concreteReanalysis() && leavesLifecycleBody(stmt)) {
    semanticModel.recordOmittedDestructorBody(stmt);
    if (recordedAsks(stmt.name()))
      replayBody(stmt.name(), nullptr);
    return;
  }

  const AskerScope asking{requestSession, stmt.name()};
  if (!concreteReanalysis())
    requestSession.asks[&stmt.name()];
  const SemanticType enclosingReturnType = currentReturnType;
  const ReceiverMutability enclosingReceiverMutability =
      currentReceiverMutability;
  const ProgramEffectOwner enclosingEffectOwner = currentProgramEffectOwner;
  LoanFlowState enclosingLoanFlow = std::move(loanFlow);
  BodyFlowState enclosingBodyFlow = std::move(bodyFlow);
  std::vector<ValueControlFlowContext> enclosingValueControlFlow =
      std::move(valueControlFlow);
  currentReturnType = SemanticType::Void;
  auto enclosingRawPointerLoops = std::move(valueFlow.rawPointerLoops);
  currentReceiverMutability = ReceiverMutability::Mutable;
  loanFlow = {};
  bodyFlow = {};
  valueControlFlow.clear();
  ++functionDepth;
  ++destructorDepth;
  currentProgramEffectOwner = {.kind = ProgramEffectOwnerKind::Destructor,
                               .id = owner.id};
  auto enclosingRawProgramStorage = saveRawProgramStorage();
  beginScope();
  beginSourceDebugBody(SourceDebugBodyKind::Destructor, &stmt,
                       stmt.extent().value_or(tokenSpan(stmt.tilde())), {},
                       nullptr, stmt.tilde().expansion);
  declareReceiverState();
  if (Symbol *receiver = receiverStateSymbol();
      receiver != nullptr && isDirectStoredReferenceType(receiver->type))
    recordStoredEntryDependency(*receiver, 0, receiver->type, true, &stmt);

  analyze(stmt.body()->statements());
  (void)finalizeCapturedText();
  finalizeLoanFlow();
  recordProgramExecutedCleanupEffects(SemanticType::classType(owner.id),
                                      tokenSpan(stmt.tilde()), false);
  if (!concreteReanalysis())
    semanticModel.recordCheckedLifecycle(stmt.name());

  endScope();
  --destructorDepth;
  --functionDepth;
  restoreRawProgramStorage(std::move(enclosingRawProgramStorage));
  currentReceiverMutability = enclosingReceiverMutability;
  loanFlow = std::move(enclosingLoanFlow);
  bodyFlow = std::move(enclosingBodyFlow);
  valueControlFlow = std::move(enclosingValueControlFlow);
  valueFlow.rawPointerLoops = std::move(enclosingRawPointerLoops);
  currentReturnType = enclosingReturnType;
  currentProgramEffectOwner = enclosingEffectOwner;
}

auto SemanticVisitor::Impl::visitDoWhileStmt(const DoWhileStmt &stmt) -> void {
  beginLoanFlowLoop(stmt);
  beginRawPointerLoop();
  const ScopeStack beforeLoop = scopes;
  ++loopDepth;
  beginValueControlFlow(ValueControlFlowKind::Loop, stmt);
  analyzeLoopBody(stmt.body());
  const ScopeStack bodyScopes = scopes;
  ValueControlFlowContext valueFlow = endValueControlFlow();
  const FlowSummary bodyFlow = summarizeFlow(stmt.body().get());
  std::vector<ScopeStack> conditionInputs;
  if (bodyFlow.canFallThrough) {
    conditionInputs.push_back(bodyScopes);
  }
  for (ScopeStack &continueState : valueFlow.continueStates) {
    conditionInputs.push_back(std::move(continueState));
  }

  semanticModel.recordFullExpression(stmt, stmt.condition());
  SemanticType conditionType = SemanticType::Unknown;
  ScopeStack afterCondition = beforeLoop;
  if (!conditionInputs.empty()) {
    scopes = mergedValueStates(beforeLoop, conditionInputs);
    conditionType =
        analyzeExpectedCallableResult(stmt.condition(), SemanticType::Bool);
    afterCondition = scopes;
  } else {
    scopes = beforeLoop;
    conditionType = analyzeExpectedCallableResultMoveUnreachable(
        stmt.condition(), SemanticType::Bool);
  }
  requireBool(stmt.condition(), conditionType,
              expressionToken(stmt.condition()),
              "Do-while condition must be bool.");

  const std::optional<bool> condition = constantBoolean(stmt.condition());
  if (!conditionInputs.empty() && condition != false) {
    validateLoopBackedge(beforeLoop, afterCondition,
                         expressionToken(stmt.condition()));
  }

  const ScopeStack loanScopes =
      conditionInputs.empty() ? bodyScopes : afterCondition;
  std::vector<ScopeStack> exitStates;
  if (!conditionInputs.empty() && condition != true) {
    exitStates.push_back(afterCondition);
  }
  for (ScopeStack &breakState : valueFlow.breakStates) {
    exitStates.push_back(std::move(breakState));
  }
  const ScopeStack moveScopes = exitStates.empty()
                                    ? beforeLoop
                                    : mergedValueStates(beforeLoop, exitStates);
  scopes = loanScopes;
  applyMoveStates(moveScopes);
  --loopDepth;
  endRawPointerLoop(afterCondition,
                    !conditionInputs.empty() && condition != false);
  endLoanFlowLoop();
}

auto SemanticVisitor::Impl::visitEmptyStmt(const EmptyStmt &) -> void {}

auto SemanticVisitor::Impl::visitExternCDecl(const ExternCDecl &stmt) -> void {
  analyze(stmt.declarations());
}

auto SemanticVisitor::Impl::visitExpressionStmt(const ExpressionStmt &stmt)
    -> void {
  struct RestoreMacroStatement {
    const Call *&slot;
    const Call *previous;
    const ExpressionStmt *&context;
    const ExpressionStmt *previousContext;
    ~RestoreMacroStatement() {
      slot = previous;
      context = previousContext;
    }
  } restoreMacroStatement{macroStatementCall, macroStatementCall,
                          macroStatementContext, macroStatementContext};
  macroStatementCall = directCall(stmt.expression());
  macroStatementContext = &stmt;
  semanticModel.recordFullExpression(stmt, stmt.expression());
  discardResult(stmt.expression());
  const SemanticType resultType = analyze(stmt.expression());
  consumeTextDependentValue(stmt.expression());
  const Call *call = directCall(stmt.expression());

  // Draft RFC 0015: a task must be awaited, so dropping one unobserved is an
  // error even under [[discard]]. So is dropping a task group (slice 3).
  if (isMustFinishType(resultType)) {
    const ExpressionInfo *info =
        semanticModel.findExpression(*stmt.expression());
    if (info != nullptr && info->category == ValueCategory::Value) {
      diagnostics.push_back(makeDiagnostic(
          DiagnosticId::DiscardedTask,
          call != nullptr ? call->paren() : stmt.expressionStart()));
      return;
    }
  }
  // Draft RFC 0015: an `await` statement follows the call rule. Its value is
  // the result of the awaitable's selected `await_resume` operation, and of
  // the declaration of an awaited async function call.
  const Unary *await = nullptr;
  {
    const Expr *candidate = stmt.expression().get();
    while (candidate != nullptr && candidate->exprKind() == ExprKind::Grouping)
      candidate = static_cast<const Grouping *>(candidate)->expression().get();
    const auto *unary = exprAs<Unary>(candidate);
    if (unary != nullptr && unary->oper().kind == TokenKind::AWAIT)
      await = unary;
  }
  if (stmt.discardAttribute()) {
    if (call == nullptr && await == nullptr) {
      report(*stmt.discardAttribute(), "'[[discard]]' can only be applied to "
                                       "a function call or an 'await'.");
    } else if (resultType == SemanticType::Void) {
      report(*stmt.discardAttribute(),
             call != nullptr
                 ? "'[[discard]]' cannot be applied to a void function call."
                 : "'[[discard]]' cannot be applied to a void 'await'.");
    }
    return;
  }

  const auto selectedFunction = [&](const Call *candidate) -> const auto * {
    const auto *selected =
        candidate == nullptr ? nullptr : semanticModel.findCall(*candidate);
    const auto *callOperator =
        candidate == nullptr ? nullptr : semanticModel.findOperator(*candidate);
    const auto *target =
        semanticModel.findFunction(selected       ? selected->function
                                   : callOperator ? callOperator->function
                                                  : 0);
    if (!target && candidate)
      if (const auto *macro = semanticModel.findMacroDeclaration(*candidate))
        target = semanticModel.findFunction(*macro);
    return target;
  };
  bool discardable = false;
  if (call != nullptr) {
    const auto *target = selectedFunction(call);
    discardable = target && target->discardableResult;
  } else if (await != nullptr) {
    const ResolvedAwaitInfo *awaited = semanticModel.findAwait(*await);
    const auto *resume =
        awaited ? semanticModel.findFunction(awaited->resume.function)
                : nullptr;
    const auto *started = selectedFunction(directCall(await->right()));
    discardable = (resume && resume->discardableResult) ||
                  (started && started->isAsync && started->discardableResult);
  }
  if ((call != nullptr || await != nullptr) && !discardable &&
      resultType != SemanticType::Void && resultType != SemanticType::Unknown &&
      !expressionNeverReturns(stmt.expression().get())) {
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::IgnoredReturnValue,
        call != nullptr ? call->paren() : await->oper(),
        {call != nullptr ? "Function return value" : "The result of 'await'"});
    SourceSpan insertion = tokenSpan(stmt.expressionStart());
    insertion.end = insertion.start;
    diagnostic.fixes.push_back(
        {.span = std::move(insertion),
         .replacement = "[[discard]] ",
         .message = "Explicitly discard the return value",
         .preferred = false});
    diagnostics.emplace_back(std::move(diagnostic));
  }
}

auto SemanticVisitor::Impl::visitForStmt(const ForStmt &stmt) -> void {
  beginLoanFlowLoop(stmt);
  beginScope();
  analyze(stmt.initializer());
  beginRawPointerLoop();
  const ScopeStack beforeCondition = scopes;
  if (stmt.condition()) {
    semanticModel.recordFullExpression(stmt, stmt.condition());
    const SemanticType conditionType =
        analyzeExpectedCallableResult(stmt.condition(), SemanticType::Bool);
    requireBool(stmt.condition(), conditionType,
                expressionToken(stmt.condition()),
                "For-loop condition must be bool.");
  }
  const ScopeStack beforeLoop = scopes;
  const std::optional<bool> condition = stmt.condition()
                                            ? constantBoolean(stmt.condition())
                                            : std::optional<bool>(true);
  ++loopDepth;
  beginValueControlFlow(ValueControlFlowKind::Loop, stmt);
  if (condition == false) {
    analyzeMoveUnreachable(stmt.body());
  } else {
    analyzeLoopBody(stmt.body());
  }
  const ScopeStack bodyScopes = scopes;
  ValueControlFlowContext valueFlow = endValueControlFlow();
  const FlowSummary bodyFlow = summarizeFlow(stmt.body().get());
  std::vector<ScopeStack> incrementInputs;
  if (condition != false && bodyFlow.canFallThrough) {
    incrementInputs.push_back(bodyScopes);
  }
  if (condition != false) {
    for (ScopeStack &continueState : valueFlow.continueStates) {
      incrementInputs.push_back(std::move(continueState));
    }
  }

  ScopeStack afterIteration = beforeLoop;
  semanticModel.recordFullExpression(stmt, stmt.increment());
  discardResult(stmt.increment());
  if (!incrementInputs.empty()) {
    scopes = mergedValueStates(beforeLoop, incrementInputs);
    analyze(stmt.increment());
    afterIteration = scopes;
    validateLoopBackedge(beforeCondition, afterIteration,
                         expressionToken(stmt.condition() ? stmt.condition()
                                                          : stmt.increment()));
  } else {
    scopes = beforeLoop;
    analyzeMoveUnreachable(stmt.increment());
  }
  --loopDepth;

  const ScopeStack loanScopes =
      mergedValueStates(beforeLoop, {beforeLoop, bodyScopes, afterIteration});
  std::vector<ScopeStack> exitStates;
  if (condition != true) {
    exitStates.push_back(beforeLoop);
    if (!incrementInputs.empty() && condition != false) {
      exitStates.push_back(afterIteration);
    }
  }
  for (ScopeStack &breakState : valueFlow.breakStates) {
    exitStates.push_back(std::move(breakState));
  }
  const ScopeStack moveScopes = exitStates.empty()
                                    ? beforeLoop
                                    : mergedValueStates(beforeLoop, exitStates);
  scopes = loanScopes;
  applyMoveStates(moveScopes);
  endRawPointerLoop(afterIteration,
                    !incrementInputs.empty() && condition != false);
  endScope();
  endLoanFlowLoop();
}

auto SemanticVisitor::Impl::visitRangeForStmt(const RangeForStmt &stmt)
    -> void {
  if (!stmt.initializer()) {
    analyzeRangeForStatement(stmt);
    return;
  }
  beginScope();
  analyzeInitStatement(stmt.initializer(), false);
  analyzeRangeForStatement(stmt);
  endScope();
}

auto SemanticVisitor::Impl::analyzeRangeForStatement(const RangeForStmt &stmt)
    -> void {
  const auto *syntax = stmtAs<BlockStmt>(stmt.lowered().get());
  if (syntax == nullptr || syntax->statements().empty())
    return;
  beginScope();
  // Protocol selection needs the checked owner type. Keep both parts in the
  // same statement region so ordinary range loans retain their original
  // endpoints and source-place identities.
  const std::size_t region = loanFlow.nextRegion++;
  recordSourceDebugStatement(*syntax);
  analyzeStatementsInRegion(StmtList{syntax->statements().front()}, region, 0);
  const BindingInfo *resolvedOwner =
      semanticModel.findBinding(*stmt.ownerBinding());
  SemanticType sourceType =
      resolvedOwner == nullptr ? SemanticType::Unknown : resolvedOwner->type;
  const bool ownedSource = sourceType.kind != SemanticType::Reference;
  if (!ownedSource && sourceType.arguments.size() == 1) {
    SemanticType referent = sourceType.arguments.front();
    sourceType = std::move(referent);
  }
  const auto generated = [&](TokenKind kind, std::string spelling) {
    const Token &anchor = stmt.colon();
    return Token(kind, std::move(spelling), std::monostate{}, anchor.position,
                 anchor.line, anchor.source, false, true);
  };
  const auto hasMember = [&](const char *name) {
    return findMember(sourceType, generated(TokenKind::IDENTIFIER, name)) !=
               nullptr ||
           symbolicRangeMemberReturnType(sourceType, name).has_value() ||
           symbolicMemberReturnType(sourceType, name).has_value();
  };
  // Existing begin/end ranges retain their protocol. An owning next-value
  // range has no borrowed dereference: each take_next call returns a new owner.
  const bool consuming = !hasMember("begin") && !hasMember("begin_mut") &&
                         (hasMember("has_next") || hasMember("take_next"));
  if (consuming) {
    if (!ownedSource || containsBorrowedState(sourceType)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2083", DiagnosticPhase::Semantics, stmt.colon(),
          "Consuming range iteration requires an owned value without stored "
          "borrows.");
      diagnostic.hints.emplace_back("Transfer a named range with "
                                    "std::move(range); it becomes unavailable "
                                    "after the transfer.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
    if (stmt.bindingType().reference) {
      report(stmt.bindingName(),
             "A consuming range yields owned values; use a value binding "
             "without '&'.",
             "GTI-S2083");
    }
    const Token cursorName = generated(
        TokenKind::IDENTIFIER, stmt.ownerBinding()->name().lexeme + "_consume");
    const auto variable = [](const Token &name) -> ExprPtr {
      return std::make_unique<Variable>(name);
    };
    const auto memberCall = [&](const char *name) -> ExprPtr {
      return std::make_unique<Call>(
          std::make_unique<Get>(variable(cursorName),
                                generated(TokenKind::DOT, "."),
                                generated(TokenKind::IDENTIFIER, name)),
          std::vector<TypeRef>{}, generated(TokenKind::RIGHT_PAREN, ")"),
          ExprList{});
    };
    ExprList moveArguments;
    moveArguments.push_back(variable(stmt.ownerBinding()->name()));
    auto cursor = std::make_shared<VariableDecl>(
        Mutability::Mutable, TypeRef(generated(TokenKind::AUTO, "auto")),
        cursorName,
        std::make_unique<Call>(
            std::make_unique<QualifiedName>(NamePath(
                std::vector<Token>{generated(TokenKind::IDENTIFIER, "std"),
                                   generated(TokenKind::IDENTIFIER, "move")})),
            std::vector<TypeRef>{}, generated(TokenKind::RIGHT_PAREN, ")"),
            std::move(moveArguments)));
    auto element = std::make_shared<VariableDecl>(
        stmt.bindingMutability(), stmt.bindingType(), stmt.bindingName(),
        memberCall("take_next"));
    const auto *originalBody = stmtAs<BlockStmt>(stmt.coreLoop()->body().get());
    StmtList iteration{element, originalBody->statements().back()};
    auto loop = std::make_shared<ForStmt>(
        std::make_shared<EmptyStmt>(generated(TokenKind::SEMICOLON, ";")),
        memberCall("has_next"), nullptr,
        std::make_unique<BlockStmt>(std::move(iteration)));
    auto lowering = std::make_shared<RangeForStmt>(
        stmt.keyword(), stmt.bindingMutability(), stmt.bindingType(),
        stmt.bindingName(), stmt.colon(),
        std::make_unique<BlockStmt>(
            StmtList{syntax->statements().front(), cursor, loop}),
        stmt.ownerBinding(), nullptr, cursor.get(), nullptr, element.get(),
        loop.get(), nullptr, stmt.sourceBody());
    analyzeStatementsInRegion(StmtList{cursor, loop}, region, 1);
    const auto *hasNext =
        semanticModel.findCall(*exprAs<Call>(loop->condition().get()));
    const auto *takeNext =
        semanticModel.findCall(*exprAs<Call>(element->initializer().get()));
    const BindingInfo *cursorInfo = semanticModel.findBinding(*cursor);
    const BindingInfo *elementInfo = semanticModel.findBinding(*element);
    const auto exactCall = [&](const ResolvedCallInfo *call,
                               CallReceiverMode receiver) {
      return call != nullptr &&
             (call->function != 0 || containsOpenTypeParameter(sourceType)) &&
             call->parameterTypes.empty() && call->defaultArguments.empty() &&
             call->receiverMode == receiver;
    };
    if (!exactCall(hasNext, CallReceiverMode::ReadOnlyPlace) ||
        hasNext->returnType != SemanticType::Bool) {
      report(stmt.colon(),
             "A consuming range requires an exact read-only bool has_next().",
             "GTI-S2083");
    }
    if (!exactCall(takeNext, CallReceiverMode::MutablePlace) ||
        takeNext->returnType == SemanticType::Void ||
        takeNext->returnType == SemanticType::Unknown ||
        takeNext->returnType.kind == SemanticType::Reference ||
        takeNext->returnType.kind == SemanticType::StringView ||
        takeNext->returnType.kind == SemanticType::CString ||
        containsBorrowedState(takeNext->returnType) ||
        takeNext->borrowOrigin != BorrowOriginKind::None ||
        !takeNext->borrowFields.empty() || !takeNext->borrowArguments.empty() ||
        takeNext->borrowPlace || takeNext->dependentTextReturn ||
        takeNext->dependentTextPublication) {
      report(
          stmt.colon(),
          "A consuming range requires an exact mutable take_next() returning "
          "an independent owned value.",
          "GTI-S2083");
    }
    semanticModel.record(
        stmt,
        {.consumingLowering = std::move(lowering),
         .strategy = RangeIterationStrategy::Consuming,
         .rangeType = sourceType,
         .iteratorType = sourceType,
         .elementType =
             elementInfo == nullptr ? SemanticType::Unknown : elementInfo->type,
         .owner = semanticModel.findBinding(*stmt.ownerBinding())->symbol,
         .iterator = cursorInfo == nullptr ? 0 : cursorInfo->symbol,
         .element = elementInfo == nullptr ? 0 : elementInfo->symbol,
         .compareFunction = hasNext == nullptr ? 0 : hasNext->function,
         .dereferenceFunction = takeNext == nullptr ? 0 : takeNext->function,
         .ownsRangeTemporary = true});
    endScope();
    return;
  }
  analyzeStatementsInRegion(
      StmtList(syntax->statements().begin() + 1, syntax->statements().end()),
      region, 1);
  endScope();

  const bool mutableElementRequested =
      stmt.bindingMutability() == Mutability::Mutable &&
      stmt.bindingType().reference.has_value();
  bool reportedMutableRangeContract = false;
  if (mutableElementRequested && stmt.ownerBinding() != nullptr) {
    const ExprPtr &source = stmt.ownerBinding()->initializer();
    const ExpressionInfo *sourceInfo =
        source ? semanticModel.findExpression(*source) : nullptr;
    if (sourceInfo != nullptr && sourceInfo->category == ValueCategory::Place &&
        sourceInfo->access != AccessMode::Mutable) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2083", DiagnosticPhase::Semantics, stmt.bindingName(),
          "Mutable range iteration requires a mutable owner or mutable "
          "range reference.");
      diagnostic.hints.emplace_back(
          "Declare the range owner mutable, or use a read-only element "
          "reference without 'mut'.");
      diagnostics.emplace_back(std::move(diagnostic));
      reportedMutableRangeContract = true;
    } else if (sourceInfo != nullptr &&
               sourceInfo->category == ValueCategory::Place &&
               sourceInfo->access == AccessMode::Mutable) {
      // Forming mutable element references uses the range owner's mutable
      // binding even when each write occurs through the loop variable.
      recordMutableBindingUse(source);
    }
  }

  const BindingInfo *owner =
      stmt.ownerBinding() == nullptr
          ? nullptr
          : semanticModel.findBinding(*stmt.ownerBinding());
  const BindingInfo *range =
      stmt.rangeBinding() == nullptr
          ? nullptr
          : semanticModel.findBinding(*stmt.rangeBinding());
  const BindingInfo *iterator =
      stmt.iteratorBinding() == nullptr
          ? nullptr
          : semanticModel.findBinding(*stmt.iteratorBinding());
  const BindingInfo *sentinel =
      stmt.sentinelBinding() == nullptr
          ? nullptr
          : semanticModel.findBinding(*stmt.sentinelBinding());
  const BindingInfo *element =
      stmt.elementBinding() == nullptr
          ? nullptr
          : semanticModel.findBinding(*stmt.elementBinding());
  const BindingInfo *elementOwner =
      stmt.elementOwnerBinding() == nullptr
          ? nullptr
          : semanticModel.findBinding(*stmt.elementOwnerBinding());
  const VariableDecl *accessBinding = stmt.elementOwnerBinding() == nullptr
                                          ? stmt.elementBinding()
                                          : stmt.elementOwnerBinding();

  SemanticType rangeType =
      range == nullptr ? SemanticType::Unknown : range->type;
  if (rangeType.kind == SemanticType::Reference &&
      rangeType.arguments.size() == 1) {
    SemanticType referent = rangeType.arguments.front();
    rangeType = std::move(referent);
  }
  const bool symbolicReadRange =
      symbolicRangeMemberReturnType(rangeType, "begin").has_value();
  const bool symbolicMutableRange =
      symbolicRangeMemberReturnType(rangeType, "begin_mut").has_value();
  if (rangeType != SemanticType::Unknown &&
      rangeType.kind != SemanticType::Array &&
      !(rangeType.kind == SemanticType::StringView &&
        textViewMemberFactory("begin").has_value() &&
        textViewMemberFactory("end").has_value()) &&
      rangeType.kind != SemanticType::Class && !symbolicReadRange &&
      !(mutableElementRequested && symbolicMutableRange)) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2083", DiagnosticPhase::Semantics, stmt.colon(),
        std::string(mutableElementRequested ? "Mutable" : "Read-only") +
            " range iteration requires a fixed array or a class "
            "implementing the exact structural iterator protocol; found '" +
            typeSpelling(rangeType) + "'.");
    diagnostic.hints.emplace_back(
        mutableElementRequested
            ? "Provide exact begin_mut()/end(), comparison, mutable "
              "dereference, and prefix-increment operations, or iterate a "
              "mutable fixed array."
            : "Provide exact read-only begin()/end(), comparison, "
              "dereference, and prefix-increment operations, or iterate a "
              "fixed array.");
    diagnostics.emplace_back(std::move(diagnostic));
  }

  const auto selectedCall = [&](const ExprPtr &expression) -> FunctionId {
    const auto *call = exprAs<Call>(expression.get());
    const ResolvedCallInfo *resolved =
        call == nullptr ? nullptr : semanticModel.findCall(*call);
    return resolved == nullptr ? 0 : resolved->function;
  };
  const auto selectedOperator = [&](const ExprPtr &expression) -> FunctionId {
    const ResolvedOperatorInfo *resolved =
        expression ? semanticModel.findOperator(*expression) : nullptr;
    return resolved == nullptr ? 0 : resolved->function;
  };

  SemanticType elementType =
      element == nullptr ? SemanticType::Unknown : element->type;
  AccessMode elementAccess = AccessMode::ReadOnly;
  if (elementType.kind == SemanticType::Reference &&
      elementType.arguments.size() == 1) {
    elementAccess = elementType.referenceAccess;
    SemanticType referent = elementType.arguments.front();
    elementType = std::move(referent);
  }
  const ForStmt *core = stmt.coreLoop();
  const FunctionId beginFunction =
      stmt.iteratorBinding() == nullptr
          ? 0
          : selectedCall(stmt.iteratorBinding()->initializer());
  const FunctionId endFunction =
      stmt.sentinelBinding() == nullptr
          ? 0
          : selectedCall(stmt.sentinelBinding()->initializer());
  const auto *endpointCall =
      stmt.sentinelBinding() == nullptr
          ? nullptr
          : exprAs<Call>(stmt.sentinelBinding()->initializer().get());
  const ResolvedCallInfo *resolvedEndpoint =
      endpointCall == nullptr ? nullptr : semanticModel.findCall(*endpointCall);
  // The hidden sentinel binding can copy a reference result. Its resulting
  // value type alone does not prove that evaluating the endpoint creates no
  // borrow: preserve the selected call's authoritative return/origin facts.
  const bool nonBorrowingEndpoint =
      endFunction != 0 && resolvedEndpoint != nullptr && sentinel != nullptr &&
      resolvedEndpoint->returnType.kind != SemanticType::Reference &&
      !containsBorrowedState(resolvedEndpoint->returnType) &&
      resolvedEndpoint->borrowOrigin == BorrowOriginKind::None &&
      resolvedEndpoint->borrowFields.empty() &&
      resolvedEndpoint->borrowArguments.empty() &&
      !resolvedEndpoint->borrowPlace;
  const FunctionId compareFunction =
      core == nullptr ? 0 : selectedOperator(core->condition());
  const FunctionId dereferenceFunction =
      accessBinding == nullptr ? 0
                               : selectedOperator(accessBinding->initializer());
  const FunctionId incrementFunction =
      core == nullptr ? 0 : selectedOperator(core->increment());
  const ResolvedOperatorInfo *dereference =
      accessBinding == nullptr || !accessBinding->initializer()
          ? nullptr
          : semanticModel.findOperator(*accessBinding->initializer());
  const bool exclusiveInlineProxy =
      mutableElementRequested && iterator != nullptr &&
      iterator->type.kind == SemanticType::Class &&
      containsBorrowedState(iterator->type) &&
      elementType.kind == SemanticType::Class &&
      containsBorrowedState(elementType) && dereference != nullptr &&
      dereference->borrowOrigin == BorrowOriginKind::Receiver &&
      dereference->borrowFields.empty();
  if (exclusiveInlineProxy && resolvedEndpoint != nullptr &&
      (!nonBorrowingEndpoint || !resolvedEndpoint->parameterTypes.empty() ||
       !resolvedEndpoint->defaultArguments.empty() ||
       resolvedEndpoint->neverReturns ||
       resolvedEndpoint->dispatch != CallDispatch::Static ||
       resolvedEndpoint->receiverMode != CallReceiverMode::ReadOnlyPlace)) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2083", DiagnosticPhase::Semantics, stmt.colon(),
        "Mutable inline-proxy range iteration requires a statically selected "
        "read-only endpoint call that can return an independent sentinel "
        "without arguments or a borrowed result.");
    if (resolvedEndpoint->declaration != nullptr)
      diagnostic.related.push_back(
          {tokenSpan(resolvedEndpoint->declaration->name()),
           "This endpoint cannot be evaluated while the exclusive cursor is "
           "temporarily inaccessible."});
    diagnostic.hints.emplace_back(
        "Provide a read-only end() that returns an independent sentinel "
        "value without default arguments or virtual dispatch; an empty "
        "variadic endpoint is valid when its resolved call has no arguments.");
    diagnostics.emplace_back(std::move(diagnostic));
  }
  const bool mutableProtocolAvailable =
      rangeType.kind == SemanticType::Array || symbolicMutableRange ||
      (beginFunction != 0 && endFunction != 0 && compareFunction != 0 &&
       dereferenceFunction != 0 && incrementFunction != 0 &&
       elementAccess == AccessMode::Mutable);
  if (mutableElementRequested && !mutableProtocolAvailable &&
      !reportedMutableRangeContract) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2083", DiagnosticPhase::Semantics, stmt.bindingName(),
        "This range does not provide mutable element loans for a mutable "
        "reference binding.");
    diagnostic.hints.emplace_back(
        "Provide begin_mut() and a mutable dereference path that returns "
        "'mut T&', or use a read-only element reference.");
    diagnostics.emplace_back(std::move(diagnostic));
  }
  const ExpressionInfo *elementValue =
      accessBinding == nullptr || !accessBinding->initializer()
          ? nullptr
          : semanticModel.findExpression(*accessBinding->initializer());
  const bool elementBorrowsCursorRegions =
      rangeType.kind != SemanticType::Array && !mutableElementRequested &&
      elementAccess == AccessMode::ReadOnly && elementValue != nullptr &&
      elementValue->category == ValueCategory::Value &&
      cursorRegionDereference(dereference, elementValue->type);
  const ClassInfo *cursor =
      iterator == nullptr ? nullptr : classInfo(iterator->type);
  const bool disjointElements = mutableElementRequested &&
                                elementAccess == AccessMode::Mutable &&
                                (rangeType.kind == SemanticType::Array ||
                                 (cursor != nullptr && cursor->unsafeDisjoint));
  semanticModel.record(
      stmt, {.strategy = rangeType.kind == SemanticType::Array
                             ? RangeIterationStrategy::FixedArray
                             : RangeIterationStrategy::Structural,
             .rangeType = rangeType,
             .iteratorType =
                 iterator == nullptr ? SemanticType::Unknown : iterator->type,
             .sentinelType =
                 sentinel == nullptr ? SemanticType::Unknown : sentinel->type,
             .elementType = elementType,
             .elementAccess = elementAccess,
             .owner = owner == nullptr ? 0 : owner->symbol,
             .rangeCarrier = range == nullptr ? 0 : range->symbol,
             .iterator = iterator == nullptr ? 0 : iterator->symbol,
             .sentinel = sentinel == nullptr ? 0 : sentinel->symbol,
             .element = element == nullptr ? 0 : element->symbol,
             .elementOwner = elementOwner == nullptr ? 0 : elementOwner->symbol,
             .beginFunction = beginFunction,
             .endFunction = endFunction,
             .compareFunction = compareFunction,
             .dereferenceFunction = dereferenceFunction,
             .incrementFunction = incrementFunction,
             .arrayLength = rangeType.kind == SemanticType::Array &&
                                    rangeType.arrayLengthParameterId == 0
                                ? rangeType.arrayLength
                                : 0,
             .ownsRangeTemporary = owner != nullptr &&
                                   owner->type.kind != SemanticType::Reference,
             .nonBorrowingEndpoint = nonBorrowingEndpoint,
             .materializesElementValue =
                 elementOwner != nullptr &&
                 elementOwner->type.kind != SemanticType::Reference,
             .elementBorrowsCursorRegions = elementBorrowsCursorRegions,
             .disjointElements = disjointElements});
}

auto SemanticVisitor::Impl::visitFunctionDecl(const FunctionDecl &stmt)
    -> void {
  const bool defaultsOnly = std::exchange(defaultArgumentsOnly, false);
  FunctionDemandScope pauseDemand(semanticModel, nullptr);
  const FunctionInfo *definitionInfo = semanticModel.findFunction(stmt);
  if (stmt.definitionOwner() && definitionInfo == nullptr)
    return; // The registration diagnostic owns an unmatched definition.
  // The generated entry of an `async int main` that was rejected.
  if (stmt.asyncProgramEntry() && !asyncProgramEntryBound)
    return;
  // Generated source is not an occurrence of what it names.
  struct GeneratedEntryScope {
    Impl &self;
    bool active;
    ~GeneratedEntryScope() {
      if (active)
        self.semanticModel.setToolingOccurrencesEnabled(
            self.toolingOccurrences);
    }
  } generatedEntry{*this, stmt.asyncProgramEntry()};
  if (generatedEntry.active)
    semanticModel.setToolingOccurrencesEnabled(false);
  struct DefinitionContext {
    Impl &self;
    std::vector<std::string> namespaceScope;
    SourceUnitId unit;
    std::optional<ClassId> owner;
    bool active;
    ~DefinitionContext() {
      if (!active)
        return;
      self.exitDeclarationContext(self.currentClass);
      self.currentNamespace = std::move(namespaceScope);
      self.currentSourceUnit = unit;
      self.currentClass = owner;
    }
  } context{*this, currentNamespace, currentSourceUnit, currentClass,
            stmt.definitionOwner().has_value() && !instanceAnalysisActive};
  if (context.active) {
    enterDeclarationContext(definitionInfo->namespaceScope,
                            sourceUnitFor(stmt.name()),
                            definitionInfo->ownerClass);
  }
  const auto ownerParameters =
      catalog.definitionOwnerGenericParameters.find(&stmt);
  struct OwnerParameterScope {
    Impl &self;
    bool active;
    ~OwnerParameterScope() {
      if (active)
        self.endTypeParameterScope();
    }
  } ownerScope{*this, ownerParameters !=
                          catalog.definitionOwnerGenericParameters.end()};
  if (ownerScope.active)
    beginTypeParameterScope(ownerParameters->second);
  if (context.active)
    validateType(*stmt.definitionOwner());
  const DeclarationOrderScope declarationOrder{*this, stmt};
  // A declaration analysed on demand (see ensureBodyAnalyzed) is complete;
  // the lexical pass must not process it a second time. Concrete-instance
  // reanalysis is a separate request and always runs.
  if (!instanceAnalysisActive &&
      !visitedFunctionDeclarations.insert(&stmt).second) {
    return;
  }
  const std::size_t functionDiagnosticStart = diagnostics.size();
  constexprForExpandedBodies = 0;
  const std::vector<GenericParameterInfo> &genericParameters =
      genericParametersFor(stmt);
  beginTypeParameterScope(genericParameters);
  if (!instanceAnalysisActive)
    validateNominalGenericDefaults(stmt.genericParameters(), genericParameters);
  const FunctionInfo *functionInfo = semanticModel.findFunction(stmt);
  const bool staticMethod =
      functionInfo != nullptr && functionInfo->staticMember;
  const bool requirementsValid = beginRequirementScope(functionInfo);
  if (stmt.requiresClause())
    recordConstraintPredicateUses(stmt.requiresClause()->requirements());
  // A conversion operator is named by its target, whose tokens are type
  // references of their own, so its occurrence is the `operator` keyword.
  const bool conversionOperator =
      stmt.operatorName() &&
      stmt.operatorName()->kind == OverloadedOperator::Conversion;
  const Token &functionToken = !stmt.operatorName() ? stmt.name()
                               : conversionOperator
                                   ? stmt.operatorName()->keyword
                                   : stmt.operatorName()->symbol;
  const SymbolId functionSymbol = recordFunctionSymbol(stmt);
  attachDeclarationDocumentation(functionSymbol, stmt);
  OccurrenceRole functionRoles = OccurrenceRole::Declaration;
  if (stmt.body()) {
    functionRoles |= OccurrenceRole::Definition;
  }
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(functionToken),
       .kind = SemanticOccurrenceKind::Function,
       .symbol = functionSymbol,
       .roles = functionRoles,
       .name = conversionOperator && functionInfo != nullptr
                   ? "operator " + typeSpelling(functionInfo->returnType)
               : stmt.operatorName() ? std::string(operatorSourceSpelling(
                                           stmt.operatorName()->kind))
                                     : stmt.name().lexeme,
       .type = functionInfo == nullptr ? SemanticType::Unknown
                                       : functionInfo->returnType,
       .function = &stmt});
  const bool isEntryPoint = functionInfo != nullptr && functionInfo->entryPoint;
  if (isEntryPoint && stmt.unsafeKeyword()) {
    report(*stmt.unsafeKeyword(),
           "The hosted entry point cannot require an unsafe caller.",
           "GTI-S2055");
  }
  // Draft RFC 0015 slice 1: reject the async declaration forms it does not
  // support yet; the body is analyzed either way.
  checkAsyncDeclaration(stmt, functionInfo);
  const bool intrinsicDeclaration =
      functionInfo != nullptr && functionInfo->intrinsic != IntrinsicKind::None;
  const auto reportContract = [&](const Token &where, std::string message) {
    diagnostics.push_back(makeDiagnostic(DiagnosticId::InvalidFunctionContract,
                                         where, {std::move(message)}));
  };
  std::unordered_set<std::string> functionAttributeNames;
  std::unordered_set<std::string> testCaseNames;
  validateCodegenAttributes(
      stmt.functionAttributes(),
      functionInfo != nullptr && !stmt.hasCLinkage() &&
          !stmt.runtimeBinding() && !stmt.isMacro() && !stmt.isPure() &&
          functionInfo->bodyDeclaration() != nullptr &&
          functionInfo->bodyDeclaration()->body() != nullptr);
  if (stmt.isMacro()) {
    const Token &keyword = *stmt.macroKeyword();
    if (functionInfo == nullptr || functionInfo->ownerClass != 0 ||
        isEntryPoint || stmt.hasCLinkage() || stmt.runtimeBinding() ||
        !stmt.body() || stmt.isConstexpr() || stmt.unsafeKeyword() ||
        stmt.operatorName() || stmt.hasFunctionAttribute("noreturn") ||
        stmt.hasFunctionAttribute("test") ||
        stmt.hasFunctionAttribute("thread_confined_callback") ||
        std::any_of(stmt.parameters().begin(), stmt.parameters().end(),
                    [](const Parameter &parameter) {
                      return parameter.mutability == Mutability::Mutable ||
                             parameter.type.reference;
                    })) {
      reportContract(
          keyword,
          stmt.isProceduralMacro()
              ? "A procedural macro requires a defined, safe, "
                "non-constexpr namespace-scope function with "
                "immutable value parameters."
              : "A typed macro requires a defined, safe, non-constexpr "
                "namespace-scope template with typed expression "
                "parameters.");
    } else if (!stmt.isProceduralMacro() && !validMacroBody(*stmt.body())) {
      reportContract(keyword,
                     "A macro body supports automatic locals, expressions, "
                     "blocks, if and local loops. Break and continue must "
                     "target a loop within that macro; returns are local to "
                     "the macro. Propagation, "
                     "lambdas, static storage and generated declarations "
                     "require an ordinary helper.");
    }
    std::unordered_set<std::string> expressionParameters;
    for (const auto &parameter : stmt.parameters())
      if (!parameter.name.lexeme.empty() &&
          !expressionParameters.insert(parameter.name.lexeme).second)
        reportContract(parameter.name,
                       "Macro expression parameter names must be unique.");
    if (stmt.isProceduralMacro()) {
      if (!semanticModel.proceduralInputKind(stmt))
        reportContract(
            keyword, "A procedural macro requires exactly one "
                     "std::syntax::tokens or std::syntax::source parameter and "
                     "a std::syntax::expr result, without generics, "
                     "defaults, packs or constraints.");
    }
  }
  for (const auto &contract : stmt.functionAttributes()) {
    const Token &attribute = contract.name;
    if (attribute.lexeme == "deferred") {
      reportContract(attribute,
                     "The [[deferred]] attribute has been removed; use a "
                     "typed #macro declaration instead.");
      diagnostics.back().hints.emplace_back(
          "Write '#macro name(typed parameters) { ... }' without a return "
          "type.");
      continue;
    }
    if (attribute.lexeme == "inline" || attribute.lexeme == "noinline" ||
        attribute.lexeme == "cold") {
      continue;
    }
    if (attribute.lexeme == "unborrowed") {
      // Async slice 3: the argument of the named by-value parameter carries
      // no borrow. Std-only until RFC 0004 settles how a user states it, so
      // no user API meets a 'static-style bound first.
      const SourceUnit *unit =
          sourceGraph ? sourceGraph->findUnit(currentSourceUnit) : nullptr;
      const auto named =
          contract.argument
              ? std::find_if(stmt.parameters().begin(), stmt.parameters().end(),
                             [&](const Parameter &parameter) {
                               return parameter.name.lexeme ==
                                      contract.argument->lexeme;
                             })
              : stmt.parameters().end();
      const std::size_t index =
          static_cast<std::size_t>(named - stmt.parameters().begin());
      if (unit == nullptr ||
          (!unit->prelude && unit->role != SourceUnitRole::StandardLibrary)) {
        reportContract(attribute,
                       "[[unborrowed(...)]] is reserved for the standard "
                       "library until RFC 0004 decides how a declaration "
                       "states that an argument carries no borrow.");
      } else if (named == stmt.parameters().end()) {
        reportContract(attribute, "[[unborrowed(...)]] must name a parameter "
                                  "of this function.");
      } else if (named->pack || (functionInfo != nullptr &&
                                 index < functionInfo->parameterTypes.size() &&
                                 functionInfo->parameterTypes[index].kind ==
                                     SemanticType::Reference)) {
        reportContract(attribute, "[[unborrowed(...)]] names a by-value "
                                  "parameter: a reference argument always "
                                  "borrows.");
      }
      continue;
    }
    if (attribute.lexeme == "destroys_only") {
      const SourceUnit *unit =
          sourceGraph ? sourceGraph->findUnit(currentSourceUnit) : nullptr;
      if (unit == nullptr ||
          (!unit->prelude && unit->role != SourceUnitRole::StandardLibrary))
        reportContract(attribute, "[[destroys_only(...)]] is reserved for the "
                                  "standard library.");
      else if (!stmt.destroysOnlyParameter())
        reportContract(attribute, "[[destroys_only(...)]] must name a type "
                                  "parameter of this function.");
      continue;
    }
    if (attribute.lexeme == "test") {
      if (contract.argument) {
        const auto &label = std::get<std::string>(contract.argument->literal);
        if (!validTestCaseLabel(label))
          reportContract(*contract.argument,
                         "A test case name requires 1–256 UTF-8 bytes without "
                         "'/' or control characters.");
        else if (!testCaseNames.insert(label).second)
          reportContract(*contract.argument,
                         "Duplicate test case name '" + label + "'.");
        if (std::any_of(stmt.functionAttributes().begin(),
                        stmt.functionAttributes().end(), [](const auto &a) {
                          return a.name.lexeme == "test" && !a.argument;
                        }))
          reportContract(
              attribute,
              "Named test cases cannot be combined with bare [[test]].");
      } else if (!functionAttributeNames.insert(attribute.lexeme).second) {
        reportContract(attribute, "Duplicate function attribute 'test'.");
      }
      if (functionInfo == nullptr || functionInfo->ownerClass != 0 ||
          functionInfo->internalLinkage || isEntryPoint ||
          !functionInfo->genericParameters.empty() ||
          functionInfo->parameterPack ||
          (!contract.argument && !functionInfo->parameterTypes.empty()) ||
          functionInfo->returnType != SemanticType::Void ||
          functionInfo->requiresUnsafe || stmt.hasCLinkage() ||
          stmt.runtimeBinding() || !stmt.body() || stmt.operatorName() ||
          stmt.isConsteval()) {
        reportContract(
            attribute,
            "A test requires a defined, safe, non-generic, non-static "
            "namespace-scope void function; parameters require named "
            "[[test(\"name\", arguments...)]].");
      }
      continue;
    }
    if (attribute.lexeme == "thread_confined_callback") {
      if (!functionAttributeNames.insert(attribute.lexeme).second) {
        reportContract(
            attribute,
            "Duplicate function attribute 'thread_confined_callback'.");
      } else if (contract.argument || functionInfo == nullptr ||
                 functionInfo->ownerClass != 0 || isEntryPoint ||
                 !functionInfo->genericParameters.empty() ||
                 functionInfo->parameterPack || functionInfo->requiresUnsafe ||
                 functionInfo->tracksCaller || stmt.hasCLinkage() ||
                 stmt.runtimeBinding() || !stmt.body() || stmt.operatorName()) {
        reportContract(attribute, "A thread_confined_callback contract "
                                  "requires a defined, non-generic, "
                                  "safe namespace-scope GTI function without "
                                  "caller tracking or attribute arguments.");
      }
      continue;
    }
    if (attribute.lexeme == "discardable") {
      if (!functionAttributeNames.insert(attribute.lexeme).second) {
        reportContract(attribute,
                       "Duplicate function attribute 'discardable'.");
      } else if (functionInfo != nullptr &&
                 functionInfo->returnType == SemanticType::Void) {
        reportContract(
            attribute,
            "A discardable contract requires a non-void return type.");
      }
      continue;
    }
    if (attribute.lexeme != "noreturn" && attribute.lexeme != "track_caller") {
      reportContract(attribute, "Unknown GTI function attribute '" +
                                    attribute.lexeme + "'.");
    } else if (!functionAttributeNames.insert(attribute.lexeme).second) {
      reportContract(attribute, "Duplicate function attribute '" +
                                    attribute.lexeme + "'.");
    } else if (isEntryPoint && attribute.lexeme == "track_caller") {
      reportContract(attribute,
                     "The hosted entry point has no GTI caller location and "
                     "cannot use [[track_caller]].");
    } else if (stmt.operatorName()) {
      reportContract(
          attribute,
          "Function contracts are not yet supported on operator "
          "declarations; use an ordinary named GTI method or function.");
    } else if (stmt.hasCLinkage() || stmt.runtimeBinding() ||
               stmt.isVirtual() || stmt.isOverride() || stmt.isPure() ||
               (functionInfo != nullptr && functionInfo->virtualMethod) ||
               (!stmt.body() && !intrinsicDeclaration)) {
      reportContract(attribute,
                     "This attribute requires a defined, non-polymorphic GTI "
                     "function.");
    }
  }
  if (sourceGraph != nullptr && currentSourceUnit != 0 &&
      currentSourceUnit != sourceGraph->entryUnit() &&
      currentNamespace.empty() && !currentClass && functionDepth == 0 &&
      stmt.name().lexeme == "main") {
    report(stmt.name(),
           "The main entry point can only be declared in the entry source "
           "file.",
           "GTI-S2025");
  }
  if (!genericParameters.empty() && currentNamespace.empty() && !currentClass &&
      stmt.name().lexeme == "main") {
    report(stmt.name(), "The main entry point cannot be generic.");
  }
  validateRuntimeBinding(stmt);
  const bool enclosingPackTypeReference = allowPackTypeReference;
  const bool enclosingProceduralSyntaxType = allowProceduralSyntaxType;
  allowPackTypeReference = true;
  allowProceduralSyntaxType =
      stmt.isProceduralMacro() || stmt.isConstexpr() ||
      (functionInfo && syntaxIntrinsic(functionInfo->intrinsic));
  const bool checked = declarationChecked(stmt.name());
  if (!checked) {
    const std::size_t before = diagnostics.size();
    validateType(stmt.returnType());
    if (functionInfo && diagnostics.size() == before)
      validateSignatureConstants(
          stmt.returnType(), typeOf(stmt.returnType(), stmt.returnMutability()),
          functionInfo->returnType);
  }
  allowProceduralSyntaxType = enclosingProceduralSyntaxType;
  allowPackTypeReference = enclosingPackTypeReference;
  const bool methodDeclaration = currentClass && functionDepth == 0;
  const bool polymorphic =
      methodDeclaration &&
      (stmt.isVirtual() || stmt.isPure() || stmt.isOverride() ||
       (!staticMethod &&
        classInfo(*currentClass).kind == ClassKind::Interface));
  const bool directOwningPayloadTransport =
      stmt.body() != nullptr && !intrinsicDeclaration &&
      !stmt.runtimeBinding() && !stmt.hasCLinkage() && !stmt.operatorName() &&
      !polymorphic;
  if ((stmt.isVirtual() || stmt.isOverride() || stmt.isPure()) &&
      !methodDeclaration) {
    const Token &location =
        stmt.isVirtual() ? *stmt.virtualKeyword()
                         : (stmt.isOverride() ? *stmt.overrideKeyword()
                                              : stmt.pureSpecifier()->equal);
    report(location,
           "Polymorphic specifiers are valid only on class, struct, or "
           "interface methods.",
           "GTI-S2042");
  }
  if (stmt.isStatic() && !methodDeclaration && currentNamespace.empty() &&
      stmt.name().lexeme == "main") {
    report(*stmt.staticKeyword(),
           "The main entry point cannot have internal static linkage.",
           "GTI-S2039");
  }
  if (stmt.requiresClause()) {
    if (polymorphic) {
      report(stmt.requiresClause()->keyword,
             "Trailing requires clauses are not supported on polymorphic "
             "methods in the bounded requirements model.",
             "GTI-S2049");
    }
  }
  if (!checked) {
    validateFunctionPacks(stmt, genericParameters);
    validateOperatorDeclaration(stmt, methodDeclaration);
    if (functionInfo != nullptr && !instanceAnalysisActive)
      validateSignatureRegions(stmt, *functionInfo);
    if (functionInfo != nullptr)
      validateWrittenTextOverride(stmt, *functionInfo);
  }
  // RFC 0004: a signature whose elision yields a complete contract has one.
  const bool hasReturnBorrowSummary =
      !checked && functionInfo != nullptr &&
      (functionInfo->returnBorrowOrigin != BorrowOriginKind::None ||
       signatureCompleteReturnBorrow(*functionInfo, stmt.receiverMutability())
           .has_value());
  const SemanticType declaredReturnType =
      typeOf(stmt.returnType(), stmt.returnMutability());
  // A source body can establish a complete conditional return contract without
  // a single unconditional origin (for example, a dependency-free variant).
  // Each return and each call still requires its independently checked complete
  // dependency set; a declaration alone cannot supply this authority.
  // A class whose stored references are guarded by a payload field is such a
  // conditional carrier too.
  const bool completeConditionalReturn =
      !checked && stmt.body() &&
      (declaredReturnType.kind == SemanticType::Enum ||
       declaredReturnType.kind == SemanticType::Class) &&
      [&] {
        const auto inventory = storedReferenceInventory(declaredReturnType);
        return inventory && std::any_of(inventory->begin(), inventory->end(),
                                        [](const auto &path) {
                                          return !path.conditions.empty();
                                        });
      }();
  if (!checked)
    validateOwningPayloadEnumByValueBoundary(
        declaredReturnType, stmt.returnType().name.last(), "function return",
        directOwningPayloadTransport);
  if (!checked)
    validateReferencePlacement(
        stmt.returnType(),
        methodDeclaration || intrinsicDeclaration || hasReturnBorrowSummary ||
            isBorrowReturningType(declaredReturnType),
        methodDeclaration ? "method return type" : "function return type",
        false, false,
        hasReturnBorrowSummary &&
            (hasExplicitBorrowContract(stmt) ||
             patternResultContract(stmt, declaredReturnType)));
  bool explainMissingReturnAfterBody = false;
  if (checked) {
    // The package's own compilation has reported on this declaration.
  } else if (nestsBorrowedState(declaredReturnType) &&
             !isBorrowedCarrierReference(declaredReturnType)) {
    report(stmt.name(),
           "Borrowed state cannot be nested in a function return type in "
           "the current lifetime model.",
           "GTI-S2045");
  } else if (isBorrowReturningType(declaredReturnType) &&
             !intrinsicDeclaration && !hasReturnBorrowSummary &&
             functionInfo != nullptr && !hasExplicitBorrowContract(stmt) &&
             !patternResultContract(stmt, declaredReturnType) &&
             // A complete conditional contract comes from the body, but it
             // cannot choose between several eligible owners: that signature
             // is ambiguous for a carrier just as for a plain reference.
             (!completeConditionalReturn ||
              functionReturnBorrowSummary(
                  functionInfo->returnType, functionInfo->parameterTypes,
                  functionInfo->ownerClass, functionInfo->staticMember,
                  functionInfo->intrinsic)
                      .eligibleParameters > 1)) {
    explainMissingReturnAfterBody =
        stmt.body() && requirementsValid &&
        !(stmt.isMacro() && !stmt.isProceduralMacro()) &&
        !deferTrustedBody(stmt);
    if (!explainMissingReturnAfterBody)
      reportMissingFunctionReturnBorrowSummary(stmt, *functionInfo);
  }
  if (stmt.returnMutability() == Mutability::Mutable) {
    // A result in a region the method itself binds comes from the parameters
    // written in that region, so the receiver's access does not limit it.
    const auto borrowsOnlyParameters = [&] {
      if (functionInfo == nullptr)
        return false;
      const auto lifetime = explicitLifetimeResult(
          stmt, functionInfo->parameterTypes, functionInfo->ownerClass);
      return lifetime.kind == ExplicitLifetimeResult::Kind::Region &&
             !lifetime.classBinder && !lifetime.parameters.empty();
    };
    if (!stmt.returnType().reference) {
      report(stmt.name(), "A mutable function return must be a reference type.",
             "GTI-S2017");
    } else if (methodDeclaration && !staticMethod &&
               stmt.receiverMutability() != ReceiverMutability::Mutable &&
               !borrowsOnlyParameters()) {
      report(stmt.name(),
             "A mutable reference return requires a mutable receiver.",
             "GTI-S2017");
    }
  }
  for (const Parameter &parameter : stmt.parameters()) {
    const bool enclosingParameterPackTypeReference = allowPackTypeReference;
    const bool enclosingParameterProceduralSyntaxType =
        allowProceduralSyntaxType;
    allowPackTypeReference = true;
    allowProceduralSyntaxType =
        stmt.isProceduralMacro() || stmt.isConstexpr() ||
        (functionInfo && syntaxIntrinsic(functionInfo->intrinsic));
    if (!checked) {
      const std::size_t before = diagnostics.size();
      validateType(parameter.type);
      const auto index =
          static_cast<std::size_t>(&parameter - stmt.parameters().data());
      if (functionInfo && diagnostics.size() == before &&
          index < functionInfo->parameterTypes.size())
        validateSignatureConstants(parameter.type, typeOf(parameter),
                                   functionInfo->parameterTypes[index]);
    }
    allowProceduralSyntaxType = enclosingParameterProceduralSyntaxType;
    allowPackTypeReference = enclosingParameterPackTypeReference;
    if (!intrinsicDeclaration && !checked) {
      validateReferencePlacement(parameter.type, true, "function parameter");
    }
    const SemanticType declaredType = parameterBindingType(parameter);
    const SemanticType parameterType =
        parameter.pack && declaredType.kind == SemanticType::TypeParameter
            ? SemanticType::typePack(declaredType.genericParameterId)
            : declaredType;
    if (!checked)
      validateOwningPayloadEnumByValueBoundary(
          parameterType, parameter.type.name.last(), "function parameter",
          directOwningPayloadTransport);
    if (!checked && nestsBorrowedState(parameterType) &&
        !isBorrowedCarrierReference(parameterType)) {
      report(parameter.sourceAnchor(),
             "Function parameters cannot nest borrowed state in the "
             "current lifetime model.",
             "GTI-S2045");
    }
    const SymbolId parameterSymbol =
        recordParameterBinding(parameter, parameterType);
    BindingInfo parameterInfo =
        bindingInfo(parameterType, parameter.mutability == Mutability::Mutable
                                       ? AccessMode::Mutable
                                       : AccessMode::ReadOnly);
    if (parameterType.kind == SemanticType::StringView ||
        parameterType.kind == SemanticType::CString) {
      parameterInfo.traits = ownerDependentTextInfo(parameterType).traits;
    }
    parameterInfo.symbol = parameterSymbol;
    semanticModel.record(parameter, std::move(parameterInfo));
    if (declaredType == SemanticType::Void) {
      report(parameter.type.name.last(),
             "Function parameters cannot have type void.");
    }
  }
  const bool defaultsPermitted =
      !stmt.operatorName() && !stmt.runtimeBinding() && !stmt.hasCLinkage() &&
      !polymorphic && !isEntryPoint && !intrinsicDeclaration;
  std::string_view unsupportedContext = "this declaration";
  if (stmt.operatorName()) {
    unsupportedContext = "operator declarations";
  } else if (stmt.runtimeBinding() || intrinsicDeclaration) {
    unsupportedContext = "runtime or intrinsic declarations";
  } else if (stmt.hasCLinkage()) {
    unsupportedContext = "extern \"C\" declarations";
  } else if (polymorphic) {
    unsupportedContext = "virtual, override, or interface methods";
  } else if (isEntryPoint) {
    unsupportedContext = "the main entry point";
  }
  std::vector<SemanticType> concreteParameterTypes;
  concreteParameterTypes.reserve(stmt.parameters().size());
  for (const Parameter &parameter : stmt.parameters()) {
    const SemanticType declared = typeOf(parameter);
    concreteParameterTypes.push_back(
        parameter.pack && declared.kind == SemanticType::TypeParameter
            ? SemanticType::typePack(declared.genericParameterId)
            : declared);
  }
  analyzeParameterDefaults(
      stmt.parameters(), concreteParameterTypes,
      functionInfo == nullptr ? std::span<const std::size_t>{}
                              : std::span<const std::size_t>(
                                    functionInfo->defaultArgumentEffectOwners),
      DefaultArgumentOwnerKind::Function, defaultsPermitted, unsupportedContext,
      functionInfo != nullptr && functionInfo->parameterPack,
      !instanceAnalysisActive);
  const bool constexprDeclarationValid =
      validateConstexprFunction(stmt, methodDeclaration, intrinsicDeclaration,
                                declaredReturnType, isEntryPoint);
  validateNativeCArrayAttribute(stmt, declaredReturnType);
  validateNativeLinkNameAttribute(stmt);
  validateExternCFunction(stmt, methodDeclaration, declaredReturnType);
  if (isEntryPoint) {
    const SemanticType returnType =
        typeOf(stmt.returnType(), stmt.returnMutability());
    const bool invalidReturnType = returnType != SemanticType::Unknown &&
                                   returnType != SemanticType::Int32;
    ProgramEntryKind entryKind = ProgramEntryKind::None;
    FunctionId appendFunction = 0;
    bool invalidParameters = false;
    if (stmt.parameters().empty()) {
      entryKind = ProgramEntryKind::NoArguments;
    } else if (const std::optional<FunctionId> append =
                   ownedProgramEntryAppendFunction(stmt, *functionInfo)) {
      entryKind = ProgramEntryKind::OwnedArguments;
      appendFunction = *append;
    } else {
      invalidParameters = true;
    }
    if (invalidReturnType || invalidParameters || !stmt.body()) {
      const Token &location =
          invalidReturnType ? stmt.returnType().name.last()
                            : (invalidParameters && !stmt.parameters().empty()
                                   ? stmt.parameters().front().type.name.last()
                                   : stmt.name());
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2032", DiagnosticPhase::Semantics, location,
          "The main entry point requires either 'int main()' or "
          "'int main(int argc, std::vector<std::string> argv)'.");
      diagnostic.hints.emplace_back(
          "Include <std/string> and <std/vector> for the owned argument "
          "form; parameter names and ordinary 'mut' bindings may vary.");
      diagnostics.emplace_back(std::move(diagnostic));
      entryKind = ProgramEntryKind::None;
      appendFunction = 0;
    }
    // `async int main` is the body of the generated synchronous entry.
    if (stmt.isAsync()) {
      const auto &symbols = activeNamespaceSymbols();
      const auto symbol = symbols.find(stmt.name().lexeme);
      asyncProgramEntryBound =
          entryKind != ProgramEntryKind::None && asyncLibraryVisible() &&
          symbol != symbols.end() && symbol->second.overloads.size() == 1;
      entryKind = ProgramEntryKind::None;
      appendFunction = 0;
    }
    FunctionInfo updated = *functionInfo;
    updated.entryKind = entryKind;
    updated.entryArgumentAppendFunction = appendFunction;
    semanticModel.record(stmt, std::move(updated));
  }
  // A result written with the class's region (or `static`) names the
  // consumed value's external referent, not the destroyed shell.
  const auto consumedStoredResult = [&] {
    if (functionInfo == nullptr)
      return false;
    const auto lifetime = explicitLifetimeResult(
        stmt, functionInfo->parameterTypes, functionInfo->ownerClass);
    return lifetime.classBinder ||
           lifetime.kind == ExplicitLifetimeResult::Kind::Static;
  };
  if (!checked && stmt.receiverMutability() == ReceiverMutability::Consuming &&
      !consumedStoredResult()) {
    const SemanticType result =
        typeOf(stmt.returnType(), stmt.returnMutability());
    if (!conditionalReferenceReturn(result, {},
                                    currentClass ? openClassType(*currentClass)
                                                 : SemanticType::Unknown) &&
        (result.kind == SemanticType::Reference ||
         containsBorrowedState(result) ||
         (functionInfo != nullptr &&
          functionInfo->returnBorrowOrigin != BorrowOriginKind::None &&
          !receiverTextFieldResult(result, functionInfo->returnBorrowOrigin,
                                   functionInfo->returnBorrowFields)))) {
      report(stmt.name(),
             std::string("A consuming ") +
                 (stmt.operatorName() ? "operator" : "method") +
                 " cannot return a reference or tracked borrowed state.",
             "GTI-S2022");
    }
  }
  // A consumed receiver's cleanup runs after its result is published. When
  // that cleanup uses the receiver's stored references (a lifecycle-bound
  // carrier), an exclusive one cannot also lend its referent to the result:
  // the cleanup could write it while the shared result is live. Rust
  // likewise forbids moving a field out of a `Drop` type.
  if (!checked && stmt.receiverMutability() == ReceiverMutability::Consuming &&
      functionInfo != nullptr && functionInfo->ownerClass != 0 &&
      lifecycleBoundBorrowCarrierFor(openClassType(functionInfo->ownerClass)))
    if (const auto lifetime = explicitLifetimeResult(
            stmt, functionInfo->parameterTypes, functionInfo->ownerClass);
        lifetime.classBinder)
      if (const auto *owner = classInfo(functionInfo->ownerClass).declaration)
        for (const auto &member : owner->members()) {
          const auto *field = stmtAs<VariableDecl>(member.get());
          if (field == nullptr || !field->type().reference ||
              typeOf(field->type(), field->mutability()).referenceAccess !=
                  AccessMode::Mutable ||
              !field->type().referenceLifetime ||
              field->type().referenceLifetime->name.lexeme != lifetime.region)
            continue;
          report(stmt.name(),
                 "A consuming method of a class whose cleanup uses its "
                 "stored references cannot return a borrow in region '" +
                     lifetime.region +
                     "': cleanup still holds the exclusive "
                     "reference '" +
                     field->name().lexeme + "' while the result is live.",
                 "GTI-S2022");
          break;
        }
  if (!stmt.body() || !requirementsValid || defaultsOnly ||
      (stmt.isMacro() && !stmt.isProceduralMacro())) {
    // A typed macro is a statement template, not a callable value.
    // Its signature and body shape are checked here; actual substituted
    // expressions are checked in caller flow at each concrete invocation.
    if (stmt.body() && stmt.isMacro()) {
      analyzedBodies.insert(&stmt);
      semanticModel.recordAnalyzedFunctionBody(stmt);
    }
    endRequirementScope();
    endTypeParameterScope();
    return;
  }
  const bool declarationErrors =
      explainMissingReturnAfterBody ||
      hasErrorDiagnostics(
          std::span(diagnostics).subspan(functionDiagnosticStart));
  if (!instanceAnalysisActive && analyzedBodies.contains(&stmt)) {
    if (explainMissingReturnAfterBody && functionInfo != nullptr)
      reportMissingFunctionReturnBorrowSummary(stmt, *functionInfo);
    endRequirementScope();
    endTypeParameterScope();
    return;
  }
  const bool left = deferTrustedBody(stmt);
  if (left && recordedBody(stmt) && !ofPackage(stmt))
    replayBody(stmt.name(), &stmt);
  if (left && bindRecordedFacts(stmt)) {
    if (ownsBodyContext())
      requestSession.bodyContext->track(
          stmt,
          {.kind = BodyKind::Function,
           .id = functionInfo == nullptr ? 0 : functionInfo->id},
          BodyState::Deferred, stmt.isConstexpr() || stmt.isProceduralMacro());
    deferredBodyIndex.emplace(&stmt, deferredBodies.size());
    deferredBodies.push_back(
        {.declaration = &stmt,
         .function = functionInfo == nullptr ? 0 : functionInfo->id,
         .namespaceScope = currentNamespace,
         .sourceUnit = currentSourceUnit,
         .owner = currentClass,
         .declarationErrors = declarationErrors,
         .constexprDeclarationValid = constexprDeclarationValid,
         .declarationOrder = currentDeclarationOrder});
    endRequirementScope();
    endTypeParameterScope();
    return;
  }
  analyzeFunctionBody(stmt, functionInfo, declarationErrors,
                      constexprDeclarationValid, explainMissingReturnAfterBody);
  endRequirementScope();
  endTypeParameterScope();
}

// The declaration half of visitFunctionDecl has run (symbols, occurrences,
// contracts, signature validation); this is the body half. A trusted body
// deferred by the lexical pass re-enters here later with its declaration's
// namespace, class and generic scopes re-established, so the analysis it
// performs is the one it would have performed in place.
// Specialize the trusted descriptor methods to ordinary switch patterns,
// visitor calls, propagation and variant construction. These statements go
// through the same ownership checks and MIR lowering as handwritten source.
auto SemanticVisitor::Impl::reflectedEnumBody(const FunctionDecl &method,
                                              const FunctionInfo &function)
    -> std::shared_ptr<BlockStmt> {
  const auto &owner = classInfo(function.ownerClass);
  const bool fields = method.name().lexeme == "visit_fields";
  const bool visit = owner.compilerType == CompilerTypeKind::MetaType &&
                     (method.name().lexeme == "visit" || fields);
  const bool make = owner.compilerType == CompilerTypeKind::MetaEnumerator &&
                    method.name().lexeme == "make";
  if (!visit && !make)
    return nullptr;

  const SemanticType descriptor = substituteType(
      openClassType(owner.id),
      {.types = instanceTypeSubstitution, .values = instanceValueSubstitution});
  if (containsOpenTypeParameter(descriptor) || !concreteReanalysis()) {
    bodyFlow.deferredGenericFlow = true;
    return nullptr;
  }
  StmtList statements;
  auto finish = [&] {
    return std::make_shared<BlockStmt>(std::move(statements));
  };
  const auto reject = [&](std::string message, const char *code) {
    report(method.name(), std::move(message), code);
    // No specialized body exists after this error, so its empty source
    // placeholder cannot establish a missing-return diagnostic.
    bodyFlow.deferredGenericFlow = true;
    return finish();
  };
  if (descriptor.arguments.size() != 1 ||
      (make && descriptor.valueArguments.size() != 1) ||
      method.parameters().size() != (visit ? 2u : 1u)) {
    return reject("Invalid reflected payload operation signature.",
                  "GTI-S2019");
  }
  const auto &subject = descriptor.arguments.front();
  const auto enumeration = enumTypeFor(subject);
  if (!enumeration || !enumeration->payload) {
    return reject("This reflection operation requires a payload enum.",
                  "GTI-S2117");
  }
  if (!compilerTypeClass(CompilerTypeKind::MetaEnumerator) ||
      !compilerTypeClass(CompilerTypeKind::MetaPayloadField)) {
    return reject(
        "Payload reflection needs the alternative and field descriptors.",
        "GTI-S2019");
  }
  const auto &anchor = method.name();
  auto token = [&](TokenKind kind, std::string name) {
    Token generated(kind, std::move(name), std::monostate{}, anchor.position,
                    anchor.line, anchor.source, false, true);
    generated.sourceLength = static_cast<std::uint32_t>(anchor.lexeme.size());
    generated.expansion = ++nextExpansion;
    return generated;
  };
  auto id = [&](std::string name) {
    return token(TokenKind::IDENTIFIER, std::move(name));
  };
  auto var = [&](const Token &name) {
    return std::make_unique<Variable>(name);
  };
  auto call = [&](ExprPtr target, ExprList args,
                  std::vector<TypeRef> types = {}) -> ExprPtr {
    return std::make_unique<Call>(std::move(target), std::move(types),
                                  token(TokenKind::RIGHT_PAREN, ")"),
                                  std::move(args));
  };
  auto indexType = [&](size_t index) {
    auto literal = token(TokenKind::INT_LITERAL, std::to_string(index));
    literal.literal = static_cast<uint64_t>(index);
    TypeRef argument(literal);
    argument.genericArgumentSyntax = GenericArgumentSyntax::Value;
    argument.genericValueExpression =
        std::make_shared<ArrayExtentExpr>(literal);
    return argument;
  };
  TypeRef subjectType(owner.declaration->genericParameters().front().name);
  auto metaobject = [&](CompilerTypeKind kind, size_t index,
                        std::optional<size_t> field = {}) {
    const auto &cls = classInfo(compilerTypeClass(kind));
    std::vector<Token> names;
    for (auto &name : cls.namespaceScope)
      names.push_back(id(name));
    names.push_back(id(cls.name.lexeme));
    std::vector<TypeRef> args{subjectType, indexType(index)};
    if (field)
      args.push_back(indexType(*field));
    return call(std::make_unique<QualifiedName>(NamePath(std::move(names))), {},
                std::move(args));
  };
  auto callback = [&](std::string name, ExprList args) {
    return call(std::make_unique<Get>(var(method.parameters().back().name),
                                      token(TokenKind::DOT, "."),
                                      id(std::move(name))),
                std::move(args));
  };
  auto propagate = [&](ExprPtr value) -> ExprPtr {
    return std::make_unique<Unary>(token(TokenKind::QUESTION, "?"),
                                   std::move(value));
  };
  auto returned = [&](ExprPtr value) {
    return std::make_shared<ReturnStmt>(token(TokenKind::RETURN, "return"),
                                        std::move(value));
  };
  std::vector<SwitchArm> arms;
  size_t first = make ? descriptor.valueArguments.front().value : 0;
  if (first >= enumeration->enumerators.size()) {
    return reject("Reflected alternative index is out of range.", "GTI-S2111");
  }
  for (size_t i = first;
       i < (make ? first + 1 : enumeration->enumerators.size()); ++i) {
    const auto &variant = enumeration->enumerators[i];
    ExprPtr name = std::make_unique<QualifiedName>(
        NamePath(std::vector<Token>{subjectType.name.last(),
                                    id(variant.declaration->name.lexeme)}),
        subjectType);
    ExprList pattern, values;
    SwitchArm arm;
    auto callWithTag = [&](std::string operation) {
      ExprList args;
      args.push_back(metaobject(CompilerTypeKind::MetaEnumerator, i));
      return callback(std::move(operation), std::move(args));
    };
    if (visit && !fields)
      values.push_back(metaobject(CompilerTypeKind::MetaEnumerator, i));
    if (fields)
      arm.statements.push_back(std::make_shared<ExpressionStmt>(
          anchor, propagate(callWithTag("begin"))));
    for (size_t p = 0; p < variant.payloadTypes.size(); ++p) {
      const auto local = id("payload_" + std::to_string(p));
      if (visit) {
        pattern.push_back(std::make_unique<Variable>(
            local, token(TokenKind::AUTO, "auto"),
            token(TokenKind::AMPERSAND, "&"), std::nullopt));
        if (fields) {
          ExprList args;
          args.push_back(metaobject(CompilerTypeKind::MetaPayloadField, i, p));
          args.push_back(var(local));
          arm.statements.push_back(std::make_shared<ExpressionStmt>(
              anchor, propagate(callback("field", std::move(args)))));
        } else {
          values.push_back(var(local));
        }
      } else {
        ExprList args;
        args.push_back(metaobject(CompilerTypeKind::MetaPayloadField, i, p));
        auto produced = propagate(callback("produce", std::move(args)));
        statements.push_back(std::make_shared<VariableDecl>(
            Mutability::Immutable, TypeRef(token(TokenKind::AUTO, "auto")),
            local, std::move(produced)));
        ExprList moveArgs;
        moveArgs.push_back(var(local));
        values.push_back(call(std::make_unique<QualifiedName>(NamePath(
                                  std::vector<Token>{id("std"), id("move")})),
                              std::move(moveArgs)));
      }
    }
    if (make) {
      if (!values.empty())
        name = call(std::move(name), std::move(values));
      statements.push_back(returned(std::move(name)));
    } else {
      if (!pattern.empty())
        name = call(std::move(name), std::move(pattern));
      arm.labels.push_back({token(TokenKind::CASE, "case"), std::move(name),
                            token(TokenKind::COLON, ":")});
      arm.statements.push_back(returned(
          fields ? callWithTag("end") : callback("visit", std::move(values))));
      arms.push_back(std::move(arm));
    }
  }
  if (visit)
    statements.push_back(std::make_shared<SwitchStmt>(
        token(TokenKind::SWITCH, "switch"),
        var(method.parameters().front().name), std::move(arms)));
  return finish();
}

// `==` on a payload enum is one match of both operands: the same case, and
// every pair of its fields equal by the field type's own `==`. The trusted
// declaration is written once; each concrete enum supplies this body, which
// takes the ordinary ownership checks, operator selection and lowering.
auto SemanticVisitor::Impl::payloadEnumEqualBody(const FunctionDecl &function,
                                                 const FunctionInfo &info)
    -> std::shared_ptr<BlockStmt> {
  const auto *adapter = payloadEnumComparison(TokenKind::EQUAL_EQUAL);
  if (!adapter || adapter->id != info.id)
    return nullptr;
  const auto subject = substituteType(
      info.parameterTypes.front().arguments.front(),
      {.types = instanceTypeSubstitution, .values = instanceValueSubstitution});
  const auto enumeration = enumTypeFor(subject);
  if (containsOpenTypeParameter(subject) || !concreteReanalysis() ||
      !enumeration || !enumeration->payload) {
    bodyFlow.deferredGenericFlow = true;
    return nullptr;
  }
  const auto &anchor = function.name();
  auto token = [&](TokenKind kind, std::string name) {
    Token generated(kind, std::move(name), std::monostate{}, anchor.position,
                    anchor.line, anchor.source, false, true);
    generated.sourceLength = static_cast<std::uint32_t>(anchor.lexeme.size());
    generated.expansion = ++nextExpansion;
    return generated;
  };
  const TypeRef subjectType(function.genericParameters().front().name);
  auto returned = [&](ExprPtr value) {
    return std::make_shared<ReturnStmt>(token(TokenKind::RETURN, "return"),
                                        std::move(value));
  };
  auto boolean = [&](bool value) {
    return returned(std::make_unique<LiteralExpr>(Literal{value}));
  };
  auto label = [&](ExprPtr pattern) {
    return SwitchLabel{pattern ? token(TokenKind::CASE, "case")
                               : token(TokenKind::DEFAULT, "default"),
                       std::move(pattern), token(TokenKind::COLON, ":")};
  };
  auto match = [&](std::size_t operand, std::vector<SwitchArm> arms) {
    return std::make_shared<SwitchStmt>(
        token(TokenKind::SWITCH, "switch"),
        std::make_unique<Variable>(function.parameters()[operand].name),
        std::move(arms));
  };
  std::vector<SwitchArm> arms;
  for (const auto &variant : enumeration->enumerators) {
    std::vector<Token> fields[2];
    auto pattern = [&](std::size_t operand) {
      ExprPtr name = std::make_unique<QualifiedName>(
          NamePath(std::vector<Token>{
              subjectType.name.last(),
              token(TokenKind::IDENTIFIER, variant.declaration->name.lexeme)}),
          subjectType);
      ExprList bindings;
      for (std::size_t p = 0; p < variant.payloadTypes.size(); ++p) {
        fields[operand].push_back(
            token(TokenKind::IDENTIFIER,
                  (operand ? "right_" : "left_") + std::to_string(p)));
        bindings.push_back(std::make_unique<Variable>(
            fields[operand].back(), token(TokenKind::AUTO, "auto"),
            token(TokenKind::AMPERSAND, "&"), std::nullopt));
      }
      if (bindings.empty())
        return name;
      return ExprPtr(std::make_unique<Call>(
          std::move(name), std::vector<TypeRef>{},
          token(TokenKind::RIGHT_PAREN, ")"), std::move(bindings)));
    };
    SwitchArm same, outer;
    outer.labels.push_back(label(pattern(0)));
    same.labels.push_back(label(pattern(1)));
    ExprPtr equal;
    for (std::size_t p = 0; p < variant.payloadTypes.size(); ++p) {
      ExprPtr field =
          std::make_unique<Binary>(std::make_unique<Variable>(fields[0][p]),
                                   token(TokenKind::EQUAL_EQUAL, "=="),
                                   std::make_unique<Variable>(fields[1][p]));
      equal = equal ? std::make_unique<Logical>(std::move(equal),
                                                token(TokenKind::AND, "&&"),
                                                std::move(field))
                    : std::move(field);
    }
    same.statements.push_back(equal ? returned(std::move(equal))
                                    : boolean(true));
    std::vector<SwitchArm> inner;
    inner.push_back(std::move(same));
    if (enumeration->enumerators.size() > 1) {
      SwitchArm other;
      other.labels.push_back(label(nullptr));
      other.statements.push_back(boolean(false));
      inner.push_back(std::move(other));
    }
    outer.statements.push_back(match(1, std::move(inner)));
    arms.push_back(std::move(outer));
  }
  StmtList statements;
  statements.push_back(match(0, std::move(arms)));
  return std::make_shared<BlockStmt>(std::move(statements));
}

// Closed integer return trees have no callee, storage or cleanup demands.
// Re-prove that property from the current syntax and parameter scope before
// consulting the cache. Registration, declaration checks, flow finalization
// and all lowering and verification still run in the current request.
bool SemanticVisitor::Impl::analyzeApplicationReturn(const FunctionDecl &stmt) {
  if (currentReturnType != SemanticType::Int32 || currentClass || lambdaDepth ||
      functionDepth != 1 || !currentSourceUnit ||
      trustedUnit(currentSourceUnit) || stmt.isAsync() || stmt.isConstexpr() ||
      stmt.isConsteval() || stmt.isMacro() || stmt.isProceduralMacro() ||
      stmt.operatorName() || stmt.definitionOwner() || stmt.hasCLinkage() ||
      stmt.runtimeBinding() || !stmt.functionAttributes().empty() ||
      !stmt.body() || stmt.body()->statements().size() != 1 ||
      stmt.parameters().size() > 16)
    return false;
  const auto *returned = stmtAs<ReturnStmt>(stmt.body()->statements()[0].get());
  if (!returned || !returned->value())
    return false;

  // The sole supported substitution is the one type parameter bound to
  // int in both the signature and this concrete parameter environment.
  const auto &generics = stmt.sourceGenericParameters();
  if (instanceAnalysisActive) {
    if (generics.size() != 1 || generics[0].valueType || generics[0].pack ||
        generics[0].constraint || generics[0].lifetimeKeyword ||
        stmt.parameters().empty())
      return false;
  } else if (!generics.empty())
    return false;
  const auto scalar = [&](const TypeRef &type) {
    if (type.name.segments.size() != 1 || !type.arguments.empty())
      return false;
    const auto &token = type.name.first();
    return instanceAnalysisActive ? token.lexeme == generics[0].name.lexeme
                                  : token.kind == TokenKind::INT;
  };
  if (!scalar(stmt.returnType()))
    return false;

  std::string key = instanceAnalysisActive ? "instance:" : "function:";
  const auto append = [&](const Token &token) {
    if (token.generated || token.expansion || token.lexeme.empty() ||
        token.lexeme.size() > 128 || key.size() > 3800)
      return false;
    key += std::to_string(token.lexeme.size()) + ":" + token.lexeme;
    return true;
  };
  key += std::to_string(currentSourceUnit) + ":";
  if (!append(stmt.returnType().name.first()) || !append(stmt.name()) ||
      !append(returned->keyword()))
    return false;
  for (const auto &parameter : stmt.parameters()) {
    const auto *binding = semanticModel.findBinding(parameter);
    if (!binding || binding->type != SemanticType::Int32 ||
        parameter.mutability == Mutability::Mutable || parameter.hasDefault() ||
        parameter.pack || !scalar(parameter.type) || !append(parameter.name))
      return false;
  }
  key += "|";
  std::vector<const Expr *> tree;
  const auto collect = [&](auto &self, const Expr *expr,
                           unsigned depth) -> bool {
    if (!expr || depth > 32 || tree.size() >= 64)
      return false;
    if (const auto *variable = exprAs<Variable>(expr)) {
      const auto *symbol = resolve(variable->name());
      if (!symbol || symbol->type != SemanticType::Int32 || symbol->constant ||
          !std::ranges::any_of(stmt.parameters(),
                               [&](const Parameter &p) {
                                 return &p == symbol->parameterDeclaration;
                               }) ||
          !append(variable->name()))
        return false;
    } else if (const auto *literal = exprAs<LiteralExpr>(expr)) {
      const auto &token = literal->token();
      if (token.kind != TokenKind::INT_LITERAL ||
          token.numericSuffix != NumericSuffix::None || !append(token))
        return false;
    } else if (const auto *binary = exprAs<Binary>(expr)) {
      const auto &op = binary->oper();
      if ((op.lexeme != "+" && op.lexeme != "-" && op.lexeme != "*" &&
           op.lexeme != "/" && op.lexeme != "%") ||
          !append(op) || !self(self, binary->left().get(), depth + 1) ||
          !self(self, binary->right().get(), depth + 1))
        return false;
    } else
      return false;
    tree.push_back(expr);
    return tree.size() <= 64;
  };
  if (!collect(collect, returned->value().get(), 0))
    return false;
  throwIfCancelled();
  const auto cached = applicationBodies->lookup(key);
  if (!cached || cached->size() != tree.size()) {
    countWork(WorkKind::SemanticFunctionBody);
    const auto before = diagnostics.size();
    analyze(stmt.body()->statements());
    if (diagnostics.size() != before)
      return true;
    ApplicationAnswer answer;
    for (const auto *expr : tree) {
      const auto *info = semanticModel.findExpression(*expr);
      if (!info || info->type != SemanticType::Int32 ||
          semanticModel.findImmediateInvocation(*expr) ||
          semanticModel.findOperator(*expr) ||
          semanticModel.findConstruction(*expr) ||
          semanticModel.findExpressionAlias(*expr))
        return true;
      ApplicationExpression stored;
      if (const auto value = semanticModel.findConstant(*expr)) {
        const auto *integer = std::get_if<ConstantInteger>(&*value);
        if (!integer)
          return true;
        stored.constant = *integer;
      }
      stored.contextual = semanticModel.isContextualIntegerOperand(*expr);
      answer.push_back(stored);
    }
    applicationBodies->stage(std::move(key), std::move(answer));
    return true;
  }

  semanticModel.recordFullExpression(*returned, returned->value());
  for (std::size_t index = 0; index < tree.size(); ++index) {
    const auto &expr = *tree[index];
    const auto &fact = (*cached)[index];
    if (fact.contextual)
      semanticModel.recordContextualIntegerOperand(expr);
    if (exprAs<Variable>(&expr)) {
      // Bind places, symbol references and occurrences to this scope.
      (void)analyze(expr);
      continue;
    }
    const auto info = classifyExpression(expr, SemanticType::Int32);
    semanticModel.record(expr, info);
    if (fact.constant)
      semanticModel.recordConstant(expr, *fact.constant);
    semanticModel.recordDefinedFailure(expr,
                                       classifyDefinedFailure(expr, info));
    const auto token = expressionToken(expr);
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(token),
         .kind = SemanticOccurrenceKind::Expression,
         .roles = OccurrenceRole::Reference | OccurrenceRole::Read,
         .name = token.lexeme,
         .type = info.type,
         .traits = info.traits,
         .access = info.access});
  }
  applicationBodies->stage(std::move(key), *cached);
  currentType = currentReturnType;
  if (workMetrics) {
    if (instanceAnalysisActive)
      ++workMetrics->applicationInstanceBodyHits;
    else
      ++workMetrics->applicationBodyHits;
  }
  return true;
}

auto SemanticVisitor::Impl::analyzeFunctionBody(
    const FunctionDecl &stmt, const FunctionInfo *functionInfo,
    bool declarationErrors, bool constexprDeclarationValid,
    bool explainMissingReturnAfterBody, const BlockStmt *editedBody) -> void {
  SyntaxTypeScope syntaxScope{allowProceduralSyntaxType,
                              allowProceduralSyntaxType};
  allowProceduralSyntaxType = stmt.isProceduralMacro() || stmt.isConstexpr();
  // While a preamble is built, a body that bounded analysis would defer is
  // analysed now but reported only once an analysis resumed from the
  // preamble reaches it: its diagnostics and the functions it consulted are
  // bucketed at the end (see reachPreambleBodies).
  const bool bucketForPreamble = buildingPreamble && !instanceAnalysisActive &&
                                 !onDemandBodyAnalysis && functionDepth == 0 &&
                                 lambdaDepth == 0 && reachableDeferrable(stmt);
  // A project module cached before its importer is still an application
  // root. Carry its library demands through adoption just as the ordinary
  // reachable lexical pass would.
  const bool applicationPrefixBody =
      buildingPreamble && sourceGraph && currentSourceUnit &&
      !sourceGraph->isCompilerTrusted(currentSourceUnit);
  std::unordered_set<FunctionId> preambleDemands;
  FunctionDemandScope demandScope(
      semanticModel,
      bucketForPreamble ? &preambleDemands
      : applicationPrefixBody || trustedBodies == TrustedBodyAnalysis::Reachable
          ? &demandedFunctions
          : nullptr);
  // Only the owner of the body context completes a body for it; a worker
  // that shares the context analyses for itself.
  const bool completesTrackedBody = !instanceAnalysisActive &&
                                    ownsBodyContext() &&
                                    requestSession.bodyContext->tracked(&stmt);
  if (completesTrackedBody)
    requestSession.bodyContext->markInProgress(stmt);
  if (!instanceAnalysisActive) {
    if (boundCallables.erase(&stmt) != 0)
      if (const auto *recorded = semanticModel.findFunction(stmt)) {
        FunctionInfo updated = *recorded;
        updated.callableParameters.clear();
        semanticModel.record(*updated.declaration, std::move(updated));
        functionInfo = semanticModel.findFunction(stmt);
      }
    analyzedBodies.insert(&stmt);
    semanticModel.recordAnalyzedFunctionBody(stmt);
    bodiesInProgress.insert(&stmt);
    if (lateAnalyzedBodies != nullptr)
      lateAnalyzedBodies->push_back(&stmt);
  }
  struct InProgressGuard {
    Impl &impl;
    const FunctionDecl &stmt;
    ~InProgressGuard() { impl.bodiesInProgress.erase(&stmt); }
  } inProgressGuard{*this, stmt};
  const AskerScope asking{requestSession, stmt.name()};
  if (!concreteReanalysis())
    requestSession.asks[&stmt.name()];
  const std::size_t bodyDiagnosticStart = diagnostics.size();
  const Token &functionToken =
      stmt.operatorName() ? stmt.operatorName()->symbol : stmt.name();
  const bool isEntryPoint = functionInfo != nullptr && functionInfo->entryPoint;
  const bool methodDeclaration = currentClass && functionDepth == 0;
  const bool staticMethod =
      functionInfo != nullptr && functionInfo->staticMember;
  const auto reportContract = [&](const Token &where, std::string message) {
    diagnostics.push_back(makeDiagnostic(DiagnosticId::InvalidFunctionContract,
                                         where, {std::move(message)}));
  };
  // Errors anywhere in this function so far: the declaration half plus the
  // body analysed here.
  const auto functionErrors = [&] {
    return declarationErrors ||
           hasErrorDiagnostics(
               std::span(diagnostics).subspan(bodyDiagnosticStart));
  };
  const SemanticType enclosingReturnType = currentReturnType;
  auto enclosingLambdaReturn = std::move(currentLambdaReturn);
  currentLambdaReturn.reset();
  const ReceiverMutability enclosingReceiverMutability =
      currentReceiverMutability;
  LoanFlowState enclosingLoanFlow = std::move(loanFlow);
  BodyFlowState enclosingBodyFlow = std::move(bodyFlow);
  std::vector<ValueControlFlowContext> enclosingValueControlFlow =
      std::move(valueControlFlow);
  const bool enclosingStaticMemberFunction = currentStaticMemberFunction;
  auto enclosingRawPointerLoops = std::move(valueFlow.rawPointerLoops);
  const FunctionDecl *enclosingFunctionDeclaration = currentFunctionDeclaration;
  const ProgramEffectOwner enclosingEffectOwner = currentProgramEffectOwner;
  auto enclosingRawProgramStorage = saveRawProgramStorage();
  if (currentClass && functionDepth == 0) {
    currentReceiverMutability = stmt.receiverMutability();
    currentStaticMemberFunction = staticMethod;
  }
  loanFlow = {};
  bodyFlow = {};
  valueControlFlow.clear();
  currentReturnType = typeOf(stmt.returnType(), stmt.returnMutability());
  currentFunctionDeclaration = &stmt;
  if (functionInfo != nullptr && functionInfo->id != 0) {
    currentProgramEffectOwner = {.kind = ProgramEffectOwnerKind::Function,
                                 .id = functionInfo->id};
  }
  ++functionDepth;
  beginScope();
  beginSourceDebugBody(SourceDebugBodyKind::Function, &stmt,
                       stmt.extent().value_or(tokenSpan(functionToken)),
                       stmt.parameters(), nullptr, functionToken.expansion);
  if (methodDeclaration && !staticMethod) {
    declareReceiverState();
    if (Symbol *receiver = receiverStateSymbol();
        receiver != nullptr && isDirectStoredReferenceType(receiver->type)) {
      recordStoredEntryDependency(*receiver, 0, receiver->type, true);
    }
  }

  for (const Parameter &parameter : stmt.parameters()) {
    if (!parameter.name.lexeme.empty()) {
      const SemanticType declaredType = parameterBindingType(parameter);
      recordProgramCleanupEffects(declaredType, tokenSpan(parameter.name));
      declare(parameter.name,
              parameter.pack && declaredType.kind == SemanticType::TypeParameter
                  ? SemanticType::typePack(declaredType.genericParameterId)
                  : declaredType,
              parameter.mutability == Mutability::Mutable,
              SemanticBindingKind::Parameter, nullptr, &parameter);
      recordParameterEntryDependency(parameter);
    }
  }

  if (functionInfo && !editedBody) {
    if (auto generated = functionInfo->ownerClass
                             ? reflectedEnumBody(stmt, *functionInfo)
                             : payloadEnumEqualBody(stmt, *functionInfo)) {
      editedBody = generated.get();
      semanticModel.recordReflectedBody(stmt, std::move(generated));
    }
  }
  const auto expansionsBefore = semanticModel.constexprForExpansions.size();
  const auto declared = functionInfo && !instanceAnalysisActive
                            ? std::optional(*functionInfo)
                            : std::nullopt;
  // A function body owns the parameter scope, so do not add another scope.
  const auto &statements =
      (editedBody ? editedBody : stmt.body().get())->statements();
  if (!applicationBodies || editedBody || declarationErrors || !functionInfo ||
      diagnostics.size() != bodyDiagnosticStart ||
      !analyzeApplicationReturn(stmt)) {
    countWork(WorkKind::SemanticFunctionBody);
    analyze(statements);
  }
  if (explainMissingReturnAfterBody && functionInfo != nullptr)
    reportMissingFunctionReturnBorrowSummary(stmt, *functionInfo);
  const FlowSummary functionFlow = summarizeFlow(statements);
  const bool canFallThrough = functionFlow.canFallThrough;
  if (functionInfo != nullptr && functionInfo->neverReturns &&
      !bodyFlow.deferredGenericFlow && !functionErrors() &&
      (canFallThrough || functionFlow.normalReturn != nullptr)) {
    reportContract(
        functionFlow.normalReturn != nullptr
            ? functionFlow.normalReturn->keyword()
            : functionToken,
        "A [[noreturn]] function cannot return normally or reach the end "
        "of its body.");
  }
  if (currentReturnType != SemanticType::Void &&
      currentReturnType != SemanticType::Unknown && !isEntryPoint &&
      canFallThrough && !bodyFlow.deferredGenericFlow &&
      (functionInfo == nullptr || !functionInfo->neverReturns)) {
    const Token &location =
        stmt.operatorName() ? stmt.operatorName()->keyword : stmt.name();
    report(location,
           "Non-void function can reach the end without returning a value "
           "of type '" +
               typeSpelling(currentReturnType) + "'.",
           "GTI-S2031");
  }
  if (methodDeclaration && !staticMethod && canFallThrough) {
    requireInitializedReceiver(functionToken);
  }
  (void)finalizeCapturedText();
  finalizeLoanFlow();
  if (functionInfo != nullptr && !functionErrors()) {
    recordRestoredReferenceResult(*functionInfo);
    recordTaskInputs(stmt);
    if (stmt.receiverMutability() == ReceiverMutability::Consuming &&
        currentReturnType.kind == SemanticType::Reference &&
        !bodyFlow.deferredGenericFlow &&
        !containsOpenTypeParameter(currentReturnType)) {
      const auto *checked = semanticModel.findFunction(stmt);
      if (!checked || !checked->completeReturnBorrow)
        report(stmt.name(),
               "A consuming reference result must preserve a complete checked "
               "external dependency; the consumed receiver cannot own its "
               "storage.",
               "GTI-S2022");
    }
  }
  // The record has it, so it is the function that the last build checked, and
  // the code that is kept relies on what that build found of it. What this
  // check finds can depend on when something first needs the body.
  if (functionInfo && readsRecords && !instanceAnalysisActive && !editedBody &&
      !functionErrors() && sourceGraph)
    if (const auto *row = recordedCheck(stmt.name()); row && row->complete)
      (void)bindRecordedText(stmt, *row);
  // Also with an error in it: then this says what the others relied on.
  if (declared && !editedBody)
    if (const auto *checked = semanticModel.findFunction(stmt);
        checked && sameDeclaredFacts(*declared, *checked) &&
        // Such a loop's expansion can say which text a call returns.
        ((currentReturnType.kind != SemanticType::StringView &&
          currentReturnType.kind != SemanticType::CString) ||
         semanticModel.constexprForExpansions.size() == expansionsBefore))
      semanticModel.recordSignatureBody(stmt,
                                        exactMovedReturnParameter(*checked));
  endScope();
  // Only a primary analysis completes a definition; an instance reanalysis
  // of the same declaration must not stand in for it.
  if ((stmt.isConstexpr() || stmt.isProceduralMacro()) &&
      constexprDeclarationValid && !functionErrors() &&
      !instanceAnalysisActive) {
    constexprDefinitionsAnalyzed.insert(&stmt);
  }
  if (completesTrackedBody)
    requestSession.bodyContext->markAnalysed(
        stmt, stmt.isConstexpr() || stmt.isProceduralMacro());
  --functionDepth;
  currentReceiverMutability = enclosingReceiverMutability;
  loanFlow = std::move(enclosingLoanFlow);
  bodyFlow = std::move(enclosingBodyFlow);
  valueControlFlow = std::move(enclosingValueControlFlow);
  valueFlow.rawPointerLoops = std::move(enclosingRawPointerLoops);
  currentStaticMemberFunction = enclosingStaticMemberFunction;
  currentReturnType = enclosingReturnType;
  currentLambdaReturn = std::move(enclosingLambdaReturn);
  currentFunctionDeclaration = enclosingFunctionDeclaration;
  currentProgramEffectOwner = enclosingEffectOwner;
  restoreRawProgramStorage(std::move(enclosingRawProgramStorage));
  if (bucketForPreamble) {
    RequestSessionState::PreambleBody &bucket =
        requestSession.preambleBodies[&stmt];
    bucket.demands.assign(preambleDemands.begin(), preambleDemands.end());
    std::sort(bucket.demands.begin(), bucket.demands.end());
    bucket.diagnostics.assign(
        std::make_move_iterator(
            diagnostics.begin() +
            static_cast<std::ptrdiff_t>(bodyDiagnosticStart)),
        std::make_move_iterator(diagnostics.end()));
    diagnostics.resize(bodyDiagnosticStart);
    requestSession.preambleBodyOrder.push_back(&stmt);
  }
}

// The reachable policy can also defer checked package definitions that
// have portable contracts. A deferred override is never bound natively:
// processing a concrete class requests every virtual member from HIR.
auto SemanticVisitor::Impl::deferTrustedBody(const FunctionDecl &stmt) const
    -> bool {
  if ((trustedBodies == TrustedBodyAnalysis::Complete && !declarationsOnly) ||
      requiredFunctionBodies.contains(&stmt) || instanceAnalysisActive ||
      onDemandBodyAnalysis || functionDepth != 0 || lambdaDepth != 0) {
    return false;
  }
  return declarationsOnly || recordedBody(stmt) || reachableDeferrable(stmt);
}

// The last build of this application checked this body, and its signature and
// this row state all that a caller takes from it, as a cached result does for
// rustc. It is checked again only where its own code is needed: to compile an
// instance, or to run it at compile time.
auto SemanticVisitor::Impl::recordedBody(const FunctionDecl &declaration) const
    -> const CheckedBody * {
  const Token &name = declaration.name();
  if (!readsRecords || toolingOccurrences || buildingPreamble ||
      sourceGraph == nullptr || name.generated || name.expansion != 0 ||
      declaration.isProceduralMacro() ||
      requiredFunctionBodies.contains(&declaration) ||
      lateDemandRoots.contains(&declaration))
    return nullptr;
  return recordedCheck(name);
}

auto SemanticVisitor::Impl::recordedCheck(const Token &name) const
    -> const CheckedBody * {
  const SourceUnit *unit =
      std::as_const(*sourceGraph)
          .findUnit(sourceGraph->sourceUnitForPath(name.source.text()));
  if (unit == nullptr || unit->recordedChecks == nullptr)
    return nullptr;
  const auto row = unit->recordedChecks->find(name.position);
  return row == unit->recordedChecks->end() ? nullptr : &row->second;
}

// What a record says of a body beyond its declaration, by this program's names.
auto SemanticVisitor::Impl::bindRecordedFacts(const FunctionDecl &declaration)
    -> bool {
  const auto *row = recordedBody(declaration);
  if (row == nullptr)
    return true;
  const FunctionInfo *function = semanticModel.findFunction(declaration);
  if (!row->callables.empty() && !boundCallables.contains(&declaration)) {
    const auto *names = function ? namedDeclarations() : nullptr;
    auto contracts =
        names ? readCallables(row->callables, *function, *names) : std::nullopt;
    if (!contracts)
      return false;
    boundCallables.insert(&declaration);
    std::vector<FunctionId> targets;
    for (const auto &contract : *contracts)
      for (const auto &forwarding : contract.forwardings)
        targets.push_back(forwarding.function);
    FunctionInfo updated = *function;
    updated.callableParameters = std::move(*contracts);
    semanticModel.record(*updated.declaration, std::move(updated));
    // What it hands a callable to says the rest.
    for (const auto target : targets)
      if (const auto *callee = semanticModel.findFunction(target))
        requireBodyFacts(*callee);
    function = semanticModel.findFunction(declaration);
  }
  return function && !function->publishedTextFields.empty()
             ? true
             : bindRecordedText(declaration, *row);
}

// The text of its arguments that the result holds.
auto SemanticVisitor::Impl::bindRecordedText(const FunctionDecl &declaration,
                                             const CheckedBody &row) -> bool {
  const FunctionInfo *function = semanticModel.findFunction(declaration);
  if (row.publishedText.empty() &&
      (function == nullptr || function->publishedTextFields.empty()))
    return true;
  if (function == nullptr || function->returnType.kind != SemanticType::Class)
    return false;
  const auto &members = classInfo(function->returnType.classId).members;
  FunctionInfo updated = *function;
  updated.publishedTextFields.clear();
  for (const auto &[parameter, name] : row.publishedText) {
    const auto member = members.find(name);
    const auto field =
        member == members.end()
            ? SymbolId{0}
            : symbolForDeclaration(member->second.symbol.declaration);
    if (field == 0 || parameter >= function->parameterTypes.size())
      return false;
    updated.publishedTextFields.push_back(
        {.parameter = parameter, .field = field});
  }
  std::ranges::sort(updated.publishedTextFields);
  semanticModel.record(*updated.declaration, std::move(updated));
  return true;
}

// Overloads differ in their parameters.
auto SemanticVisitor::Impl::staticOwnerName() -> std::string {
  std::string name = "~";
  const std::vector<SemanticType> *parameters = nullptr;
  if (currentFunctionDeclaration) {
    const auto *info = semanticModel.findFunction(*currentFunctionDeclaration);
    name =
        info ? info->qualifiedName : currentFunctionDeclaration->name().lexeme;
    parameters = info ? &info->parameterTypes : nullptr;
  } else if (currentConstructorDeclaration) {
    const auto *info =
        semanticModel.findConstructor(*currentConstructorDeclaration);
    name = "constructor";
    parameters = info ? &info->parameterTypes : nullptr;
  }
  if (!currentFunctionDeclaration && currentClass)
    name = classInfo(*currentClass).name.lexeme + "::" + name;
  name += '(';
  if (parameters)
    for (const auto &type : *parameters)
      name += SemanticTypePrinter(semanticModel).print(type) + ',';
  return name + ')';
}

// A concrete instance reads the primary's contract, and may be the first to
// select it.
// The statics of the bodies that this analysis left alone.
auto SemanticVisitor::Impl::declareRecordedStatics() -> void {
  if (!readsRecords || !sourceGraph)
    return;
  for (const auto &unit : std::as_const(*sourceGraph).sourceUnits())
    for (const auto &variable : unit.recordedStatics)
      semanticModel.declareRecordedStatic(unit.id, unit.path.string(),
                                          variable);
}

auto SemanticVisitor::Impl::bindRecordedCallables() -> void {
  if (!readsRecords)
    return;
  std::vector<const FunctionDecl *> recorded;
  for (const auto &[_, function] : semanticModel.functions)
    if (const auto *body = function.bodyDeclaration();
        body && body->body() && !analyzedBodies.contains(body))
      if (const auto *row = recordedBody(*body); row && !row->callables.empty())
        recorded.push_back(body);
  for (const auto *body : recorded)
    (void)bindRecordedFacts(*body);
}

// Asks for the facts that a caller takes from a body, which a record may
// state. Compile-time evaluation needs the body itself (see requireBody).
auto SemanticVisitor::Impl::requireBodyFacts(const FunctionInfo &function)
    -> void {
  const FunctionDecl *body = function.bodyDeclaration();
  askForBody(body);
  if (body != nullptr && !analyzedBodies.contains(body) &&
      recordedBody(*body)) {
    reachRecorded(*body);
    if (bodiesInProgress.contains(body) || bindRecordedFacts(*body))
      return;
  }
  ensureBodyAnalyzed(function);
  (void)requireBody(body);
}

// A checked package row marked nativeEntry carries every fact a caller reads
// from the body, and the application binds the producer's native entry for
// it (C-TIME-06). Reaching such a definition therefore neither analyses it
// nor demands its callees. If HIR cannot bind the entry after all, it asks
// for the body through late demand, which analyses it like any other.
auto SemanticVisitor::Impl::boundPackageBody(
    const FunctionDecl &declaration) const -> bool {
  // The same conditions as reachableDeferrable, from the declaration's own
  // unit, so a worker without the deferral index answers identically.
  if (trustedBodies != TrustedBodyAnalysis::Reachable || buildingPreamble ||
      sourceGraph == nullptr || requiredFunctionBodies.contains(&declaration) ||
      lateDemandRoots.contains(&declaration) || declaration.isConstexpr() ||
      declaration.isMacro() || declaration.isProceduralMacro() ||
      declaration.name().generated || declaration.isVirtual() ||
      declaration.isOverride() || declaration.isPure())
    return false;
  const FunctionInfo *function = semanticModel.findFunction(declaration);
  if (function == nullptr && instanceBaseModel != nullptr)
    function = instanceBaseModel->findFunction(declaration);
  const SourceUnit *unit =
      function == nullptr ? nullptr
      : function->definition == &declaration
          ? sourceGraph->findUnit(sourceGraph->sourceUnitForPath(
                declaration.name().source.text()))
          : sourceGraph->findUnit(function->sourceUnit);
  if (unit == nullptr || sourceGraph->isCompilerTrusted(unit->id) ||
      (!unit->verifiedPackageBodies && !unit->recordedBodies) ||
      !unit->checkedFunctions ||
      declaration.name().source.text() != unit->path.native())
    return false;
  const auto row = unit->checkedFunctions->find(declaration.name().position);
  return row != unit->checkedFunctions->end() && row->second.nativeEntry &&
         (row->second.borrowContract.empty() ||
          packageBorrowContract(*function) == row->second.borrowContract);
}

// A build need not check a declaration again that the toolchain or the
// package's own build checked: its types, bounds and placement depend only on
// sources that have not changed since. A generic's instances still are, against
// the arguments this program gives them.
auto SemanticVisitor::Impl::declarationChecked(const Token &name) const
    -> bool {
  // What a macro expands to belongs to the code that invoked it.
  return !concreteReanalysis() && !name.generated && name.expansion == 0 &&
         !analyzingDependentConstantCondition &&
         unitChecked(sourceUnitFor(name));
}

// Such a body is analysed only for the instances that a program selects, even
// if its class is not generic. A constant evaluator reads the written body.
auto SemanticVisitor::Impl::leavesLifecycleBody(
    const ConstructorDecl &stmt) const -> bool {
  const auto &context = requestSession.bodyContext;
  const bool required = context ? context->constructorRequired(stmt)
                                : requiredConstructorBodies.contains(&stmt);
  return !required && lifecycleChecked(stmt.name());
}

auto SemanticVisitor::Impl::leavesLifecycleBody(
    const DestructorDecl &stmt) const -> bool {
  return lifecycleChecked(stmt.name());
}

auto SemanticVisitor::Impl::lifecycleChecked(const Token &name) const -> bool {
  if (name.generated || name.expansion != 0)
    return false;
  return unitChecked(sourceUnitFor(name)) ||
         (trustedBodies == TrustedBodyAnalysis::Reachable &&
          !toolingOccurrences && !buildingPreamble && sourceGraph != nullptr &&
          recordedCheck(name) != nullptr);
}

auto SemanticVisitor::Impl::unitChecked(SourceUnitId id) const -> bool {
  if (trustedBodies != TrustedBodyAnalysis::Reachable || toolingOccurrences ||
      buildingPreamble || sourceGraph == nullptr)
    return false;
  const SourceUnit *unit = std::as_const(*sourceGraph).findUnit(id);
  return unit != nullptr && (unit->verifiedPackageBodies ||
                             sourceGraph->isCompilerTrusted(unit->id));
}

auto SemanticVisitor::Impl::reachableDeferrable(const FunctionDecl &stmt) const
    -> bool {
  const auto *unit = sourceGraph == nullptr
                         ? nullptr
                         : sourceGraph->findUnit(currentSourceUnit);
  if (unit == nullptr || (unit->entry && !unit->recordedBodies)) {
    return false;
  }
  if (!sourceGraph->isCompilerTrusted(currentSourceUnit)) {
    // Match the exact source declaration whose call requirements were
    // imported. Transitive coverage without a contract only permits HIR
    // pruning. Package source never acquires compiler privileges.
    if (trustedBodies != TrustedBodyAnalysis::Reachable || buildingPreamble ||
        (!unit->verifiedPackageBodies && !unit->recordedBodies) ||
        !unit->checkedFunctions || stmt.name().generated ||
        stmt.name().source.text() != unit->path.native() ||
        !unit->checkedFunctions->contains(stmt.name().position))
      return false;
    const auto &contract =
        unit->checkedFunctions->at(stmt.name().position).borrowContract;
    if (!contract.empty()) {
      const auto *current = semanticModel.findFunction(stmt);
      if (!current || packageBorrowContract(*current) != contract)
        return false;
    }
  }
  if (stmt.isVirtual() || stmt.isOverride() || stmt.isPure()) {
    // A recorded edit can leave entire implementations unreachable. Only
    // defer a previously checked inline override in an unchanged dependency.
    // processClass enqueues all virtual members, including indirect targets,
    // and requirePrimaryBody obtains their facts before concrete lowering.
    if (!stmt.isOverride() || stmt.isPure() || !currentClass ||
        !stmt.genericParameters().empty() || !stmt.body() ||
        stmt.name().expansion || toolingOccurrences || unit->entry ||
        !unit->verifiedPackageBodies || unit->recordedBodies ||
        sourceGraph->isCompilerTrusted(unit->id) ||
        std::ranges::none_of(unit->packageEntries,
                             [](const auto &row) { return row->application; }))
      return false;
    const FunctionDemandScope inspectingDeclaration(semanticModel, nullptr);
    const auto *info = semanticModel.findFunction(stmt);
    if (!info || info->definition || info->bodyDeclaration() != &stmt ||
        info->ownerClass != *currentClass || info->sourceUnit != unit->id)
      return false;
  }
  if (currentClass && classInfo(*currentClass).kind == ClassKind::Interface &&
      !stmt.isStatic()) {
    return false;
  }
  // Constexpr calls and procedural expansions demand deferred bodies through
  // requireBody/withBodyDemands; the test-only eager policy keeps their
  // definitions checked in place. A build runs few of a package's procedural
  // macros again, because it keeps what they expanded to.
  if (stmt.isProceduralMacro()
          ? !deferConstexprBodies || sourceGraph->isCompilerTrusted(unit->id)
          : stmt.isConstexpr() && !deferConstexprBodies) {
    return false;
  }
  return true;
}

auto SemanticVisitor::Impl::enterDeclarationContext(
    const std::vector<std::string> &namespaceScope, SourceUnitId sourceUnit,
    std::optional<ClassId> owner) -> void {
  currentNamespace = namespaceScope;
  currentSourceUnit = sourceUnit;
  currentClass = owner;
  if (owner) {
    const ClassInfo &info = classInfo(*owner);
    beginTypeParameterScope(info.genericParameters);
    beginScope();
    for (const auto &[name, member] : info.members) {
      scopes.back().emplace(name, member.symbol);
    }
    addEnclosingClassStaticMembers(*owner);
  }
}

auto SemanticVisitor::Impl::addEnclosingClassStaticMembers(ClassId owner)
    -> void {
  // Detached and concrete body analysis must see the same lexical static
  // members as the declaration walk, without capturing an outer receiver.
  for (ClassId parent = classInfo(owner).enclosingClass; parent != 0;
       parent = classInfo(parent).enclosingClass) {
    for (const auto &[name, member] : classInfo(parent).members) {
      if (member.symbol.staticMember)
        scopes.back().emplace(name, member.symbol);
    }
  }
}

auto SemanticVisitor::Impl::exitDeclarationContext(std::optional<ClassId> owner)
    -> void {
  if (owner) {
    endScope();
    endTypeParameterScope();
  }
}

auto SemanticVisitor::Impl::captureBodyLocalState() -> BodyLocalState {
  BodyLocalState state{
      .scopes = std::move(scopes),
      .typeParameterScopes = std::move(typeParameterScopes),
      .valueParameterScopes = std::move(valueParameterScopes),
      .typePackScopes = std::move(typePackScopes),
      .requirementScopes = std::move(requirementScopes),
      .currentNamespace = std::move(currentNamespace),
      .currentSourceUnit = currentSourceUnit,
      .currentClass = currentClass,
      .currentFunctionDeclaration = currentFunctionDeclaration,
      .currentConstructorDeclaration = currentConstructorDeclaration,
      .analyzingFieldInitializer = analyzingFieldInitializer,
      .analyzingConstructorInitializer = analyzingConstructorInitializer,
      .analyzingDefaultArgument = analyzingDefaultArgument,
      .analyzingDependentConstantCondition =
          analyzingDependentConstantCondition,
      .constantConditionGenericDependency = constantConditionGenericDependency,
      .currentDefaultArgumentRoot = currentDefaultArgumentRoot,
      .currentDefaultParameterNames = std::move(currentDefaultParameterNames),
      .analyzingCallCallee = analyzingCallCallee,
      .currentStaticMemberFunction = currentStaticMemberFunction,
      .allowPackTypeReference = allowPackTypeReference,
      .allowProceduralSyntaxType = allowProceduralSyntaxType,
      .loanFlow = std::move(loanFlow),
      .bodyFlow = std::move(bodyFlow),
      .fullExpressionStates = std::move(requestSession.fullExpressionStates),
      .valueControlFlow = std::move(valueControlFlow),
      .contextualInitializerType = contextualInitializerType,
      .contextualInitializerExpression = contextualInitializerExpression,
      .contextualReturnValue = contextualReturnValue,
      .trackAssertionDiagnostics = requestSession.trackAssertionDiagnostics,
      .contextualOperatorIntegerType = contextualOperatorIntegerType,
      .contextualCallableResult = contextualCallableResult,
      .contextualResultUse = contextualResultUse,
      .currentReceiverMutability = currentReceiverMutability,
      .suppressedProjectedPlaceReads = std::move(suppressedProjectedPlaceReads),
      .constructorDepth = constructorDepth,
      .destructorDepth = destructorDepth,
      .functionDepth = functionDepth,
      .loopDepth = loopDepth,
      .switchDepth = switchDepth,
      .lambdaDepth = lambdaDepth,
      .lambdaUncapturedLocals = std::move(lambdaUncapturedLocals),
      .structuredBindingElements = std::move(structuredBindingElements),
      .currentType = currentType,
      .currentReturnType = currentReturnType,
      .currentLambdaReturn = std::move(currentLambdaReturn),
      .currentProgramEffectOwner = currentProgramEffectOwner,
      .rawPointerLoops = std::move(valueFlow.rawPointerLoops),
      .rawProgramStorage = saveRawProgramStorage(),
      .measureTopLevelStatements = measureTopLevelStatements,
      .onDemandBodyAnalysis = onDemandBodyAnalysis,
      .macroExpansionDepth = macroExpansionDepth,
      .macroExpandedBodies = macroExpandedBodies,
      .macroOutermostInvocation = macroOutermostInvocation,
      .macroLimitReported = macroLimitReported,
      .macroActiveBodies = std::move(macroActiveBodies),
      .proceduralActive = std::move(proceduralActive),
      .proceduralWork = std::move(proceduralWork),
      .proceduralSyntaxBudget = std::move(proceduralSyntaxBudget),
      .constexprForFrames = std::move(constexprForFrames),
      .constexprForExpandedBodies = constexprForExpandedBodies};
  // The clean state a declaration-level body starts from; keep in step with
  // prepareInstanceAnalysis. The model keeps accumulating facts, so its root
  // index stays valid. Only active caller temporary frames are body-local;
  // preserve them while a demanded callee analyzes its own expressions.
  scopes.clear();
  typeParameterScopes.clear();
  valueParameterScopes.clear();
  typePackScopes.clear();
  requirementScopes.clear();
  currentNamespace.clear();
  currentSourceUnit = 0;
  currentClass.reset();
  currentFunctionDeclaration = nullptr;
  currentConstructorDeclaration = nullptr;
  analyzingFieldInitializer = false;
  analyzingConstructorInitializer = false;
  analyzingDefaultArgument = false;
  analyzingDependentConstantCondition = false;
  constantConditionGenericDependency = false;
  currentDefaultArgumentRoot = nullptr;
  currentDefaultParameterNames.clear();
  analyzingCallCallee = false;
  currentStaticMemberFunction = false;
  allowPackTypeReference = false;
  allowProceduralSyntaxType = false;
  loanFlow = {};
  bodyFlow = {};
  requestSession.fullExpressionStates.clear();
  valueControlFlow.clear();
  contextualInitializerType.reset();
  contextualInitializerExpression = nullptr;
  contextualReturnValue = nullptr;
  requestSession.trackAssertionDiagnostics = false;
  contextualOperatorIntegerType.reset();
  contextualCallableResult.reset();
  contextualResultUse.reset();
  currentReceiverMutability = ReceiverMutability::ReadOnly;
  suppressedProjectedPlaceReads.clear();
  constructorDepth = 0;
  destructorDepth = 0;
  functionDepth = 0;
  loopDepth = 0;
  switchDepth = 0;
  lambdaDepth = 0;
  lambdaUncapturedLocals.clear();
  structuredBindingElements.clear();
  currentType = SemanticType::Unknown;
  currentReturnType = SemanticType::Unknown;
  currentLambdaReturn.reset();
  currentProgramEffectOwner = {};
  valueFlow.rawPointerLoops = {};
  measureTopLevelStatements = false;
  macroExpansionDepth = 0;
  macroExpandedBodies = 0;
  macroOutermostInvocation.reset();
  macroLimitReported = false;
  macroActiveBodies.clear();
  proceduralActive.clear();
  proceduralWork.reset();
  proceduralSyntaxBudget.reset();
  constexprForFrames.clear();
  constexprForExpandedBodies = 0;
  return state;
}

auto SemanticVisitor::Impl::restoreBodyLocalState(BodyLocalState state)
    -> void {
  scopes = std::move(state.scopes);
  typeParameterScopes = std::move(state.typeParameterScopes);
  valueParameterScopes = std::move(state.valueParameterScopes);
  typePackScopes = std::move(state.typePackScopes);
  requirementScopes = std::move(state.requirementScopes);
  currentNamespace = std::move(state.currentNamespace);
  currentSourceUnit = state.currentSourceUnit;
  currentClass = state.currentClass;
  currentFunctionDeclaration = state.currentFunctionDeclaration;
  currentConstructorDeclaration = state.currentConstructorDeclaration;
  analyzingFieldInitializer = state.analyzingFieldInitializer;
  analyzingConstructorInitializer = state.analyzingConstructorInitializer;
  analyzingDefaultArgument = state.analyzingDefaultArgument;
  analyzingDependentConstantCondition =
      state.analyzingDependentConstantCondition;
  constantConditionGenericDependency = state.constantConditionGenericDependency;
  currentDefaultArgumentRoot = state.currentDefaultArgumentRoot;
  currentDefaultParameterNames = std::move(state.currentDefaultParameterNames);
  analyzingCallCallee = state.analyzingCallCallee;
  currentStaticMemberFunction = state.currentStaticMemberFunction;
  allowPackTypeReference = state.allowPackTypeReference;
  allowProceduralSyntaxType = state.allowProceduralSyntaxType;
  loanFlow = std::move(state.loanFlow);
  bodyFlow = std::move(state.bodyFlow);
  requestSession.fullExpressionStates = std::move(state.fullExpressionStates);
  valueControlFlow = std::move(state.valueControlFlow);
  contextualInitializerType = state.contextualInitializerType;
  contextualInitializerExpression = state.contextualInitializerExpression;
  contextualReturnValue = state.contextualReturnValue;
  requestSession.trackAssertionDiagnostics = state.trackAssertionDiagnostics;
  contextualOperatorIntegerType = state.contextualOperatorIntegerType;
  contextualCallableResult = state.contextualCallableResult;
  contextualResultUse = state.contextualResultUse;
  currentReceiverMutability = state.currentReceiverMutability;
  suppressedProjectedPlaceReads =
      std::move(state.suppressedProjectedPlaceReads);
  constructorDepth = state.constructorDepth;
  destructorDepth = state.destructorDepth;
  functionDepth = state.functionDepth;
  loopDepth = state.loopDepth;
  switchDepth = state.switchDepth;
  lambdaDepth = state.lambdaDepth;
  lambdaUncapturedLocals = std::move(state.lambdaUncapturedLocals);
  structuredBindingElements = std::move(state.structuredBindingElements);
  currentType = state.currentType;
  currentReturnType = state.currentReturnType;
  currentLambdaReturn = std::move(state.currentLambdaReturn);
  currentProgramEffectOwner = state.currentProgramEffectOwner;
  valueFlow.rawPointerLoops = std::move(state.rawPointerLoops);
  restoreRawProgramStorage(std::move(state.rawProgramStorage));
  measureTopLevelStatements = state.measureTopLevelStatements;
  onDemandBodyAnalysis = state.onDemandBodyAnalysis;
  macroExpansionDepth = state.macroExpansionDepth;
  macroExpandedBodies = state.macroExpandedBodies;
  macroOutermostInvocation = std::move(state.macroOutermostInvocation);
  macroLimitReported = state.macroLimitReported;
  macroActiveBodies = std::move(state.macroActiveBodies);
  proceduralActive = std::move(state.proceduralActive);
  proceduralWork = std::move(state.proceduralWork);
  proceduralSyntaxBudget = std::move(state.proceduralSyntaxBudget);
  constexprForFrames = std::move(state.constexprForFrames);
  constexprForExpandedBodies = state.constexprForExpandedBodies;
}

// A caller may need a fact that only the callee's body analysis produces
// (today: whether the body returns a moved parameter, which decides what a
// by-value borrow-carrier result borrows from). Lexical order used to decide
// whether that fact existed yet. Instead the consumer asks for the body:
//
// - a trusted body the lexical pass deferred is analysed now, in its own
//   declaration context and under its own lexical order, so it sees exactly
//   the globals and constexpr definitions that precede it;
// - a declaration the lexical pass has not reached yet is reached now: the
//   caller's body-local state is set aside, the top-level walk advances
//   through every intervening declaration exactly once, in order, analyses
//   the requested declaration in its own position, and the caller resumes.
//
// Recursion (the body is in progress), concrete-instance reanalysis, the
// registration phase, demands from outside a function body, and declarations
// the walk cannot reach (inactive branches, local functions) leave the fact
// unavailable, exactly as before.
auto SemanticVisitor::Impl::ensureBodyAnalyzed(const FunctionInfo &function)
    -> void {
  const FunctionDecl *declaration = function.bodyDeclaration();
  if (declaration != nullptr && boundPackageBody(*declaration))
    return;
  // While an attempt that can resolve needs is open, a worker sharing the
  // context never completes a pending body privately: it records the need,
  // and the attempt's owner completes the body and repeats the attempt.
  if (const auto &context = requestSession.bodyContext;
      context != nullptr && !context->ownedBy(this) &&
      context->resolvingAttemptOpen() && context->pending(declaration)) {
    context->need(*declaration);
    return;
  }
  if (!bodyPhaseActive || instanceAnalysisActive || declaration == nullptr ||
      declaration->body() == nullptr || analyzedBodies.contains(declaration) ||
      bodiesInProgress.contains(declaration)) {
    return;
  }
  const auto deferred = deferredBodyIndex.find(declaration);
  if (deferred != deferredBodyIndex.end()) {
    const auto body = deferredBodies.at(deferred->second);
    BodyLocalState enclosing = captureBodyLocalState();
    const std::size_t enclosingOrder = currentDeclarationOrder;
    enterDeclarationContext(body.namespaceScope, body.sourceUnit, body.owner);
    const FunctionInfo *info = semanticModel.findFunction(*declaration);
    beginTypeParameterScope(definitionOwnerParametersFor(*declaration));
    beginTypeParameterScope(genericParametersFor(*declaration));
    if (beginRequirementScope(info)) {
      currentDeclarationOrder = body.declarationOrder;
      analyzeFunctionBody(*declaration, info, body.declarationErrors,
                          body.constexprDeclarationValid);
    }
    endRequirementScope();
    endTypeParameterScope();
    endTypeParameterScope();
    exitDeclarationContext(body.owner);
    restoreBodyLocalState(std::move(enclosing));
    currentDeclarationOrder = enclosingOrder;
    return;
  }
  // A private macro and its compile-time helpers can be needed by an
  // initializer. Complete only the selected dependency, with no authority
  // to drive the enclosing lexical pass across runtime declarations.
  if (onDemandBodyAnalysis || declaration->isProceduralMacro()) {
    if (function.ownerClass ||
        visitedFunctionDeclarations.contains(declaration) ||
        !lexicallyReachableFunctions ||
        !lexicallyReachableFunctions->contains(declaration) ||
        !(declaration->isConstexpr() || declaration->isProceduralMacro()))
      return;
    if (bodiesInProgress.size() >= stagedNestingLimit) {
      diagnostics.push_back(makeDiagnostic(
          DiagnosticId::MacroExpansion, declaration->name(),
          {"Procedural definition dependency nesting limit exceeded."}));
      return;
    }
    auto enclosing = captureBodyLocalState();
    onDemandBodyAnalysis = true;
    enterDeclarationContext(function.namespaceScope, function.sourceUnit,
                            std::nullopt);
    visitFunctionDecl(*declaration);
    exitDeclarationContext(std::nullopt);
    restoreBodyLocalState(std::move(enclosing));
    // The lexical pass will still assign this declaration its actual order
    // before skipping its already checked body. A demand must not make a
    // forward constexpr call legal in an unrelated initializer.
    declarationOrders.erase(declaration);
    return;
  }
  if (visitedFunctionDeclarations.contains(declaration) ||
      !lexicallyReachableFunctions ||
      !lexicallyReachableFunctions->contains(declaration) ||
      !lexicalAdvanceAllowed()) {
    return;
  }
  advanceTo(*declaration);
  // The walk may have deferred the body it reached; analyse it now.
  if (!analyzedBodies.contains(declaration)) {
    ensureBodyAnalyzed(function);
  }
}

auto SemanticVisitor::Impl::advanceTo(const FunctionDecl &declaration) -> void {
  BodyLocalState enclosing = captureBodyLocalState();
  const std::size_t enclosingOrder = currentDeclarationOrder;
  const std::size_t diagnosticsBefore = diagnostics.size();
  const bool replaying = std::exchange(requestSession.replaying, false);
  auto askers = std::exchange(requestSession.askers, {});
  rebuildLexicalEnvironment();
  advanceLexicalPass(&declaration);
  requestSession.askers = std::move(askers);
  requestSession.replaying = replaying;
  restoreBodyLocalState(std::move(enclosing));
  currentDeclarationOrder = enclosingOrder;
  if (!heldDiagnostics.empty() && diagnostics.size() > diagnosticsBefore) {
    // Keep the demanding leaf's diagnostics first; the advanced
    // declarations' diagnostics follow it once it completes.
    std::vector<Diagnostic> &held = heldDiagnostics.back();
    held.insert(
        held.end(),
        std::make_move_iterator(diagnostics.begin() +
                                static_cast<std::ptrdiff_t>(diagnosticsBefore)),
        std::make_move_iterator(diagnostics.end()));
    diagnostics.erase(diagnostics.begin() +
                          static_cast<std::ptrdiff_t>(diagnosticsBefore),
                      diagnostics.end());
  }
}

// ---- The order of checks --------------------------------------------------
//
// A body that asks for what another does, before the walk has reached that
// one, moves the walk on to it. So the check of a body can read of another that
// is not finished, and which bodies do depends on what all of them ask for. An
// edited build leaves most bodies alone. In their place it asks for what the
// last build's checks of them did, in the same order. That takes its walk where
// a whole build's goes, and shows which of the bodies that it left alone would
// now read another unfinished, or no longer would.

// Whether a whole build leaves the body until something asks for it, or takes
// what it does from the package's own build.
auto SemanticVisitor::Impl::ofPackage(const FunctionDecl &body) const -> bool {
  const auto *unit =
      std::as_const(*sourceGraph)
          .findUnit(sourceGraph->sourceUnitForPath(body.name().source.text()));
  return unit && (unit->verifiedPackageBodies ||
                  sourceGraph->isCompilerTrusted(unit->id));
}

auto SemanticVisitor::Impl::unfinished(const FunctionDecl &body) const -> bool {
  if (!bodiesInProgress.contains(&body))
    return false;
  // Otherwise a caller takes nothing from the body itself.
  const auto *function = semanticModel.findFunction(body);
  return function == nullptr ||
         std::ranges::any_of(function->parameterTypes,
                             [&](const auto &type) {
                               return type.kind ==
                                          SemanticType::TypeParameter ||
                                      type == function->returnType;
                             }) ||
         !directTextFieldSymbols(function->returnType, true).empty();
}

auto SemanticVisitor::Impl::askForBody(const FunctionDecl *body) -> void {
  const auto &context = requestSession.bodyContext;
  if (toolingOccurrences || requestSession.askers.empty() || body == nullptr ||
      body->body() == nullptr || !bodyPhaseActive || instanceAnalysisActive ||
      onDemandBodyAnalysis || body->name().generated ||
      body->name().expansion != 0 || (context && !context->ownedBy(this)))
    return;
  const auto known = [&](const Token *asker) {
    return requestSession.asks[asker].known.contains(body);
  };
  if (std::ranges::all_of(requestSession.askers, known) ||
      (!lexicalAdvanceAllowed() && !deferredBodyIndex.contains(body)))
    return;
  const bool open = unfinished(*body);
  for (const auto *asker : requestSession.askers) {
    auto &asks = requestSession.asks[asker];
    if (asks.known.insert(body).second)
      asks.order.emplace_back(body, open);
  }
}

auto SemanticVisitor::Impl::recordedAsks(const Token &name) const
    -> const std::vector<BodyAsk> * {
  if (!readsRecords || !sourceGraph || !sourceGraph->recordedEntries())
    return nullptr;
  const auto &rows = sourceGraph->recordedEntries()->asks;
  const auto row = rows.find({std::string(name.source.text()), name.position});
  return row == rows.end() ? nullptr : &row->second;
}

auto SemanticVisitor::Impl::functionAt(const BodyPlace &place)
    -> const FunctionDecl * {
  auto &functions = requestSession.functionsByPlace;
  if (functions.empty() && lexicallyReachableFunctions)
    for (const auto *function : *lexicallyReachableFunctions)
      if (const auto &name = function->name();
          !name.generated && name.expansion == 0)
        functions.emplace(
            BodyPlace(std::string(name.source.text()), name.position),
            function);
  const auto found = functions.find(place);
  return found == functions.end() ? nullptr : found->second;
}

auto SemanticVisitor::Impl::reachRecorded(const FunctionDecl &body) -> void {
  const auto &context = requestSession.bodyContext;
  if (!bodyPhaseActive || instanceAnalysisActive || onDemandBodyAnalysis ||
      (context && !context->ownedBy(this)) ||
      bodiesInProgress.contains(&body) ||
      requestSession.replayedBodies.contains(&body) ||
      (ofPackage(body) && boundPackageBody(body)))
    return;
  if (!visitedFunctionDeclarations.contains(&body)) {
    if (!lexicallyReachableFunctions ||
        !lexicallyReachableFunctions->contains(&body) ||
        !lexicalAdvanceAllowed())
      return;
    advanceTo(body);
  }
  if (!analyzedBodies.contains(&body))
    replayBody(body.name(), &body);
}

auto SemanticVisitor::Impl::replayBody(const Token &name,
                                       const FunctionDecl *function) -> void {
  if (!bodyPhaseActive || instanceAnalysisActive || onDemandBodyAnalysis ||
      (function && !requestSession.replayedBodies.insert(function).second))
    return;
  const auto *asks = recordedAsks(name);
  if (!asks)
    return;
  if (function)
    bodiesInProgress.insert(function);
  {
    const AskerScope asking{requestSession, name};
    requestSession.replaying = true;
    replayAsks(*asks);
  }
  if (function)
    bodiesInProgress.erase(function);
}

auto SemanticVisitor::Impl::replayAsks(const std::vector<BodyAsk> &asks)
    -> void {
  for (const auto &ask : asks) {
    const auto *body = functionAt(ask.body);
    if (body == nullptr)
      continue;
    askForBody(body);
    if (recordedBody(*body))
      reachRecorded(*body);
    else if (const auto *function = semanticModel.findFunction(*body))
      ensureBodyAnalyzed(*function);
  }
}

// Whether a lambda that asked for these would read the same of them here.
auto SemanticVisitor::Impl::sameOrder(const std::vector<BodyAsk> &asks)
    -> bool {
  return std::ranges::all_of(asks, [&](const auto &ask) {
    const auto *body = functionAt(ask.body);
    return body == nullptr ||
           std::ranges::find(asks, BodyAsk{ask.body, unfinished(*body)}) !=
               asks.end();
  });
}

auto SemanticVisitor::Impl::askedBy(const Token &asker) const
    -> std::vector<BodyAsk> {
  std::vector<BodyAsk> result;
  if (const auto asks = requestSession.asks.find(&asker);
      asks != requestSession.asks.end())
    for (const auto &[body, open] : asks->second.order)
      result.push_back(
          {{std::string(body->name().source.text()), body->name().position},
           open});
  return result;
}

auto SemanticVisitor::Impl::recordAsks() -> void {
  if (!sourceGraph)
    return;
  BodyAsks bodies;
  for (const auto &[asker, asks] : requestSession.asks) {
    const auto *unit =
        std::as_const(*sourceGraph)
            .findUnit(sourceGraph->sourceUnitForPath(asker->source.text()));
    // A package's own build records those of its bodies.
    if (asks.lambda || asker->generated || asker->expansion != 0 || !unit ||
        unit->prebuilt || !sourceGraph->isEditable(*unit))
      continue;
    bodies.emplace(
        BodyPlace(std::string(asker->source.text()), asker->position),
        askedBy(*asker));
  }
  semanticModel.recordBodyAsks(std::move(bodies));
}

// ---- The resumable lexical pass -------------------------------------------
//
// The body phase walks the program's declarations in source order, exactly as
// `analyze(program.declarations())` did, but keeps its position in explicit
// frames (the program list, each open namespace body, each open class member
// list, each active conditional branch) so that `ensureBodyAnalyzed` can
// advance the walk from inside a body and resume it afterwards. Frames hold
// no analysis state of their own: the declaration-level environment (program
// scope, namespace path, open class scopes, declaration-level loan flow) is
// rebuilt from the frames whenever they change under a paused leaf. Every
// declaration is processed exactly once, in source order.

auto SemanticVisitor::Impl::indexLexicallyReachableFunctions(
    const StmtList &declarations,
    std::unordered_set<const FunctionDecl *> &functions) const -> void {
  for (const StmtPtr &statement : declarations) {
    if (!statement) {
      continue;
    }
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      indexLexicallyReachableFunctions(space->declarations(), functions);
    } else if (const auto *conditional =
                   stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target)) {
        indexLexicallyReachableFunctions(*branch, functions);
      }
    } else if (const auto *classDecl = stmtAs<ClassDecl>(statement.get())) {
      indexLexicallyReachableFunctions(classDecl->members(), functions);
    } else if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
      functions.insert(function);
    }
  }
}

auto SemanticVisitor::Impl::runLexicalPass(const StmtList &declarations)
    -> void {
  lexicalFrames.clear();
  lexicalFrames.push_back({.statements = &declarations,
                           .region = loanFlow.nextRegion++,
                           .sourceUnit = currentSourceUnit});
  ++lexicalFrameVersion;
  lexicalLoanFlow = loanFlow;
  lexicalBodyFlow = bodyFlow;
  advanceLexicalPass(nullptr);
  loanFlow = lexicalLoanFlow;
  bodyFlow = lexicalBodyFlow;
}

auto SemanticVisitor::Impl::rebuildLexicalEnvironment() -> void {
  scopes.clear();
  typeParameterScopes.clear();
  valueParameterScopes.clear();
  typePackScopes.clear();
  requirementScopes.clear();
  currentNamespace.clear();
  currentClass.reset();
  currentSourceUnit = 0;
  loanFlow = lexicalLoanFlow;
  bodyFlow = lexicalBodyFlow;
  beginScope();
  ClassId innermostClass = 0;
  for (const auto &frame : lexicalFrames) {
    if (frame.owner != nullptr)
      innermostClass = frame.ownerId;
  }
  for (const RequestSessionState::LexicalFrame &frame : lexicalFrames) {
    currentSourceUnit = frame.sourceUnit;
    if (frame.space != nullptr) {
      currentNamespace.emplace_back(frame.space->name().lexeme);
    }
    if (frame.owner != nullptr) {
      const ClassInfo &info = classInfo(frame.ownerId);
      currentClass = frame.ownerId;
      currentNamespace = info.namespaceScope;
      beginTypeParameterScope(info.genericParameters);
      beginScope();
      for (const auto &[name, member] : info.members) {
        if (frame.ownerId != innermostClass && !member.symbol.staticMember)
          continue;
        scopes.back().emplace(name, member.symbol);
      }
    }
  }
}

auto SemanticVisitor::Impl::enterLexicalNamespace(const NamespaceDecl &space,
                                                  SourceUnitId unit) -> void {
  currentSourceUnit = unit;
  const SymbolId symbol =
      recordToolingSymbol(space.name(), SymbolKind::Namespace,
                          qualifiedName(currentNamespace, space.name().lexeme),
                          SemanticType::Unknown);
  attachDeclarationDocumentation(symbol, space);
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(space.name()),
       .kind = SemanticOccurrenceKind::Symbol,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = space.name().lexeme});
  currentNamespace.emplace_back(space.name().lexeme);
  lexicalFrames.push_back({.statements = &space.declarations(),
                           .region = loanFlow.nextRegion++,
                           .space = &space,
                           .sourceUnit = unit});
  ++lexicalFrameVersion;
}

auto SemanticVisitor::Impl::enterLexicalClass(const ClassDecl &classDecl,
                                              SourceUnitId unit) -> bool {
  const auto registered = classDeclIds.find(&classDecl);
  if (registered == classDeclIds.end()) {
    return false;
  }
  const DeclarationOrderScope declarationOrder{*this, classDecl};
  currentSourceUnit = unit;
  currentClass = registered->second;
  const ClassInfo &info = classInfo(*currentClass);
  const SemanticType type = openClassType(info.id);
  beginClassBody(classDecl, info, type);
  lexicalFrames.push_back({.statements = &classDecl.members(),
                           .region = loanFlow.nextRegion++,
                           .owner = &classDecl,
                           .ownerId = info.id,
                           .sourceUnit = unit});
  ++lexicalFrameVersion;
  rebuildLexicalEnvironment();
  return true;
}

auto SemanticVisitor::Impl::exitLexicalFrame() -> void {
  const RequestSessionState::LexicalFrame frame = lexicalFrames.back();
  if (frame.owner != nullptr) {
    endClassBody(classInfo(frame.ownerId));
  }
  lexicalFrames.pop_back();
  ++lexicalFrameVersion;
  lexicalLoanFlow = loanFlow;
  lexicalBodyFlow = bodyFlow;
  rebuildLexicalEnvironment();
}

auto SemanticVisitor::Impl::processLexicalLeaf(const StmtPtr &statement,
                                               bool measure) -> void {
  const std::size_t version = lexicalFrameVersion;
  const std::size_t depth = lexicalFrames.size();
  const StmtList *list = lexicalFrames.back().statements;
  const std::size_t index = lexicalFrames.back().index;
  const auto start = measure ? std::chrono::steady_clock::now()
                             : std::chrono::steady_clock::time_point{};
  throwIfCancelled();
  measureTopLevelStatements = false;
  heldDiagnostics.emplace_back();
  // Includes demands from field and global initializers outside functions.
  std::optional<FunctionDemandScope> prefixDemands;
  const SourceUnitId leafUnit = statementSourceUnit(*statement);
  if (buildingPreamble && sourceGraph && leafUnit &&
      !sourceGraph->isCompilerTrusted(leafUnit))
    prefixDemands.emplace(semanticModel, &demandedFunctions);
  const std::size_t firstDiagnostic = diagnostics.size();
  analyze(statement);
  {
    std::vector<Diagnostic> held = std::move(heldDiagnostics.back());
    heldDiagnostics.pop_back();
    diagnostics.insert(diagnostics.end(), std::make_move_iterator(held.begin()),
                       std::make_move_iterator(held.end()));
  }
  if (entryDiagnosticObserver && heldDiagnostics.empty() && sourceGraph &&
      leafUnit == sourceGraph->entryUnit() &&
      diagnostics.size() > firstDiagnostic && unmetBodyDemandList().empty() &&
      unmetConstructorDemandList().empty()) {
    // The analysis goes on, so its omitted refusals stay undecided.
    std::vector<Diagnostic> reported;
    std::copy_if(diagnostics.begin() +
                     static_cast<std::ptrdiff_t>(firstDiagnostic),
                 diagnostics.end(), std::back_inserter(reported),
                 std::not_fn(std::mem_fn(&Diagnostic::omittedRefusal)));
    if (!reported.empty())
      (*entryDiagnosticObserver)(reported);
  }
  measureTopLevelStatements = measure;
  if (measure && workMetrics != nullptr) {
    const std::size_t elapsed = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
    const SourceUnitId unit = statementSourceUnit(*statement);
    if (sourceGraph != nullptr && sourceGraph->isCompilerTrusted(unit)) {
      workMetrics->semanticTrustedBodyMicroseconds += elapsed;
    } else {
      workMetrics->semanticApplicationBodyMicroseconds += elapsed;
    }
  }
  const bool advanced = lexicalFrameVersion != version ||
                        lexicalFrames.size() != depth ||
                        lexicalFrames.back().statements != list ||
                        lexicalFrames.back().index != index;
  if (advanced) {
    // A demand advanced the walk while this leaf ran. The walk's own state
    // (frames, declaration-level loan flow, reachability) is already current;
    // only the environment this leaf ran in must be rebuilt from it.
    rebuildLexicalEnvironment();
    return;
  }
  lexicalLoanFlow = loanFlow;
  lexicalBodyFlow = bodyFlow;
}

auto SemanticVisitor::Impl::advanceLexicalPass(const FunctionDecl *until)
    -> void {
  while (!lexicalFrames.empty()) {
    if (until != nullptr && visitedFunctionDeclarations.contains(until)) {
      return;
    }
    RequestSessionState::LexicalFrame &frame = lexicalFrames.back();
    if (frame.index >= frame.statements->size()) {
      exitLexicalFrame();
      continue;
    }
    const StmtPtr &statement = (*frame.statements)[frame.index++];
    if (!statement) {
      continue;
    }
    loanFlow.currentRegion = frame.region;
    loanFlow.currentOrder = frame.index;
    loanFlow.currentStatement = statement.get();
    // Declarations are not a statement sequence: a never-returning global
    // initializer ends program initialization, but it does not make a later
    // declaration an unreachable statement (GTI-S2095 is for body statements).
    const SourceUnitId statementUnit = statementSourceUnit(*statement);
    const SourceUnitId unit =
        statementUnit != 0 ? statementUnit : frame.sourceUnit;
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
      enterLexicalNamespace(*space, unit);
      continue;
    }
    if (const auto *conditional = stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target)) {
        lexicalFrames.push_back({.statements = branch,
                                 .region = loanFlow.nextRegion++,
                                 .sourceUnit = unit});
        ++lexicalFrameVersion;
      }
      continue;
    }
    if (const auto *classDecl = stmtAs<ClassDecl>(statement.get())) {
      (void)enterLexicalClass(*classDecl, unit);
      continue;
    }
    processLexicalLeaf(statement, measureTopLevelStatements);
  }
}

// Complete deferral drains in reverse order; reachable deferral drains only
// the transitive demand set. Each
// body is analysed exactly as in place: its namespace, source unit, owning
// class scope with members, generic parameters and requirement scope are
// re-established around the shared body half.
auto SemanticVisitor::Impl::analyzeDeferredBodies() -> void {
  if (deferredBodies.empty()) {
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  if (trustedBodies == TrustedBodyAnalysis::Deferred) {
    for (std::size_t index = deferredBodies.size(); index > 0; --index)
      analyzeDeferredBody(deferredBodies[index - 1]);
  } else {
    drainDemandedDeferredBodies();
  }
  if (workMetrics != nullptr) {
    workMetrics->semanticTrustedBodyMicroseconds += static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
    workMetrics->semanticDeferredBodies += deferredBodies.size();
    workMetrics->semanticAnalyzedDeferredBodies += std::count_if(
        deferredBodies.begin(), deferredBodies.end(), [&](const auto &body) {
          return analyzedBodies.contains(body.declaration);
        });
  }
}

auto SemanticVisitor::Impl::analyzeDeferredBody(
    const RequestSessionState::DeferredBody body) -> void {
  if (analyzedBodies.contains(body.declaration) ||
      boundPackageBody(*body.declaration) || recordedBody(*body.declaration)) {
    return; // Analysed on demand by a caller meanwhile, or bound natively.
  }
  const std::vector<std::string> enclosingNamespace = currentNamespace;
  const SourceUnitId enclosingUnit = currentSourceUnit;
  const std::optional<ClassId> enclosingClass = currentClass;
  enterDeclarationContext(body.namespaceScope, body.sourceUnit, body.owner);
  const FunctionInfo *functionInfo =
      semanticModel.findFunction(*body.declaration);
  beginTypeParameterScope(definitionOwnerParametersFor(*body.declaration));
  beginTypeParameterScope(genericParametersFor(*body.declaration));
  const bool requirementsValid = beginRequirementScope(functionInfo);
  if (requirementsValid) {
    const std::size_t enclosingOrder = currentDeclarationOrder;
    currentDeclarationOrder = body.declarationOrder;
    analyzeFunctionBody(*body.declaration, functionInfo, body.declarationErrors,
                        body.constexprDeclarationValid);
    currentDeclarationOrder = enclosingOrder;
  }
  endRequirementScope();
  endTypeParameterScope();
  endTypeParameterScope();
  exitDeclarationContext(body.owner);
  currentNamespace = enclosingNamespace;
  currentSourceUnit = enclosingUnit;
  currentClass = enclosingClass;
}

// Conservative fixed point: selected callees, callable values and other
// consulted records can demand further bodies. Every body runs at most once
// and retains its original lexical visibility and safety checks.
auto SemanticVisitor::Impl::drainDemandedDeferredBodies() -> void {
  std::unordered_set<const FunctionDecl *> processed;
  bool progress = true;
  while (progress) {
    progress = false;
    for (std::size_t index = 0; index < deferredBodies.size(); ++index) {
      const auto body = deferredBodies[index];
      if (!demandedFunctions.contains(body.function) ||
          body.declaration->isProceduralMacro() ||
          !processed.insert(body.declaration).second)
        continue;
      progress = true;
      analyzeDeferredBody(body);
    }
  }
}

auto SemanticVisitor::Impl::requireBody(const FunctionDecl *declaration)
    -> BodyReadiness {
  const auto &context = requestSession.bodyContext;
  if (context == nullptr)
    return BodyReadiness::Ready;
  switch (context->state(declaration)) {
  case BodyState::Analysed:
    return BodyReadiness::Ready;
  case BodyState::InProgress:
    // Recursion: the facts are unavailable exactly as for a body analysed in
    // place, and completing the body cannot change that for this caller, so
    // it is not a need.
    context->noteRequested(*declaration);
    return BodyReadiness::Unavailable;
  case BodyState::Deferred:
  case BodyState::HeldBack:
    break;
  }
  // The reader asked first, whatever the answer (checkBodyFactRead).
  context->noteRequested(*declaration);
  // The row carries the facts of a natively bound package definition.
  if (boundPackageBody(*declaration))
    return BodyReadiness::Ready;
  // A worker that analysed the body privately (outside any resolving
  // attempt; see ensureBodyAnalyzed) has its facts for its own use.
  if (!context->ownedBy(this) && analyzedBodies.contains(declaration) &&
      !bodiesInProgress.contains(declaration))
    return BodyReadiness::Ready;
  if (context->ownedBy(this) && bodyPhaseActive && !instanceAnalysisActive) {
    resolveBody(declaration);
    if (context->state(declaration) == BodyState::Analysed)
      return BodyReadiness::Ready;
  }
  // Only a body whose facts a compile-time path consumes is a need here; an
  // ordinary deferred callee's facts reach concrete analysis through the
  // demanded-function record and late demand, which repeat the instance.
  if (declaration->isConstexpr() || declaration->isProceduralMacro())
    context->need(*declaration);
  return BodyReadiness::Unavailable;
}

auto SemanticVisitor::Impl::checkBodyFactRead(const FunctionDecl *body,
                                              FunctionId id,
                                              const char *site) const -> void {
  // GTI_COMPILER_VALIDATION is the one switch for compiler self-checks.
  if (!loweredProgramSealValidation())
    return;
  // Only a deferred body's facts are missing. A held-back preamble body was
  // analysed completely when the preamble was built, so its facts are final
  // here; reaching it only reports the diagnostics it held back.
  const auto &context = requestSession.bodyContext;
  if (context == nullptr || body == nullptr ||
      context->state(body) != BodyState::Deferred)
    return;
  if (context->requested(body) || boundPackageBody(*body) ||
      recordedBody(*body))
    return;
  // An instance analysis that consulted the function is repeated by late
  // demand once the body is complete (withLateDemand).
  if (instanceAnalysisActive && id != 0 &&
      (semanticModel.functionDemandRecorded(id) ||
       (instanceBaseModel != nullptr &&
        instanceBaseModel->functionDemandRecorded(id))))
    return;
  std::fprintf(stderr,
               "internal compiler error: %s reads a body-derived fact of "
               "'%s', whose body is deferred here and was not requested "
               "first\n",
               site, body->name().lexeme.c_str());
  std::abort();
}

auto SemanticVisitor::Impl::resolveBody(const FunctionDecl *declaration)
    -> void {
  const auto &context = requestSession.bodyContext;
  if (context == nullptr || !context->ownedBy(this))
    return;
  switch (context->state(declaration)) {
  case BodyState::Deferred:
    if (const FunctionInfo *function = semanticModel.findFunction(*declaration))
      ensureBodyAnalyzed(*function);
    return;
  case BodyState::HeldBack: {
    const FunctionDecl *const roots[] = {declaration};
    (void)reachPreambleBodies(roots, false);
    return;
  }
  case BodyState::Analysed:
  case BodyState::InProgress:
    return;
  }
}

auto SemanticVisitor::Impl::noteBodyNeed(const FunctionDecl *declaration)
    -> void {
  const auto &context = requestSession.bodyContext;
  if (declaration != nullptr && context != nullptr &&
      context->pending(declaration))
    context->need(*declaration);
}

auto SemanticVisitor::Impl::pendingConstexprDefinitions() const
    -> std::vector<const FunctionDecl *> {
  std::vector<const FunctionDecl *> pending;
  if (const auto &context = requestSession.bodyContext;
      context != nullptr && context->anyUnfinished())
    for (const FunctionDecl *body : context->compileTimeBodies())
      if (context->state(body) != BodyState::Analysed &&
          !constexprDefinitionsAnalyzed.contains(body))
        pending.push_back(body);
  return pending;
}

auto SemanticVisitor::Impl::captureAttemptCheckpoint() const
    -> AttemptCheckpoint {
  AttemptCheckpoint checkpoint{
      .diagnostics = diagnostics.size(),
      .requirementQueryWork = requirementQueryWork,
      .requirementQueryCharged =
          requirementQueryWork ? *requirementQueryWork : 0,
      .nativeObjectLayout = semanticModel.nativeObjectLayoutMarked()};
  if (const auto &work = requestSession.constexprWork) {
    checkpoint.constexprSteps = work->steps;
    checkpoint.exhaustion = work->exhaustion;
  }
  return checkpoint;
}

auto SemanticVisitor::Impl::restoreAttemptCheckpoint(
    const AttemptCheckpoint &checkpoint) -> void {
  if (const auto &work = requestSession.constexprWork) {
    work->steps = checkpoint.constexprSteps;
    work->exhaustion = checkpoint.exhaustion;
  }
  requirementQueryWork = checkpoint.requirementQueryWork;
  if (requirementQueryWork)
    *requirementQueryWork = checkpoint.requirementQueryCharged;
  semanticModel.restoreNativeObjectLayoutMark(checkpoint.nativeObjectLayout);
  // A staging worker copied the model with the discarded mark. Only a build
  // that staged something in this attempt has one, so do not let it pass the
  // mark on to a later evaluation.
  if (!checkpoint.nativeObjectLayout && stagedWorker.impl &&
      stagedWorker.impl->semanticModel.nativeObjectLayoutMarked())
    stagedWorker = {};
}

auto SemanticVisitor::Impl::reapplyAttemptCharges(const AttemptCheckpoint &from,
                                                  const AttemptCheckpoint &to)
    -> void {
  if (const auto &work = requestSession.constexprWork) {
    work->steps += to.constexprSteps - from.constexprSteps;
    if (to.exhaustion)
      work->exhaustion = to.exhaustion;
  }
  if (to.requirementQueryWork) {
    if (requirementQueryWork == to.requirementQueryWork &&
        from.requirementQueryWork == to.requirementQueryWork)
      *requirementQueryWork +=
          to.requirementQueryCharged - from.requirementQueryCharged;
    else
      requirementQueryWork = to.requirementQueryWork;
  }
  if (to.nativeObjectLayout)
    semanticModel.requireNativeObjectLayout();
}

SemanticVisitor::Impl::BodyAttemptScope::BodyAttemptScope(
    BodyContext &context, BodyContext::AttemptNeeds &needs)
    : context(context), needs(needs) {
  context.openAttempt(needs);
}

SemanticVisitor::Impl::BodyAttemptScope::~BodyAttemptScope() {
  context.closeAttempt(needs);
}

auto SemanticVisitor::Impl::attemptOutstandingNeeds(
    const BodyContext &context, const BodyContext::AttemptNeeds &needs) const
    -> std::vector<const FunctionDecl *> {
  // Only explicit needs count: a body whose facts were read (requireBody) or
  // that a compile-time path would execute (noteBodyNeed). Looking a function
  // up, for example to consider it as a candidate, is not a need.
  std::vector<const FunctionDecl *> outstanding;
  for (const FunctionDecl *body : needs.needs)
    if (context.pending(body))
      outstanding.push_back(body);
  return context.inResolutionOrder(std::move(outstanding));
}

auto SemanticVisitor::Impl::pendingDeferredBody(
    const FunctionDecl *declaration) const -> bool {
  const bool pending = declaration != nullptr &&
                       deferredBodyIndex.contains(declaration) &&
                       !analyzedBodies.contains(declaration);
  checkBodyContextConsistency(declaration, pending);
  return pending;
}

auto SemanticVisitor::Impl::checkBodyContextConsistency(
    const FunctionDecl *declaration, bool pending) const -> void {
  // GTI_COMPILER_VALIDATION is the one switch for compiler self-checks.
  if (!loweredProgramSealValidation() || declaration == nullptr ||
      !ownsBodyContext() || !requestSession.bodyContext->tracked(declaration))
    return;
  const bool deferred =
      requestSession.bodyContext->state(declaration) == BodyState::Deferred;
  if (deferred == pending)
    return;
  std::fprintf(stderr,
               "internal compiler error: the body readiness table and the "
               "deferred-body records disagree about '%s' (table %s, records "
               "%s)\n",
               declaration->name().lexeme.c_str(),
               deferred ? "deferred" : "not deferred",
               pending ? "pending" : "not pending");
  std::abort();
}

auto SemanticVisitor::Impl::finalizesFunction(
    const FunctionInfo &function) const -> bool {
  if (lateFinalization != nullptr)
    return function.bodyDeclaration() != nullptr &&
           lateFinalization->functions->contains(function.bodyDeclaration());
  // A pending body has no analysed facts yet. Inferring its callable
  // contracts from the bare declaration would pre-empt the ones its body
  // establishes if a late demand analyses it; no analysed body calls it.
  return !pendingDeferredBody(function.bodyDeclaration());
}

// A record that states a pending body's facts leaves its by-value parameters
// to the declaration, as the build that checked the body did. One that states
// what the body does with a callable states them all.
auto SemanticVisitor::Impl::infersOwnedCallables(
    const FunctionInfo &function) const -> bool {
  if (finalizesFunction(function))
    return true;
  const auto *row = lateFinalization == nullptr
                        ? recordedBody(*function.bodyDeclaration())
                        : nullptr;
  return row && row->callables.empty();
}

auto SemanticVisitor::Impl::finalizesCall(const Call *call) const -> bool {
  return lateFinalization == nullptr || lateFinalization->calls->contains(call);
}

// Late demand. The request is complete: the lexical pass, the reachable
// drain and request finalization have run, and concrete discovery is reading
// the model. A late batch is equivalent to the drain having analysed the
// bodies when:
// - each body is pending (deferred, never analysed) and its facts were
//   consumed by nothing already kept: no analysed body calls it (it would
//   have been demanded), callers' concrete instances re-run after the batch
//   (withLateDemand), and finalization skipped pending bodies;
// - the batch adds no error (invalid primary analysis never reaches HIR);
// - an initializer whose program-effect closure visited one of the bodies is
//   still valid with what the body does;
// - identities stay disjoint from existing instance deltas.
// Raw-pointer audits keep complete analysis. A condition that fails before
// analysing refuses (the caller records an ordinary semantic request); one
// that fails afterwards marks the request failed, and the frontend repeats
// the analysis with every late body required.
auto SemanticVisitor::Impl::analyzeLateDemand(
    std::span<const FunctionDecl *const> roots) -> bool {
  if (!lateDemandReady || lateDemandFailed || bodyPhaseActive ||
      instanceAnalysisActive || rawAuditEnabled() || hadError())
    return false;
  // A preamble body is analysed already; reaching it reports what it held
  // back. An error among that is exactly what a fresh late analysis would
  // have found, so the request fails the same way and the repeated analysis
  // reports it in the pass.
  if (adoptedPreamble != nullptr && reachPreambleBodies(roots, false)) {
    lateDemandFailed = true;
    for (const FunctionDecl *root : roots)
      if (root != nullptr && requestSession.preambleBodies.contains(root))
        lateDemandedBodies.push_back(root);
    return false;
  }
  std::vector<const FunctionDecl *> pending;
  for (const FunctionDecl *root : roots)
    if (pendingDeferredBody(root)) {
      pending.push_back(root);
      lateDemandRoots.insert(root);
    }
  if (pending.empty())
    return std::all_of(
        roots.begin(), roots.end(), [&](const FunctionDecl *root) {
          return root != nullptr && analyzedBodies.contains(root);
        });
  if (instanceSymbolCeiling > semanticModel.database().symbolIdentityCeiling())
    semanticModel.reserveSymbolIdentities(instanceSymbolCeiling);
  nextLambdaId = std::max(nextLambdaId, instanceLambdaCeiling);
  const LambdaId firstLambda = nextLambdaId;

  const auto start = std::chrono::steady_clock::now();
  const std::size_t diagnosticStart = diagnostics.size();
  std::unordered_set<const Call *> calls;
  std::vector<const FunctionDecl *> analyzed;
  LateFinalizationScope scope{
      .calls = &calls,
      .forwardings = semanticModel.pendingCallableForwardings.size(),
      .cThreadCallUses = requestSession.cThreadCallUses.size(),
      .unsafeBlockCandidates = requestSession.unsafeBlockCandidates.size(),
      .mutableLocalCandidates = requestSession.mutableLocalCandidates.size(),
      .genericDefaultConstantUses = genericDefaultConstantUses.size(),
      .occurrenceCounts = semanticModel.occurrenceCounts()};
  const std::size_t localStatics = requestSession.localStaticSteps.size();
  const std::size_t threadLocals = requestSession.threadLocalSteps.size();
  auto *const enclosingJournal = semanticModel.setCallJournal(&calls);
  lateAnalyzedBodies = &analyzed;
  bodyPhaseActive = true;
  // The last concrete instance's arguments must not reach an open body.
  instanceTypeSubstitution.clear();
  instanceValueSubstitution.clear();
  rebuildLexicalEnvironment();
  {
    const FunctionDemandScope demandScope(semanticModel, &demandedFunctions);
    for (const FunctionDecl *declaration : pending)
      if (const FunctionInfo *function =
              semanticModel.findFunction(*declaration))
        demandedFunctions.insert(function->id);
    drainDemandedDeferredBodies();
  }
  endScope();
  bodyPhaseActive = false;
  lateAnalyzedBodies = nullptr;
  semanticModel.setCallJournal(enclosingJournal);

  const std::unordered_set<const FunctionDecl *> functions(analyzed.begin(),
                                                           analyzed.end());
  scope.functions = &functions;
  scope.firstLambda = firstLambda;
  for (const auto &[unit, count] : semanticModel.occurrenceCounts()) {
    const auto before = scope.occurrenceCounts.find(unit);
    if (before == scope.occurrenceCounts.end() || before->second != count)
      scope.units.insert(unit);
  }
  bool equivalent = std::all_of(
      pending.begin(), pending.end(),
      [&](const FunctionDecl *root) { return functions.contains(root); });
  bool initializerRuns = false;
  for (const FunctionDecl *declaration : analyzed) {
    const FunctionInfo *function = semanticModel.findFunction(*declaration);
    if (function != nullptr)
      scope.functionIds.insert(function->id);
    if (function != nullptr &&
        initializerEffectOwners.contains(
            {.kind = ProgramEffectOwnerKind::Function, .id = function->id}))
      initializerRuns = true;
  }
  // The plan of what runs before main, or on a thread's first use, is made.
  if (requestSession.localStaticSteps.size() != localStatics ||
      requestSession.threadLocalSteps.size() != threadLocals)
    equivalent = false;
  finalizeLateDemand(scope);
  // What the bodies do was not known when the initializers that reach them were
  // validated.
  if (initializerRuns) {
    const auto needs = initializerBodyNeeds.size();
    validateProgramInitializationEffects(
        semanticModel.programInitializationPlan());
    if (initializerBodyNeeds.size() != needs)
      equivalent = false;
  }
  settleOmittedRefusals();
  if (hasErrorDiagnostics(std::span(diagnostics).subspan(diagnosticStart)))
    equivalent = false;
  lateDemandedBodies.insert(lateDemandedBodies.end(), analyzed.begin(),
                            analyzed.end());
  if (!equivalent) {
    // Concrete discovery must not lower these bodies from this model; the
    // repeated analysis analyses them in the pass instead.
    lateDemandFailed = true;
    for (const FunctionDecl *declaration : analyzed)
      semanticModel.forgetAnalyzedFunctionBody(*declaration);
  }
  if (workMetrics != nullptr) {
    const auto elapsed = static_cast<std::size_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
    workMetrics->semanticLateDemandMicroseconds += elapsed;
    workMetrics->semanticTrustedBodyMicroseconds += elapsed;
    workMetrics->semanticLateDemandBodies += analyzed.size();
    workMetrics->semanticAnalyzedDeferredBodies += std::count_if(
        analyzed.begin(), analyzed.end(), [&](const FunctionDecl *body) {
          return deferredBodyIndex.contains(body);
        });
  }
  return equivalent;
}

// Request finalization restricted to one late batch: the declaration-fact
// passes and diagnostics cover only the bodies the batch analysed and the
// calls, forwardings and candidates it recorded; idempotent whole-model
// passes simply run again. Pass order is the order of check().
auto SemanticVisitor::Impl::finalizeLateDemand(
    const LateFinalizationScope &scope) -> void {
  lateFinalization = &scope;
  recordGenericDefaultConstantUses();
  validateDefaultArgumentCycles();
  discoverOwnedCallableContracts();
  semanticModel.finalizeCallableForwardings();
  finalizeOwnerlessTextContracts();
  finalizeTextDependentValues();
  discoverOwnedCallableValueParameters();
  validateOnceCallableForwardings();
  validateOwnedCallableArguments();
  validateProvisionalCallableArguments();
  validateConfinedCallableContracts();
  validateConfinedCallableUses();
  semanticModel.finalizeCallableArguments(*scope.calls, scope.units);
  finalizeCThreadRequirements();
  finalizeDeferredProgramConstantSubstitutions(
      semanticModel.programInitializationPlan());
  semanticModel.finalizeOccurrences(scope.units);
  finalizeAdvisoryDiagnostics();
  catalog.assertUnchangedSinceSeal();
  lateFinalization = nullptr;
}

// C++17/C++20 init statements: `if (init; c)`, `switch (init; s)` and
// `for (init; binding : range)` mean exactly a block whose first statement is
// the init. Its names reach the condition and every branch, and its objects
// end with the whole statement.
auto SemanticVisitor::Impl::analyzeInitStatement(const StmtPtr &initializer,
                                                 bool constantBranch) -> void {
  if (constantBranch && !stmtAs<EmptyStmt>(initializer.get())) {
    const auto *variable = stmtAs<VariableDecl>(initializer.get());
    if ((variable == nullptr || !variable->constexprKeyword()) &&
        initializer->extent()) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2057", DiagnosticPhase::Semantics, *initializer->extent(),
          "The init statement of 'if constexpr' must declare a constexpr "
          "variable.");
      diagnostic.hints.emplace_back(
          "The branch is selected at compile time; declare the init variable "
          "'constexpr', or move a runtime init statement into a block around "
          "the 'if constexpr'.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
  analyze(initializer);
}

auto SemanticVisitor::Impl::visitIfStmt(const IfStmt &stmt) -> void {
  if (!stmt.initializer()) {
    analyzeIfStatement(stmt);
    return;
  }
  beginScope();
  analyzeInitStatement(stmt.initializer(), stmt.isConstexpr());
  analyzeIfStatement(stmt);
  endScope();
}

auto SemanticVisitor::Impl::analyzeIfStatement(const IfStmt &stmt) -> void {
  if (!stmt.isConstexpr()) {
    semanticModel.recordFullExpression(stmt, stmt.condition());
  }
  if (stmt.isConstexpr()) {
    const bool enclosingCondition = analyzingDependentConstantCondition;
    const bool enclosingDependency = constantConditionGenericDependency;
    analyzingDependentConstantCondition = true;
    constantConditionGenericDependency = false;
    const SemanticType conditionType =
        analyzeExpectedCallableResult(stmt.condition(), SemanticType::Bool);
    const bool dependent = constantConditionGenericDependency;
    analyzingDependentConstantCondition = enclosingCondition;
    constantConditionGenericDependency = enclosingDependency;
    requireBool(stmt.condition(), conditionType,
                expressionToken(stmt.condition()),
                "If constexpr condition must be bool.");
    if (conditionType != SemanticType::Bool) {
      return;
    }

    if (dependent && !instanceAnalysisActive) {
      semanticModel.recordConstexprBranch(stmt, std::nullopt);
      bodyFlow.deferredGenericFlow = true;
      requestSession.deferredFlowOwners.insert(currentProgramEffectOwner);
      return;
    }

    ConstexprInterpreter context = makeConstexprInterpreter();
    ConstexprEvaluation evaluated =
        evaluateConstexprExpression(stmt.condition(), context);
    const bool *selected =
        evaluated ? std::get_if<bool>(&*evaluated.value) : nullptr;
    if (selected == nullptr) {
      if (evaluated) {
        evaluated.failure = ConstantEvaluationFailure::InvalidOperands;
        evaluated.value.reset();
      }
      reportConstexprConditionFailure(stmt, evaluated);
      return;
    }

    semanticModel.recordConstexprBranch(stmt, *selected);
    // A successful concept test supplies exactly the same declaration facts
    // as its requires-clause application. Keep them confined to this arm.
    requirementScopes.push_back(
        *selected ? conceptConditionRequirements(*stmt.condition())
                  : std::vector<AppliedConceptRequirement>{});
    analyzeConditionalArm(*selected ? stmt.thenBranch() : stmt.elseBranch());
    requirementScopes.pop_back();
    return;
  }

  const SemanticType conditionType =
      analyzeExpectedCallableResult(stmt.condition(), SemanticType::Bool);
  requireBool(stmt.condition(), conditionType,
              expressionToken(stmt.condition()), "If condition must be bool.");
  const ScopeStack beforeBranches = scopes;
  const std::vector<ValueControlFlowContext> beforeValueControlFlow =
      valueControlFlow;

  ++loanFlow.conditionalArmDepth;
  analyzeConditionalArm(stmt.thenBranch());
  --loanFlow.conditionalArmDepth;
  const ScopeStack thenScopes = scopes;
  const FlowSummary thenFlow = summarizeFlow(stmt.thenBranch().get());
  const std::vector<ValueControlFlowContext> thenValueControlFlow =
      valueControlFlow;

  scopes = beforeBranches;
  valueControlFlow = beforeValueControlFlow;
  if (stmt.elseBranch()) {
    ++loanFlow.conditionalArmDepth;
    analyzeConditionalArm(stmt.elseBranch());
    --loanFlow.conditionalArmDepth;
  }
  const ScopeStack elseScopes = scopes;
  const FlowSummary elseFlow = summarizeFlow(stmt.elseBranch().get());
  const std::vector<ValueControlFlowContext> elseValueControlFlow =
      valueControlFlow;

  scopes = beforeBranches;
  mergeValueStates(
      beforeBranches, thenScopes, elseScopes,
      summarizeFlow(stmt.thenBranch().get(), nullptr, true).canFallThrough,
      summarizeFlow(stmt.elseBranch().get(), nullptr, true).canFallThrough);
  const ScopeStack loanScopes = scopes;
  ScopeStack moveScopes = beforeBranches;
  if (const std::optional<bool> condition = constantBoolean(stmt.condition())) {
    moveScopes = *condition ? thenScopes : elseScopes;
    valueControlFlow = *condition ? thenValueControlFlow : elseValueControlFlow;
  } else if (thenFlow.canFallThrough && elseFlow.canFallThrough) {
    moveScopes = mergedValueStates(beforeBranches, {thenScopes, elseScopes});
    valueControlFlow = mergedValueControlFlow(
        beforeValueControlFlow, thenValueControlFlow, elseValueControlFlow);
  } else if (thenFlow.canFallThrough) {
    moveScopes = thenScopes;
    valueControlFlow = mergedValueControlFlow(
        beforeValueControlFlow, thenValueControlFlow, elseValueControlFlow);
  } else if (elseFlow.canFallThrough) {
    moveScopes = elseScopes;
    valueControlFlow = mergedValueControlFlow(
        beforeValueControlFlow, thenValueControlFlow, elseValueControlFlow);
  } else {
    valueControlFlow = mergedValueControlFlow(
        beforeValueControlFlow, thenValueControlFlow, elseValueControlFlow);
  }
  scopes = loanScopes;
  applyMoveStates(moveScopes);
}

auto SemanticVisitor::Impl::visitLoopControlStmt(const LoopControlStmt &stmt)
    -> void {
  const bool isBreak = stmt.keyword().kind == TokenKind::BREAK;
  const bool valid = (isBreak && (loopDepth != 0 || switchDepth != 0)) ||
                     (!isBreak && loopDepth != 0);
  if (!valid) {
    report(stmt.keyword(),
           isBreak ? "'break' can only be used inside a loop or switch."
                   : "'continue' can only be used inside a loop.",
           "GTI-S2010");
    return;
  }
  if (isBreak) {
  }
  recordValueControlFlowExit(isBreak);
}

auto SemanticVisitor::Impl::visitMutableFieldGroupDecl(
    const MutableFieldGroupDecl &stmt) -> void {
  analyze(stmt.members());
}

auto SemanticVisitor::Impl::visitUsingDecl(const UsingDecl &stmt) -> void {
  const auto &target = stmt.target();
  const bool local = functionDepth != 0 || lambdaDepth != 0;
  std::optional<UsingBinding> localBinding;
  const UsingBinding *binding = nullptr;
  // A source-level declaration takes its own lexical order, so it sees
  // exactly the namespace variables declared before it. Inside a body the
  // enclosing declaration's order already applies.
  std::optional<DeclarationOrderScope> declarationOrder;
  if (!local)
    declarationOrder.emplace(*this, stmt);
  if (local) {
    localBinding = resolveUsingDeclaration(stmt, currentNamespace);
    if (localBinding)
      binding = &*localBinding;
  } else if (const auto found =
                 catalog.namespaceUsingDeclarations.find(currentSourceUnit);
             found != catalog.namespaceUsingDeclarations.end()) {
    for (const auto &entry : found->second) {
      if (entry.declaration == &stmt) {
        binding = &entry;
        break;
      }
    }
  }
  if (binding == nullptr)
    return;
  if (!stmt.opensNamespace() &&
      !visibleUsingMember(binding->targetNamespace +
                              "::" + target.last().lexeme,
                          target.last())) {
    report(target.last(), "Unknown or unavailable name in using declaration.",
           "GTI-S2001");
    return;
  }
  const auto key = binding->targetNamespace + "::" + target.last().lexeme;
  const bool namespaceTarget = stmt.opensNamespace() ||
                               namespaceIsVisible(key) ||
                               findNamespaceAlias(key) != nullptr;
  recordQualifiedPathUses(target, namespaceTarget);
  if (!namespaceTarget) {
    const auto record = [&](SymbolId id) {
      if (id != 0)
        semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                        .span = tokenSpan(target.last()),
                                        .kind = SemanticOccurrenceKind::Symbol,
                                        .symbol = id,
                                        .roles = OccurrenceRole::Reference,
                                        .name = target.last().lexeme});
    };
    if (const auto *symbol = resolveQualified(target)) {
      if (symbol->overloads.empty())
        record(symbol->toolingSymbol);
      else
        for (const auto &overload : symbol->overloads)
          if (overload.declaration)
            record(symbolForDeclaration(overload.declaration->name()));
    } else if (const auto alias =
                   resolveTypeAliasPath(target, currentNamespace)) {
      record(symbolForDeclaration(alias->declaration->name()));
    } else if (const auto enumeration =
                   resolveEnumPath(target, currentNamespace)) {
      record(symbolForDeclaration(enums[*enumeration - 1].name));
    } else if (const auto id = resolveConceptPath(target, currentNamespace)) {
      record(symbolForDeclaration(concepts[*id - 1].declaration->name()));
    }
  }
  if (localBinding) {
    auto &usingScopes = scopes.back().usingScopes;
    if (usingScopes.empty())
      usingScopes.emplace_back();
    usingScopes.back().push_back(std::move(*localBinding));
  }
}

auto SemanticVisitor::Impl::visitNamespaceAliasDecl(
    const NamespaceAliasDecl &stmt) -> void {
  if (compilerPrivatePathDenied(stmt.target())) {
    return;
  }
  recordQualifiedPathUses(stmt.target(), true);
  const SymbolId symbol =
      recordToolingSymbol(stmt.name(), SymbolKind::NamespaceAlias,
                          qualifiedName(currentNamespace, stmt.name().lexeme),
                          SemanticType::Unknown);
  attachDeclarationDocumentation(symbol, stmt);
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(stmt.name()),
       .kind = SemanticOccurrenceKind::Symbol,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = stmt.name().lexeme});
}

auto SemanticVisitor::Impl::visitNamespaceDecl(const NamespaceDecl &stmt)
    -> void {
  const SymbolId symbol =
      recordToolingSymbol(stmt.name(), SymbolKind::Namespace,
                          qualifiedName(currentNamespace, stmt.name().lexeme),
                          SemanticType::Unknown);
  attachDeclarationDocumentation(symbol, stmt);
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(stmt.name()),
       .kind = SemanticOccurrenceKind::Symbol,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = stmt.name().lexeme});
  currentNamespace.emplace_back(stmt.name().lexeme);
  analyze(stmt.declarations());
  currentNamespace.pop_back();
}

auto SemanticVisitor::Impl::visitReturnStmt(const ReturnStmt &stmt) -> void {
  semanticModel.recordFullExpression(stmt, stmt.value());
  if (analyzeMacroReturn(stmt))
    return;
  if (functionDepth == 0) {
    report(stmt.keyword(), "Cannot return from outside a function.");
    return;
  }
  if (constructorDepth > 0) {
    if (stmt.value()) {
      analyze(stmt.value());
    }
    report(stmt.keyword(), "Constructors cannot contain return statements.");
    return;
  }
  if (destructorDepth > 0) {
    if (stmt.value()) {
      analyze(stmt.value());
    }
    report(stmt.keyword(), "Destructors cannot contain return statements.",
           "GTI-S2021");
    return;
  }
  // Runs once the returned value has been analyzed and checked.
  struct WrittenReturnRegions {
    Impl &impl;
    const ReturnStmt &stmt;
    std::size_t before;
    ~WrittenReturnRegions() {
      if (impl.diagnostics.size() == before)
        impl.validateWrittenReturnRegions(stmt.value());
    }
  } writtenReturnRegions{*this, stmt, diagnostics.size()};
  if (lambdaDepth == 0 && currentFunctionDeclaration != nullptr && currentClass)
    validateReturnedFieldRegion(*currentFunctionDeclaration, *currentClass,
                                stmt.value());
  const bool infer = currentLambdaReturn &&
                     currentLambdaReturn->declaration->infersReturnType();
  // Bare returns participate even for default-constructible classes, for
  // which an explicitly typed return could construct the destination.
  if (infer && !stmt.value()) {
    if (currentReturnType == SemanticType::Unknown)
      currentReturnType = SemanticType::Void;
    else if (currentReturnType != SemanticType::Void)
      report(stmt.keyword(),
             "An inferred lambda cannot mix a bare return "
             "with a value result of type '" +
                 typeSpelling(currentReturnType) + "'.",
             "GTI-S2003");
    requireInitializedReceiver(stmt.keyword());
    return;
  }
  if (!infer && currentReturnType == SemanticType::Void) {
    if (stmt.value()) {
      const SemanticType valueType = analyze(stmt.value());
      if (valueType != SemanticType::Void &&
          valueType != SemanticType::Unknown) {
        report(stmt.keyword(), "Void function cannot return a value.");
      }
    }
    requireInitializedReceiver(stmt.keyword());
    return;
  }
  if (!stmt.value()) {
    if (containsOpenTypeParameter(currentReturnType)) {
      requireInitializedReceiver(stmt.keyword());
      return;
    }
    if (currentReturnType.kind == SemanticType::Class) {
      selectConstructorCallArguments(nullptr, &stmt, currentReturnType.classId,
                                     currentReturnType.arguments,
                                     currentReturnType.valueArguments, {},
                                     stmt.keyword(), false, true, nullptr);
      recordEmptyReturnRawResult(stmt);
      requireInitializedReceiver(stmt.keyword());
      return;
    }
    report(stmt.keyword(), "A value is required for this return type.");
    requireInitializedReceiver(stmt.keyword());
    return;
  }

  if (currentReturnType.kind == SemanticType::Reference) {
    if (currentReturnType.arguments.size() != 1) {
      analyze(stmt.value());
      requireInitializedReceiver(stmt.keyword());
      return;
    }
    const auto regionErrors = [&] {
      return std::count_if(diagnostics.begin(), diagnostics.end(),
                           [](const auto &diagnostic) {
                             return diagnostic.code == "GTI-S2127";
                           });
    };
    const auto regionErrorsBeforeValue = regionErrors();
    const SemanticType valueType =
        analyzeInitializer(stmt.value(), currentReturnType);
    if (currentReturnType.referenceAccess == AccessMode::Mutable) {
      recordMutableBindingUse(stmt.value());
    }
    forceProgramStorageBoundaryAccess(stmt.value());
    // A region error inside the returned expression (an argument that does
    // not outlive its parameter's written region) already reports the
    // supplier the returned call would name.
    const bool regionErrorFree = regionErrors() == regionErrorsBeforeValue;
    const auto lambdaScope = lambdaRegionScope();
    const bool regionValid =
        lambdaScope
            ? regionErrorFree &&
                  validateReturnedCallRegion(*lambdaScope, stmt.value())
            : lambdaDepth != 0 || currentFunctionDeclaration == nullptr ||
                  (regionErrorFree &&
                   validateReturnedCallRegion(*currentFunctionDeclaration,
                                              stmt.value()));
    validateReferenceReturn(currentReturnType, valueType, stmt.value(),
                            regionValid);
    if (lambdaDepth == 0 && currentFunctionDeclaration != nullptr &&
        currentClass)
      validateReturnedReceiverRegion(*currentFunctionDeclaration, *currentClass,
                                     stmt.value());
    noteReturnedFormalReference(*stmt.value());
    if (expressionNeverReturns(stmt.value().get()))
      return;
    // Snapshot scalar-reference origins at this return point, before arm
    // cleanup or a subsequent body demand changes its local loan state.
    // Selection already discharged the tag guard; a scalar result must not
    // inherit a carrier's conditional field layout as if it were its own.
    const auto *function = currentFunctionInfo();
    auto dependencies =
        function &&
                conditionalReferenceReturn(
                    currentReturnType, function->parameterTypes,
                    function->ownerClass ? openClassType(function->ownerClass)
                                         : SemanticType::Unknown)
            ? storedBorrowDependencies(stmt.value())
            : std::vector<SemanticLoanDependency>{};
    if (!dependencies.empty() &&
        std::all_of(dependencies.begin(), dependencies.end(),
                    [&](const auto &dependency) {
                      return dependency.place.valid() &&
                             dependency.designatedFields.empty() &&
                             dependency.conditions.empty() &&
                             (currentReturnType.referenceAccess ==
                                  AccessMode::ReadOnly ||
                              dependency.access == AccessMode::Mutable);
                    })) {
      for (auto &dependency : dependencies)
        dependency.access = currentReturnType.referenceAccess;
      semanticModel.recordBorrowDependencySet(
          *stmt.value(), {.dependencies = std::move(dependencies)});
    }
    recordRawResult(stmt.value());
    requireInitializedReceiver(stmt.keyword());
    return;
  }

  // A declared value return initializes its exact destination through the
  // same single implicit constructor/operator selection as a typed binding.
  // The selected call checks the source's copy/move and borrow obligations.
  const Expr *enclosingReturnValue = contextualReturnValue;
  contextualReturnValue = stmt.value().get();
  const auto beforeValue = diagnostics.size();
  // Analyze once, in the live body scope. An earlier return cannot select
  // a conversion, overload or integer width for a later expression.
  const SemanticType valueType =
      infer ? analyzeInitializer(stmt.value(), SemanticType::Unknown)
            : analyzeInitializer(stmt.value(), currentReturnType, false, true);
  contextualReturnValue = enclosingReturnValue;
  if (infer) {
    // A terminal expression never supplies a value to the caller.
    if (expressionNeverReturns(stmt.value().get()))
      return;
    if (valueType == SemanticType::Unknown) {
      // A call to another dependent lambda may not know its result yet.
      // Preserve that dependency instead of concluding this body is void.
      if (!instanceAnalysisActive && diagnostics.size() == beforeValue &&
          ((currentFunctionDeclaration &&
            !genericParametersFor(*currentFunctionDeclaration).empty()) ||
           (currentClass &&
            !classInfo(*currentClass).genericParameters.empty()))) {
        bodyFlow.deferredGenericFlow = true;
        requestSession.deferredFlowOwners.insert(currentProgramEffectOwner);
      }
      return;
    }
    if (valueType.kind == SemanticType::TypeName) {
      (void)reportTypeUsedAsValue(*stmt.value(), valueType);
      return;
    }
    // Reading a reference place already gives its referent's value type.
    // A fresh closure can supply its own result type. Only its environment
    // escapes, not the parameters and result in its callable signature.
    // Keep forwarding and aggregate transport on their checked boundaries.
    const Expr *result = stmt.value().get();
    while (const auto *group = exprAs<Grouping>(result))
      result = group->expression().get();
    const bool ownedClosure =
        valueType.kind == SemanticType::Lambda && valueType.hasLambdaShape() &&
        exprAs<Lambda>(result) && typeTraits(valueType).movable &&
        !mayCarryBorrow(valueType) &&
        !containsDisallowedCallableCaptureState(valueType);
    if (valueType.kind == SemanticType::Reference ||
        valueType == SemanticType::Function ||
        valueType.kind == SemanticType::TypePack ||
        (containsLambdaType(valueType) && !ownedClosure)) {
      report(stmt.keyword(),
             "Cannot infer a lambda value result of type '" +
                 typeSpelling(valueType) + "'.",
             "GTI-S2027");
      return;
    }
    if (currentReturnType == SemanticType::Unknown)
      currentReturnType = valueType;
    else if (currentReturnType != valueType &&
             !containsOpenTypeParameter(currentReturnType) &&
             !containsOpenTypeParameter(valueType)) {
      report(stmt.keyword(),
             "Inconsistent lambda return types '" +
                 typeSpelling(currentReturnType) + "' and '" +
                 typeSpelling(valueType) + "'.",
             "GTI-S2003");
      return;
    }
    if (valueType == SemanticType::Void)
      return;
  }
  noteDependentTextReturn(stmt.value());
  // The signature must publish a supplier for an expression-dependent
  // result even when this body is never instantiated. Local storage and
  // calls are checked separately by MIR.
  if (const auto use =
          requestSession.textDependentValues.find(stmt.value().get());
      use != requestSession.textDependentValues.end() &&
      !use->second.consumed && !use->second.relayed && !use->second.diagnosed &&
      !containsBorrowedState(currentReturnType)) {
    report(use->second.location,
           "The returned value holds a view whose owner is not covered by "
           "the result lifetime.",
           "GTI-S2017");
    use->second.diagnosed = true;
  }
  const bool contextualInitialization =
      recordsDeclarationConversion(*stmt.value());
  recordRawResult(stmt.value());
  if (containsBorrowedState(currentReturnType)) {
    const std::size_t beforeStoredReturn = diagnostics.size();
    validateStoredBorrowReturn(currentReturnType, valueType, stmt.value());
    const bool storedReturnValid = diagnostics.size() == beforeStoredReturn;
    // The receiver check and the region-flow check can both see a carrier
    // made from the receiver's own storage; report it once.
    const auto receiverRegionErrors = [&] {
      return std::count_if(diagnostics.begin(), diagnostics.end(),
                           [](const auto &diagnostic) {
                             return diagnostic.code == "GTI-S2127";
                           });
    };
    const auto receiverRegionErrorsBefore = receiverRegionErrors();
    if (lambdaDepth == 0 && currentFunctionDeclaration != nullptr &&
        currentClass)
      validateReturnedReceiverRegion(*currentFunctionDeclaration, *currentClass,
                                     stmt.value());
    // A return its complete dependency set already rejects needs no second
    // report from the region-flow check.
    if (lambdaDepth == 0 && currentFunctionDeclaration != nullptr && !infer &&
        storedReturnValid &&
        receiverRegionErrors() == receiverRegionErrorsBefore)
      validateConstructedRegions(*currentFunctionDeclaration, stmt.value(),
                                 currentFunctionDeclaration->returnType(),
                                 false);
  }
  if (currentReturnType.kind == SemanticType::StringView ||
      currentReturnType.kind == SemanticType::CString) {
    validateOwnerDependentTextReturn(valueType, stmt.value());
  }
  // Contextual initialization produces a fresh destination value; do not
  // mistake the original argument's place category for a copy of that value.
  // An open destination, including a computed type projection, does not have
  // its definitive constructor set until concrete reanalysis, which performs
  // this same selection and ownership check.
  const bool deferredInitialization =
      !instanceAnalysisActive &&
      (containsOpenTypeParameter(currentReturnType) ||
       (infer && containsOpenTypeParameter(valueType)));
  if (!contextualInitialization && !deferredInitialization &&
      !isOwnershipAssignable(currentReturnType, valueType, stmt.value())) {
    const ImplicitReturnMoveStatus implicitMove =
        analyzeImplicitReturnMove(stmt.value(), currentReturnType, valueType);
    if (implicitMove == ImplicitReturnMoveStatus::NotEligible) {
      if (isMoveOnlyOwnerType(valueType) &&
          isAssignable(currentReturnType, valueType, stmt.value().get())) {
        reportMoveOnlyReturnCopy(stmt.value(), valueType);
      } else if (!reportTypeUsedAsValue(*stmt.value(), valueType)) {
        report(expressionToken(stmt.value()),
               "Cannot return a value of type '" + typeSpelling(valueType) +
                   "' from a function returning '" +
                   typeSpelling(currentReturnType) + "'.",
               "GTI-S2003");
      }
    }
  }
  requireInitializedReceiver(stmt.keyword());
}

auto SemanticVisitor::Impl::reportMoveOnlyReturnCopy(
    const ExprPtr &value, const SemanticType &valueType) -> void {
  const Variable *returned = movedVariable(value);
  const Symbol *returnedSymbol =
      returned == nullptr ? nullptr : resolve(returned->name());
  const bool namedLocalOwner =
      returnedSymbol != nullptr &&
      (returnedSymbol->bindingKind == SemanticBindingKind::LocalVariable ||
       returnedSymbol->bindingKind == SemanticBindingKind::Parameter);
  if (namedLocalOwner) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2003", DiagnosticPhase::Semantics, expressionToken(value),
        "Cannot return '" + returned->name().lexeme +
            "' by copy because type '" + typeSpelling(valueType) +
            "' is move-only.");
    diagnostic.hints.emplace_back("Use 'return std::move(" +
                                  returned->name().lexeme +
                                  ");' to transfer ownership.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }
  Diagnostic diagnostic = makeDiagnostic(
      "GTI-S2003", DiagnosticPhase::Semantics, expressionToken(value),
      "Returning this value would copy move-only type '" +
          typeSpelling(valueType) + "'.");
  diagnostic.hints.emplace_back(
      "Return a fresh value or transfer an eligible owner explicitly "
      "with std::move(...).");
  diagnostics.emplace_back(std::move(diagnostic));
}

auto SemanticVisitor::Impl::visitSwitchStmt(const SwitchStmt &stmt) -> void {
  if (!stmt.initializer()) {
    analyzeSwitchStatement(stmt);
    return;
  }
  beginScope();
  analyzeInitStatement(stmt.initializer(), false);
  analyzeSwitchStatement(stmt);
  endScope();
}

auto SemanticVisitor::Impl::analyzeSwitchStatement(const SwitchStmt &stmt)
    -> void {
  const auto firstSwitchDiagnostic = diagnostics.size();
  semanticModel.recordFullExpression(stmt, stmt.expression());
  // A payload-enum field subject is observed in place, not copied out.
  const Expr *subject = stmt.expression().get();
  while (const auto *group = exprAs<Grouping>(subject))
    subject = group->expression() ? group->expression().get() : nullptr;
  const Expr *enclosingSubject = std::exchange(observedSwitchSubject, subject);
  std::optional<ResultUseScope> subjectUse;
  // A payload pattern can bind part of the subject for writing. Every other
  // label only compares its value.
  if (std::ranges::none_of(stmt.arms(), [](const SwitchArm &arm) {
        return std::ranges::any_of(arm.labels, [](const SwitchLabel &label) {
          return exprAs<Call>(label.value.get()) != nullptr;
        });
      }))
    subjectUse.emplace(*this, stmt.expression().get(),
                       std::vector{bindResultUseStep({SemanticType::Int32})},
                       ResultUseAccess::Unknown);
  const SemanticType subjectType = analyze(stmt.expression());
  subjectUse.reset();
  observedSwitchSubject = enclosingSubject;
  if (!instanceAnalysisActive) {
    const auto *receiver = receiverStateSymbol();
    const auto *subjectPlace = semanticModel.findPlace(*stmt.expression());
    const auto references = storedReferencePaths(subjectType);
    if (receiver && containsOpenTypeParameter(receiver->type) && subjectPlace &&
        subjectPlace->receiver &&
        !completeBorrowDependencySet(stmt.expression()) &&
        std::any_of(references.begin(), references.end(), [](const auto &path) {
          return !path.conditions.empty();
        })) {
      // Open class arguments may add borrowed fields or alternatives. The
      // symbolic inventory is not a complete origin proof. Defer only this
      // dependent selection; every concrete instance must revisit it with its
      // exact receiver inventory, while the rest of the body is still checked.
      bodyFlow.deferredGenericFlow = true;
      requestSession.deferredFlowOwners.insert(currentProgramEffectOwner);
      return;
    }
  }
  const EnumTypeInfo *switchEnum =
      subjectType.kind == SemanticType::Enum
          ? semanticModel.findEnumType(subjectType.enumId)
          : nullptr;
  const EnumTypeInfo *payloadEnum =
      switchEnum && switchEnum->payload ? switchEnum : nullptr;
  if (stmt.isIfCase() && payloadEnum == nullptr) {
    diagnostics.emplace_back(
        makeDiagnostic("GTI-S2067", DiagnosticPhase::Semantics, stmt.keyword(),
                       "An if case subject must have a payload enum type."));
    return;
  }
  // A payload switch over a consumed value (a prvalue or an explicit
  // std::move) consumes it: one hidden subject binding owns the enum until
  // the selected arm's entry, where by-value bindings take their fields by
  // move and any other arm drops it. A named place is only observed.
  const ExpressionInfo *subjectInfo =
      payloadEnum == nullptr ? nullptr
                             : semanticModel.findExpression(*stmt.expression());
  const bool consumedSubject = subjectInfo != nullptr &&
                               subjectInfo->category == ValueCategory::Value &&
                               subjectInfo->type == subjectType;
  // Observing a dependent payload value is one of its permitted uses
  // (L-OWN-02); consuming one is not yet supported.
  if (payloadEnum != nullptr && !consumedSubject)
    consumeTextDependentValue(stmt.expression());
  // An observed subject reached through a reference result, which names no
  // place, is read until each arm has bound its payloads, so it needs the
  // storage a reference bound to it would. A named place is that storage.
  if (payloadEnum != nullptr && !consumedSubject && subjectInfo != nullptr &&
      subjectInfo->category == ValueCategory::Place &&
      semanticModel.findPlace(*stmt.expression()) == nullptr &&
      !expressionNeverReturns(stmt.expression().get()) &&
      !hasStableBorrowStorage(stmt.expression())) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2017", DiagnosticPhase::Semantics,
        expressionToken(stmt.expression()),
        "Switch subject is derived from temporary storage that does not "
        "outlive the subject expression.");
    diagnostic.hints.emplace_back("Bind the subject's owner to a local "
                                  "variable before matching it.");
    diagnostics.emplace_back(std::move(diagnostic));
  }
  // Snapshot the selected operand's complete external owners before arm-local
  // moves or replacement can change the source binding's current value fact.
  const auto subjectDependencies =
      completeBorrowDependencySet(stmt.expression());
  // Diagnostic provenance only: an active loop's entry dropped this writable
  // subject binding's complete set. Resolve it before arm bindings can
  // shadow the subject's name.
  bool loopDroppedSubjectSet = false;
  if (payloadEnum != nullptr && !consumedSubject && !subjectDependencies &&
      !loanFlow.activeLoops.empty()) {
    const SemanticPlace place = semanticPlace(stmt.expression());
    const SymbolId binding =
        place.root ? symbolForDeclaration(place.root->declaration) : 0;
    loopDroppedSubjectSet =
        binding != 0 &&
        std::any_of(loanFlow.activeLoops.begin(), loanFlow.activeLoops.end(),
                    [&](std::size_t index) {
                      const auto &dropped =
                          loanFlow.loops[index].droppedBorrowSets;
                      return std::find(dropped.begin(), dropped.end(),
                                       binding) != dropped.end();
                    });
  }
  const auto subjectSource = retainedDependencySource(stmt.expression());
  BindingDependencyRef subjectDependency =
      subjectSource ? subjectSource->summary : BindingDependencyRef{};
  // A field of the dependency's carrier that the subject names, as in
  // `switch (line.word)`, prefixes the payload designation.
  std::vector<SymbolId> subjectFieldPrefix;
  if (const auto *place = semanticModel.findPlace(*stmt.expression()))
    for (const auto &projection : place->projections)
      subjectFieldPrefix.push_back(
          projection.kind == PlaceProjectionKind::Field ? projection.field : 0);
  if (BindingDependencyRef loan = subjectDependency;
      loan && loan->kind == BindingDependencyKind::Reference)
    subjectDependency = loan->storedDependency;
  bool consumesDependency = false;
  if (consumedSubject && subjectDependencies &&
      !subjectDependencies->dependencies.empty()) {
    // MIR rejects consuming a group another live carrier still holds.
    BindingDependencyRef group = subjectDependency;
    consumesDependency = group &&
                         group->kind == BindingDependencyKind::StoredValue &&
                         !group->lifecycleBound;
    if (!consumesDependency)
      report(stmt.keyword(),
             "A consuming borrowed payload requires one exact active carrier "
             "with independently transferable dependencies.",
             "GTI-S2067");
  }
  if (consumedSubject) {
    // Like an immutable local initialized from the subject: arms move its
    // fields out, but no source code can name or assign it.
    auto hidden = bindingInfo(subjectType, AccessMode::ReadOnly);
    semanticModel.recordConsumedSwitchSubject(stmt, std::move(hidden));
  }
  const bool validSubject = isInteger(subjectType) ||
                            subjectType == SemanticType::Char ||
                            subjectType.kind == SemanticType::Enum;
  if (subjectType != SemanticType::Unknown && !validSubject) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2037", DiagnosticPhase::Semantics, stmt.keyword(),
        "Switch expression must have an integer, char, or scoped enum "
        "type; found '" +
            typeSpelling(subjectType) + "'.");
    if (subjectType == SemanticType::Bool) {
      diagnostic.hints.emplace_back(
          "Use 'if' for boolean branching; switch is reserved for "
          "multi-value selection.");
    }
    diagnostics.emplace_back(std::move(diagnostic));
  }

  const ScopeStack beforeSwitch = scopes;
  std::vector<std::pair<SwitchCaseValue, const SwitchLabel *>> seenCases;
  const SwitchLabel *firstDefault = nullptr;
  std::vector<std::pair<ScopeStack, FlowSummary>> armResults;
  std::unordered_set<std::size_t> coveredPayloadVariants;
  std::unordered_set<std::size_t> flowCoveredPayloadVariants;
  bool invalidPayloadPattern = false;
  bool hasDefault = false;

  if (!stmt.isIfCase()) {
    ++switchDepth;
    beginValueControlFlow(ValueControlFlowKind::Switch, stmt);
  }
  for (std::size_t armIndex = 0; armIndex < stmt.arms().size(); ++armIndex) {
    const SwitchArm &arm = stmt.arms()[armIndex];
    std::vector<std::pair<const Expr *, ResolvedPayloadPatternInfo>>
        payloadPatterns;
    for (const SwitchLabel &label : arm.labels) {
      if (label.isDefault()) {
        hasDefault = true;
        if (firstDefault == nullptr) {
          firstDefault = &label;
        } else {
          Diagnostic diagnostic = makeDiagnostic(
              "GTI-S2037", DiagnosticPhase::Semantics, label.keyword,
              "Switch may contain only one 'default' label.");
          diagnostic.related.push_back(
              {tokenSpan(firstDefault->keyword),
               "First 'default' label declared here."});
          diagnostics.emplace_back(std::move(diagnostic));
        }
        continue;
      }

      if (payloadEnum != nullptr) {
        const auto *patternCall = exprAs<Call>(label.value.get());
        const auto *variantName = exprAs<QualifiedName>(
            patternCall ? patternCall->callee().get() : label.value.get());
        if (variantName != nullptr) {
          if (const auto *variant = resolveEnumerator(variantName->name());
              variant != nullptr && variant->symbol.type == subjectType) {
            flowCoveredPayloadVariants.insert(variant->variantIndex);
          }
        }
        scopes = beforeSwitch;
        std::optional<ResolvedPayloadPatternInfo> pattern =
            analyzePayloadSwitchPattern(label.value, subjectType,
                                        consumedSubject);
        scopes = beforeSwitch;
        if (!pattern) {
          invalidPayloadPattern = true;
          continue;
        }
        const SwitchCaseValue value{
            .kind = SwitchCaseKind::Enumerator,
            .type = subjectType,
            .value = {.magnitude = pattern->variantIndex},
            .enumOwner = subjectType.enumId};
        const auto duplicate = std::find_if(
            seenCases.begin(), seenCases.end(),
            [&](const auto &candidate) { return candidate.first == value; });
        if (duplicate != seenCases.end()) {
          Diagnostic diagnostic = makeDiagnostic(
              "GTI-S2067", DiagnosticPhase::Semantics, label.keyword,
              "Duplicate payload-enum switch variant.");
          diagnostic.related.push_back(
              {tokenSpan(duplicate->second->keyword),
               "First matching variant is handled here."});
          diagnostics.emplace_back(std::move(diagnostic));
          invalidPayloadPattern = true;
          continue;
        }
        seenCases.emplace_back(value, &label);
        coveredPayloadVariants.insert(pattern->variantIndex);
        semanticModel.recordSwitchCase(*label.value, value);
        payloadPatterns.emplace_back(label.value.get(), std::move(*pattern));
        continue;
      }

      scopes = beforeSwitch;
      const SemanticType caseType = analyze(label.value);
      scopes = beforeSwitch;
      if (subjectType == SemanticType::Unknown ||
          caseType == SemanticType::Unknown || !validSubject) {
        continue;
      }
      if (caseType != subjectType) {
        Diagnostic diagnostic =
            makeDiagnostic("GTI-S2037", DiagnosticPhase::Semantics,
                           expressionToken(label.value),
                           "Switch case type '" + typeSpelling(caseType) +
                               "' does not exactly match subject type '" +
                               typeSpelling(subjectType) + "'.");
        diagnostic.hints.emplace_back(
            "GTI switch labels do not perform implicit conversions; use "
            "an explicit conversion when appropriate.");
        diagnostics.emplace_back(std::move(diagnostic));
        continue;
      }

      const std::optional<SwitchCaseValue> value =
          switchCaseConstant(label.value.get(), subjectType);
      if (!value) {
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2037", DiagnosticPhase::Semantics,
            expressionToken(label.value),
            "Switch case must be a compile-time integer or character "
            "constant, or a scoped enumerator.");
        diagnostic.hints.emplace_back(
            "Use a literal, an explicitly converted integer literal, or "
            "an enumerator from the switch enum.");
        diagnostics.emplace_back(std::move(diagnostic));
        continue;
      }

      const auto duplicate = std::find_if(
          seenCases.begin(), seenCases.end(),
          [&](const auto &candidate) { return candidate.first == *value; });
      if (duplicate != seenCases.end()) {
        Diagnostic diagnostic =
            makeDiagnostic("GTI-S2037", DiagnosticPhase::Semantics,
                           label.keyword, "Duplicate switch case value.");
        diagnostic.related.push_back(
            {tokenSpan(duplicate->second->keyword),
             "First matching case label declared here."});
        diagnostics.emplace_back(std::move(diagnostic));
        continue;
      }
      seenCases.emplace_back(*value, &label);
      semanticModel.recordSwitchCase(*label.value, *value);
    }

    scopes = beforeSwitch;
    beginScope();
    ++loanFlow.conditionalArmDepth;
    std::unordered_map<const Expr *, SemanticBorrowDependencySet>
        transferredPayloadDependencies;
    bool validHandoff = consumesDependency;
    if (consumesDependency) {
      // Analyze mutually exclusive arms from the same incoming authority.
      // Capture every selected external path before retiring that authority;
      // later bindings must not rediscover it through an already moved shell.
      for (const auto &[_, pattern] : payloadPatterns)
        for (const auto &payload : pattern.bindings) {
          if (payload.extractionKind !=
              PayloadExtractionKind::TransferReference) {
            if (containsBorrowedState(payload.binding.type))
              validHandoff = false;
            continue;
          }
          auto projected = selectedPayloadReferenceDependencies(
              pattern, payload, *subjectDependencies);
          if (!projected) {
            validHandoff = false;
            continue;
          }
          // Concrete groups already name their earlier external ancestors.
          // An abstract formal has no earlier body-local parent: retain its
          // exact identity through transferredFrom, not an expired parent.
          for (const auto &dependency : projected->dependencies)
            if (sameBindingDependency(dependency.parent, subjectDependency)) {
              BindingDependencyRef group = subjectDependency;
              if (!group || !group->entry ||
                  !hasCheckedExternalBorrowOrigin(dependency)) {
                validHandoff = false;
                break;
              }
            }
          transferredPayloadDependencies.emplace(payload.source,
                                                 std::move(*projected));
        }
    }
    for (auto &[source, pattern] : payloadPatterns) {
      if (!pattern.bindings.empty() && arm.labels.size() != 1) {
        report(expressionToken(*source),
               "A payload-binding switch arm must have exactly one case "
               "label.",
               "GTI-S2067");
        invalidPayloadPattern = true;
        pattern.bindings.clear();
      }
      for (PayloadBindingInfo &payload : pattern.bindings) {
        if (payload.name == nullptr) {
          continue;
        }
        const bool mutableReferent =
            payload.binding.type.kind == SemanticType::Reference &&
            payload.binding.type.referenceAccess == AccessMode::Mutable;
        const SymbolId symbol = recordBindingOccurrence(
            *payload.name, payload.binding.type, mutableReferent,
            SemanticBindingKind::LocalVariable);
        payload.binding.symbol = symbol;
        declare(*payload.name, payload.binding.type, mutableReferent,
                SemanticBindingKind::LocalVariable);
        // Binding a contract formal's text payload requires it ownerless at
        // each call (L-OWN-02).
        // The binding that a reference relay's whole arm returns designates
        // the payload to the caller instead.
        if (const auto entry =
                contractPayloadBinding(stmt.expression(), pattern, payload)) {
          const FunctionInfo *scope = textFieldContractScope();
          const bool conditionalReturn =
              scope->returnType.kind == SemanticType::Reference &&
              scope->returnType.arguments.size() == 1 &&
              scope->returnType.arguments.front().kind ==
                  SemanticType::TypeParameter;
          const auto relay = scope->returnedTextReference
                                 ? payloadReferenceRelayArm(
                                       stmt, arm, *scope, SemanticType::Unknown,
                                       conditionalReturn)
                                 : std::nullopt;
          if (!relay || *relay != *entry ||
              *scope->returnedTextReference != *entry)
            (void)requireOwnerlessTextField(scope->declaration, *entry);
        } else if (const auto *scope = textFieldContractScope()) {
          // A text payload reached through a call whose reference result
          // borrows a contract formal, at a field no accessor rule names, may
          // be any of that formal's text: binding it is a whole use.
          const Expr *subject = stmt.expression().get();
          while (const auto *group = exprAs<Grouping>(subject))
            subject = group->expression() ? group->expression().get() : nullptr;
          const auto *call = exprAs<Call>(subject);
          const ResolvedCallInfo *resolved =
              call == nullptr ? nullptr : semanticModel.findCall(*call);
          const auto enumeration = enumTypeFor(pattern.type);
          const auto variant =
              enumeration ? std::find_if(enumeration->enumerators.begin(),
                                         enumeration->enumerators.end(),
                                         [&](const auto &candidate) {
                                           return candidate.variantIndex ==
                                                  pattern.variantIndex;
                                         })
                          : decltype(enumeration->enumerators.begin()){};
          const auto type =
              enumeration && variant != enumeration->enumerators.end() &&
                      payload.payloadIndex < variant->payloadTypes.size()
                  ? substituteType(variant->payloadTypes[payload.payloadIndex],
                                   enumSubstitution(pattern.type))
                  : SemanticType(SemanticType::Unknown);
          const bool text = type.kind == SemanticType::StringView ||
                            type.kind == SemanticType::CString ||
                            type.kind == SemanticType::TypeParameter;
          if (const auto formal =
                  text && resolved != nullptr &&
                          resolved->returnType.kind == SemanticType::Reference
                      ? callBorrowedTextFormal(*call, *resolved)
                      : std::nullopt;
              formal && scope != nullptr)
            noteTextFieldFormalUse(*subject, *formal);
        }
        // The text payload that an observed subject's owner dependency
        // designates holds that owner's dynamic text (L-OWN-02). A by-value
        // binding of it is a dependent view carrying the subject's loan, as
        // a read of a published class field is.
        if (!consumedSubject &&
            dependentTextPayloadDependency(subjectDependency, pattern, payload,
                                           subjectFieldPrefix) != nullptr) {
          if (payload.extractionKind == PayloadExtractionKind::BorrowValue)
            report(*payload.name,
                   "A reference cannot yet bind a payload that holds dynamic "
                   "text from a local owner; bind it by value.",
                   "GTI-S2045");
          else if (Symbol *carrier = resolveMutable(*payload.name)) {
            shareBindingDependency(subjectDependency, *carrier);
            payload.binding.traits.containsBorrowedState = true;
          }
        }
        if (!rawPointerFieldPaths(payload.binding.type).empty())
          if (auto *carrier = resolveMutable(*payload.name)) {
            const auto fields = rawPointerFields(stmt.expression().get());
            if (payload.binding.type.kind == SemanticType::RawPointer) {
              for (const auto &field : fields)
                mergeRawPointerOrigins(carrier->rawPointerOrigins,
                                       field.origins);
            } else {
              carrier->rawPointerFields = fields;
            }
          }
        if (isStoredReferenceExtraction(payload.extractionKind)) {
          const auto transferred =
              transferredPayloadDependencies.find(payload.source);
          auto dependencies =
              consumedSubject
                  ? (validHandoff &&
                             transferred != transferredPayloadDependencies.end()
                         ? std::optional{transferred->second}
                         : std::nullopt)
                  : (subjectDependencies
                         ? selectedPayloadReferenceDependencies(
                               pattern, payload, *subjectDependencies)
                         : std::nullopt);
          // An exclusive reborrow of a stored reference needs mutable enum
          // storage, as a mutable payload borrow does.
          const bool mutableReborrow =
              payload.extractionKind ==
                  PayloadExtractionKind::ReborrowReference &&
              payload.binding.type.referenceAccess == AccessMode::Mutable;
          if (mutableReborrow && (subjectInfo == nullptr ||
                                  subjectInfo->access != AccessMode::Mutable)) {
            report(
                *payload.name,
                "A mutable payload pattern requires a mutable enum receiver.",
                "GTI-S2067");
          } else if (!dependencies ||
                     (payload.extractionKind ==
                          PayloadExtractionKind::ReborrowReference &&
                      subjectDependency == nullptr)) {
            Diagnostic diagnostic = makeDiagnostic(
                "GTI-S2067", DiagnosticPhase::Semantics, *payload.name,
                consumedSubject
                    ? "A stored reference selection requires a complete "
                      "checked external dependency set and its exact active "
                      "carrier authority; consuming handoff is not yet "
                      "verified."
                    : "A stored reference selection requires the subject's "
                      "complete checked external dependency set and its "
                      "exact active carrier authority.");
            if (!dependencies && loopDroppedSubjectSet)
              diagnostic.hints.emplace_back(
                  mutableReborrow
                      ? "A loop does not carry a writable binding's "
                        "dependency set into its body; select the mutable "
                        "reference before the loop and use it inside."
                      : "A loop does not carry a writable binding's "
                        "dependency set into its body; select from a binding "
                        "the loop cannot write, such as one declared without "
                        "'mut', or select before the loop.");
            diagnostics.emplace_back(std::move(diagnostic));
          } else if (Symbol *carrier = resolveMutable(*payload.name)) {
            carrier->selectedReference = true;
            // The extraction observes incoming authority before handoff.
            // Its value fact is distinct from the successor loan published
            // after retirement of the old group.
            const auto extractedDependencies = *dependencies;
            if (consumedSubject)
              for (auto &dependency : dependencies->dependencies)
                if (sameBindingDependency(dependency.parent, subjectDependency))
                  dependency.parent = 0;
            const auto enumeration = enumTypeFor(pattern.type);
            const auto variant = std::find_if(
                enumeration->enumerators.begin(),
                enumeration->enumerators.end(), [&](const auto &candidate) {
                  return candidate.variantIndex == pattern.variantIndex;
                });
            const auto stored = [&](const auto &candidate, std::size_t index) {
              return substituteType(candidate.payloadTypes[index],
                                    enumSubstitution(pattern.type));
            };
            carrier->selectedOnlySharedReference =
                stored(*variant, payload.payloadIndex).referenceAccess ==
                    AccessMode::ReadOnly &&
                std::ranges::all_of(
                    enumeration->enumerators, [&](const auto &candidate) {
                      for (std::size_t index = 0;
                           index < candidate.payloadTypes.size(); ++index)
                        if ((candidate.variantIndex != pattern.variantIndex ||
                             index != payload.payloadIndex) &&
                            containsBorrowedState(stored(candidate, index)))
                          return false;
                      return true;
                    });
            const bool reborrow = payload.extractionKind ==
                                  PayloadExtractionKind::ReborrowReference;
            if (reborrow)
              for (auto &dependency : dependencies->dependencies)
                dependency.parent = subjectDependency;
            const auto &primary = dependencies->dependencies.front();
            BindingDependencyRef selected = formBindingDependency(
                *carrier, symbol, BindingDependencyKind::Reference,
                payload.source, primary.place, primary.place.root,
                primary.place.receiver, primary.access, primary.protectsStorage,
                primary.parent);
            if (selected != nullptr) {
              refineBindingDependency(
                  *carrier, selected, [&](BindingDependency &loan) {
                    loan.additionalDependencies.assign(
                        dependencies->dependencies.begin() + 1,
                        dependencies->dependencies.end());
                    loan.referenceSelection = SemanticReferenceSelection{
                        .source = payload.source,
                        .carrier = stmt.expression().get(),
                        .fields =
                            {variant->payloadSymbols[payload.payloadIndex]},
                        .conditions = {{.enumeration = pattern.type,
                                        .variant = pattern.variantIndex}},
                        .reference =
                            variant->payloadTypes[payload.payloadIndex]};
                  });
              semanticModel.recordBorrowDependencySet(*payload.source,
                                                      extractedDependencies);
              // Forming the selection uses its parent authority in the arm,
              // even when the binding is never read afterwards.
            }
          }
        } else if (payload.binding.type.kind == SemanticType::Reference) {
          const AccessMode access = payload.binding.type.referenceAccess;
          const ExpressionInfo *subject =
              semanticModel.findExpression(*stmt.expression());
          SemanticLoanPlace place = retainedLoanPlace(stmt.expression());
          if (consumedSubject) {
            Diagnostic diagnostic = makeDiagnostic(
                "GTI-S2067", DiagnosticPhase::Semantics, *payload.name,
                "A borrowed payload pattern requires a stable enum place, "
                "but this switch consumes its subject.");
            diagnostic.hints.emplace_back(
                "Bind '" + payload.name->lexeme +
                "' by value, without 'auto&', to move the payload out of the "
                "consumed enum, or switch over a local variable to borrow "
                "from it.");
            diagnostics.emplace_back(std::move(diagnostic));
          } else if (subject == nullptr ||
                     subject->category != ValueCategory::Place ||
                     !place.valid()) {
            report(*payload.name,
                   "A borrowed payload pattern requires a stable enum place; "
                   "bind the enum to a local variable before matching it.",
                   "GTI-S2067");
          } else if (access == AccessMode::Mutable &&
                     subject->access != AccessMode::Mutable) {
            report(
                *payload.name,
                "A mutable payload pattern requires a mutable enum receiver.",
                "GTI-S2067");
          } else if (Symbol *carrier = resolveMutable(*payload.name)) {
            if (access == AccessMode::Mutable) {
              recordMutableBindingUse(stmt.expression());
            }
            BindingDependencyRef parent;
            // A reference result that names no place reaches the carrier's
            // storage; that carrier's dependency group is the stored owner
            // authority a reference local bound to it would inherit.
            BindingDependencyRef inheritedDependency;
            if (const auto source = retainedDependencySource(stmt.expression()))
              if (const auto *loan = source->summary.get()) {
                if (loan->kind != BindingDependencyKind::StoredValue)
                  parent = source->summary;
                else if (semanticModel.findPlace(*stmt.expression()) == nullptr)
                  inheritedDependency = source->summary;
              }
            // This pattern borrows physical payload storage, not a stored
            // reference's external owner. A dependency group carried by an
            // owned enum cannot authorize a child loan into that enum's shell.
            // A reference to the enum itself still supplies its normal parent.
            // Variant replacement invalidates every field. The original enum
            // is the conservative alias root even when the runtime referent
            // is one exact active payload field.
            BindingDependencyRef borrowed = formBindingDependency(
                *carrier, symbol, BindingDependencyKind::Reference,
                payload.source, place, place.root, place.receiver, access, true,
                parent);
            if (BindingDependencyRef ancestor = parent;
                ancestor && ancestor->storedDependency != nullptr)
              inheritedDependency = ancestor->storedDependency;
            if (inheritedDependency != nullptr) {
              refineBindingDependency(
                  *carrier, borrowed, [&](BindingDependency &loan) {
                    loan.storedDependency = inheritedDependency;
                  });
            }
          }
        }
        semanticModel.recordPayloadBinding(*payload.name, payload.binding);
      }
      semanticModel.recordPayloadPattern(*source, std::move(pattern));
    }
    analyze(arm.statements);
    --loanFlow.conditionalArmDepth;
    endScope();
    const FlowSummary flow = summarizeFlow(arm.statements);
    armResults.emplace_back(scopes, flow);
    if (!stmt.isIfCase() && flow.canFallThrough) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2037", DiagnosticPhase::Semantics,
          arm.labels.empty() ? stmt.keyword() : arm.labels.back().keyword,
          "Switch arm can reach its boundary without an explicit "
          "terminator.");
      diagnostic.hints.emplace_back("End every switch arm with a terminal "
                                    "call, 'break', 'return', or 'continue' "
                                    "when the switch is inside a loop.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
  const bool exhaustivePayload =
      payloadEnum != nullptr && !invalidPayloadPattern &&
      coveredPayloadVariants.size() == payloadEnum->enumerators.size();
  if (payloadEnum != nullptr && invalidPayloadPattern &&
      flowCoveredPayloadVariants.size() == payloadEnum->enumerators.size()) {
    requestSession.recoveredExhaustiveSwitches.insert(&stmt);
  }
  if (hasDefault || exhaustivePayload) {
    semanticModel.recordExhaustiveSwitch(stmt);
  }
  const bool missingPayload = payloadEnum && !hasDefault &&
                              !invalidPayloadPattern && !exhaustivePayload;
  const bool suggestScalar =
      suggestEnumSwitchCases && switchEnum && !switchEnum->compilerPrivate &&
      !payloadEnum && !stmt.isIfCase() && !hasDefault &&
      !instanceAnalysisActive && !macroExpansionDepth && sourceGraph &&
      sourceUnitFor(stmt.keyword()) == sourceGraph->entryUnit() &&
      !hasErrorDiagnostics(
          std::span(diagnostics).subspan(firstSwitchDiagnostic));
  if (missingPayload || suggestScalar) {
    std::vector<std::string> missingVariants;
    std::string missing;
    // Distinct names may denote the same scalar value. One case handles all
    // its aliases, and the first declaration supplies the scaffold spelling.
    std::set<std::pair<bool, std::uint64_t>> scalarValues;
    if (suggestScalar)
      for (const auto &[value, label] : seenCases)
        scalarValues.emplace(value.value.negative, value.value.magnitude);
    for (const EnumeratorInfo &enumerator : switchEnum->enumerators) {
      if (!enumerator.declaration ||
          (payloadEnum &&
           coveredPayloadVariants.contains(enumerator.variantIndex)) ||
          (suggestScalar &&
           !scalarValues
                .emplace(enumerator.value.negative, enumerator.value.magnitude)
                .second))
        continue;
      const auto &name = enumerator.declaration->name.lexeme;
      if (missingPayload) {
        if (!missing.empty())
          missing += ", ";
        missing += switchEnum->qualifiedName + "::" + name;
      }
      missingVariants.push_back(typeSpelling(subjectType) + "::" + name);
    }
    std::optional<FixIt> fix;
    const auto &owner = enums[subjectType.enumId - 1];
    // The ordinary resolver must prove that the generated spelling still
    // denotes this exact enum in the switch's lexical scope.
    if (!macroExpansionDepth && !instanceAnalysisActive &&
        declarationVisible(owner.sourceUnit, owner.name) &&
        !missingVariants.empty()) {
      const auto expression = parseRepairExpression(
          missingVariants.front(), stmt.keyword().source.text());
      const auto *qualified = exprAs<QualifiedName>(expression.get());
      const auto resolved =
          qualified ? resolveEnumerator(*qualified) : std::nullopt;
      if (resolved && resolved->symbol.type == subjectType)
        fix = missingSwitchCasesFix(stmt, sources, missingVariants);
    }
    if (missingPayload || fix) {
      Diagnostic diagnostic =
          missingPayload
              ? makeDiagnostic(
                    "GTI-S2067", DiagnosticPhase::Semantics, stmt.keyword(),
                    "Payload-enum switch is not exhaustive; missing " +
                        missing + ".")
              : makeDiagnostic(DiagnosticId::MissingEnumSwitchCases,
                               stmt.keyword(), {});
      if (missingPayload)
        diagnostic.hints.emplace_back(
            "Handle every variant explicitly or add a 'default' arm.");
      else if (stmt.arms().empty())
        // Make the action available on the blank line where the author types.
        diagnostic.primary.end = tokenSpan(stmt.closingBrace()).end;
      if (fix)
        diagnostic.fixes.push_back(std::move(*fix));
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
  ValueControlFlowContext valueFlow{};
  if (!stmt.isIfCase()) {
    valueFlow = endValueControlFlow();
    --switchDepth;
  }

  std::vector<ScopeStack> loanExitStates;
  if (!hasDefault && !exhaustivePayload) {
    loanExitStates.push_back(beforeSwitch);
  }
  for (const auto &[armScopes, flow] : armResults) {
    if (flow.canFallThrough ||
        (!stmt.isIfCase() && flow.breaksEnclosingControl)) {
      loanExitStates.push_back(armScopes);
    }
  }
  const ScopeStack loanScopes =
      loanExitStates.empty() ? beforeSwitch
                             : mergedValueStates(beforeSwitch, loanExitStates);

  std::vector<ScopeStack> exitStates;
  if (!hasDefault && !exhaustivePayload) {
    exitStates.push_back(beforeSwitch);
  }
  for (auto &[armScopes, flow] : armResults) {
    if (flow.canFallThrough) {
      exitStates.push_back(std::move(armScopes));
    }
  }
  for (ScopeStack &breakState : valueFlow.breakStates) {
    exitStates.push_back(std::move(breakState));
  }
  const ScopeStack moveScopes =
      exitStates.empty() ? beforeSwitch
                         : mergedValueStates(beforeSwitch, exitStates);
  scopes = loanScopes;
  applyMoveStates(moveScopes);
}

auto SemanticVisitor::Impl::visitStructuredBindingDecl(
    const StructuredBindingDecl &stmt) -> void {
  if (!stmt.isRangeProjection())
    semanticModel.recordFullExpression(stmt, stmt.initializer());
  if (functionDepth == 0) {
    report(stmt.autoKeyword(),
           "Structured bindings are limited to local declarations.",
           "GTI-S2048");
  }

  const bool untypedInitializer =
      exprAs<ArrayInitializer>(stmt.initializer().get()) != nullptr;
  const SemanticType initializerType =
      analyzeExpectedCallableResult(stmt.initializer(), SemanticType::Unknown);
  SemanticType sourceType = initializerType;
  if (initializerType == SemanticType::Void ||
      initializerType == SemanticType::Function ||
      initializerType.kind == SemanticType::TypeName) {
    report(stmt.autoKeyword(),
           "Structured binding source must have a complete value type.",
           "GTI-S2048");
    sourceType = SemanticType::Unknown;
  } else if (initializerType.kind == SemanticType::Reference &&
             !stmt.isRangeProjection()) {
    report(stmt.autoKeyword(),
           "Structured bindings own their source value and do not infer "
           "references; copy or move the referred value explicitly.",
           "GTI-S2048");
    sourceType = SemanticType::Unknown;
  } else if (initializerType == SemanticType::Unknown && !untypedInitializer) {
    sourceType = SemanticType::Unknown;
  }

  if (stmt.isRangeProjection() && sourceType.kind == SemanticType::Reference &&
      sourceType.arguments.size() == 1)
    sourceType = SemanticType(sourceType.arguments.front());
  if (!stmt.isRangeProjection() && sourceType != SemanticType::Unknown &&
      stmt.initializer() &&
      !isOwnershipAssignable(sourceType, initializerType, stmt.initializer())) {
    report(expressionToken(stmt.initializer()),
           "Cannot initialize structured binding by copying move-only "
           "type '" +
               typeSpelling(sourceType) + "'.",
           "GTI-S2003");
    diagnostics.back().hints.emplace_back(
        "Transfer ownership explicitly with std::move(owner), or bind a "
        "fresh value.");
  }
  if (!stmt.isRangeProjection() && sourceType != SemanticType::Unknown &&
      containsBorrowedState(sourceType)) {
    report(stmt.autoKeyword(),
           "Structured bindings cannot decompose values carrying stored "
           "references in the current lifetime model.",
           "GTI-S2048");
    diagnostics.back().hints.emplace_back(
        "Keep the value named and access its fields directly.");
  }

  StructuredBindingInfo result{
      .source = bindingInfo(sourceType, AccessMode::ReadOnly)};
  result.elements.reserve(stmt.bindings().size());

  std::vector<StructuredBindingElementInfo> components;
  std::vector<Token> componentFields;
  bool decompositionKnown = false;
  if (sourceType.kind == SemanticType::Array &&
      sourceType.arguments.size() == 1 &&
      sourceType.arrayLengthParameterId == 0) {
    decompositionKnown = true;
    components.reserve(static_cast<std::size_t>(sourceType.arrayLength));
    for (std::uint64_t index = 0; index < sourceType.arrayLength; ++index) {
      components.push_back(
          {.binding =
               bindingInfo(sourceType.arguments.front(), AccessMode::ReadOnly),
           .projection = StructuredBindingProjectionKind::ArrayElement,
           .index = index});
    }
  } else if (sourceType.kind == SemanticType::Class) {
    const ClassInfo *owner = classInfo(sourceType);
    if (owner == nullptr) {
      report(stmt.autoKeyword(),
             "Structured binding source has an unresolved class type.",
             "GTI-S2048");
    } else if (!owner->bases.empty()) {
      report(stmt.autoKeyword(),
             "Structured bindings do not decompose inherited storage; "
             "only direct fields are supported.",
             "GTI-S2048");
    } else {
      decompositionKnown = true;
      components.reserve(owner->fields.size());
      for (const FieldInfo &field : owner->fields) {
        if (field.declaration == nullptr) {
          continue;
        }
        const auto member =
            owner->members.find(field.declaration->name().lexeme);
        if (member == owner->members.end()) {
          report(stmt.autoKeyword(),
                 "Structured binding source has unresolved field "
                 "metadata.",
                 "GTI-S2048");
          components.clear();
          decompositionKnown = false;
          break;
        }
        if (member->second.access != AccessModifier::Public) {
          report(field.declaration->name(),
                 "Structured bindings require every direct instance field "
                 "to be public; field '" +
                     field.declaration->name().lexeme + "' is private.",
                 "GTI-S2048");
          components.clear();
          decompositionKnown = false;
          break;
        }
        Symbol resolved = substituteSymbol(member->second.symbol, sourceType);
        if (!isCompilerTrustedRequester(stmt.autoKeyword()) &&
            (resolved.compilerPrivate ||
             semanticModel.isCompilerPrivateType(resolved.type))) {
          reportCompilerPrivateAccess(stmt.autoKeyword(),
                                      owner->name.lexeme + "." +
                                          field.declaration->name().lexeme);
          components.clear();
          decompositionKnown = false;
          break;
        }
        if (!stmt.isRangeProjection() &&
            (resolved.type.kind == SemanticType::Reference ||
             containsBorrowedState(resolved.type))) {
          report(field.declaration->name(),
                 "Structured bindings cannot project a field carrying a "
                 "stored reference in the current lifetime model.",
                 "GTI-S2048");
          components.clear();
          decompositionKnown = false;
          break;
        }
        componentFields.push_back(field.declaration->name());
        components.push_back(
            {.binding = bindingInfo(resolved.type, AccessMode::ReadOnly),
             .projection = StructuredBindingProjectionKind::Field,
             .field = toolingSymbolFor(resolved)});
      }
    }
  } else if (sourceType != SemanticType::Unknown) {
    report(stmt.autoKeyword(),
           "Structured bindings require a fixed array or a class/struct "
           "value with public direct instance fields; found '" +
               typeSpelling(sourceType) + "'.",
           "GTI-S2048");
  }

  if (decompositionKnown && components.size() != stmt.bindings().size()) {
    report(stmt.leftBracket(),
           "Structured binding declares " +
               std::to_string(stmt.bindings().size()) +
               " names but the source provides " +
               std::to_string(components.size()) + " components.",
           "GTI-S2048");
  }

  for (std::size_t index = 0; index < stmt.bindings().size(); ++index) {
    const VariableDecl &binding = stmt.bindings()[index];
    StructuredBindingElementInfo element =
        index < components.size()
            ? components[index]
            : StructuredBindingElementInfo{
                  .binding =
                      bindingInfo(SemanticType::Unknown, AccessMode::ReadOnly)};
    if (stmt.isRangeProjection() && decompositionKnown &&
        index < components.size()) {
      const auto *source = exprAs<Variable>(stmt.initializer().get());
      if (source == nullptr)
        continue; // Only the parser's checked range element can supply this
                  // form.
      const auto generated = [&](TokenKind kind, std::string spelling) {
        const Token &anchor = binding.name();
        return Token(kind, std::move(spelling), std::monostate{},
                     anchor.position, anchor.line, anchor.source, false, true);
      };
      ExprPtr projection = std::make_unique<Variable>(source->name());
      if (element.projection == StructuredBindingProjectionKind::ArrayElement) {
        projection = std::make_unique<Index>(
            std::move(projection), generated(TokenKind::RIGHT_BRACKET, "]"),
            std::make_unique<LiteralExpr>(
                generated(TokenKind::INT_LITERAL,
                          std::to_string(element.index)),
                Literal{element.index}));
      } else {
        projection = std::make_unique<Get>(
            std::move(projection), generated(TokenKind::DOT, "."),
            generated(TokenKind::IDENTIFIER, componentFields[index].lexeme));
      }
      // Keep the written auto token so this follows ordinary reference-local
      // validation, including parent loans and stored-reference fields.
      TypeRef type(stmt.autoKeyword());
      type.reference = generated(TokenKind::AMPERSAND, "&");
      auto projected = std::make_shared<VariableDecl>(
          binding.mutability(), std::move(type), binding.name(),
          std::move(projection), std::nullopt, false, std::nullopt, false,
          false, binding.mutKeyword());
      analyze(projected);
      if (const BindingInfo *info = semanticModel.findBinding(*projected)) {
        element.binding = *info;
        semanticModel.record(binding, *info);
      }
      element.declaration = &binding;
      result.elements.push_back(std::move(element));
      result.rangeProjections.push_back(std::move(projected));
      continue;
    }
    const SymbolId symbol =
        recordBindingOccurrence(binding.name(), element.binding.type, false,
                                SemanticBindingKind::LocalVariable);
    attachDeclarationDocumentation(symbol, stmt);
    element.declaration = &binding;
    element.binding.symbol = symbol;
    semanticModel.record(binding, element.binding);
    structuredBindingElements.insert(&binding);
    (void)declare(binding.name(), element.binding.type, false,
                  SemanticBindingKind::LocalVariable, &binding);
    result.elements.emplace_back(std::move(element));
  }

  semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                  .span = tokenSpan(stmt.autoKeyword()),
                                  .kind = SemanticOccurrenceKind::InferredType,
                                  .name = stmt.autoKeyword().lexeme,
                                  .type = sourceType,
                                  .traits = typeTraits(sourceType),
                                  .access = AccessMode::ReadOnly,
                                  .mutableBinding = false});
  semanticModel.record(stmt, std::move(result));
}

auto SemanticVisitor::Impl::visitTypeAliasDecl(const TypeAliasDecl &stmt)
    -> void {
  if (!stmt.genericParameters().empty())
    return; // Rejected at registration; family definitions belong to blocks.
  const DeclarationOrderScope declarationOrder{*this, stmt};
  // Identities are registered up front, but source-defined constraints may
  // execute constexpr predicates. Check them at this declaration's lexical
  // position, after preceding definitions have been analyzed, even if the
  // alias is never used. Registration cannot supply those body-derived facts.
  validateTypeWithSyntax(stmt.target(), stmt.target().isNativeFunction());
  const TypeAliasInfo *info = semanticModel.findTypeAlias(stmt);
  const SemanticType type =
      info == nullptr ? SemanticType::Unknown : info->type;
  validateConcreteEnumPayloads(type, stmt.name());
  const SymbolId symbol = recordToolingSymbol(
      stmt.name(), SymbolKind::TypeAlias,
      info == nullptr ? qualifiedName(currentNamespace, stmt.name().lexeme)
                      : info->qualifiedName,
      type);
  attachDeclarationDocumentation(symbol, stmt);
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(stmt.name()),
       .kind = SemanticOccurrenceKind::TypeAlias,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = stmt.name().lexeme,
       .type = type,
       .typeAlias = &stmt});
}

auto SemanticVisitor::Impl::visitConceptDecl(const ConceptDecl &stmt) -> void {
  const auto found = conceptDeclIds.find(&stmt);
  if (found == conceptDeclIds.end() || found->second == 0 ||
      found->second > concepts.size()) {
    return;
  }
  const RegisteredConcept &conceptInfo = concepts[found->second - 1];
  recordConstraintPredicateUses(stmt.requirements());
  attachDeclarationDocumentation(conceptInfo.symbol, stmt);
  semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                  .span = tokenSpan(stmt.name()),
                                  .kind = SemanticOccurrenceKind::Symbol,
                                  .symbol = conceptInfo.symbol,
                                  .roles = OccurrenceRole::Declaration |
                                           OccurrenceRole::Definition |
                                           OccurrenceRole::TypeUse,
                                  .name = stmt.name().lexeme,
                                  .conceptDeclaration = &stmt});
  const std::size_t count = std::min(stmt.typeParameters().size(),
                                     conceptInfo.parameterSymbols.size());
  for (std::size_t index = 0; index < count; ++index) {
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(stmt.typeParameters()[index]),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = conceptInfo.parameterSymbols[index],
         .roles = OccurrenceRole::Declaration | OccurrenceRole::TypeUse,
         .name = stmt.typeParameters()[index].lexeme});
  }
  if (stmt.isProtocol()) {
    // Alias dependency resolution can request a protocol before conformances
    // register. Publish its type-use facts from the completed catalog here.
    std::vector<GenericParameterInfo> parameters;
    std::vector<SemanticType> arguments;
    for (std::size_t index = 0; index < count; ++index) {
      parameters.push_back({.id = conceptInfo.parameterIds[index],
                            .name = stmt.typeParameters()[index]});
      arguments.push_back(
          SemanticType::typeParameter(conceptInfo.parameterIds[index]));
    }
    beginTypeParameterScope(parameters);
    bindAssociatedTypeNames(conceptInfo.id, arguments);
    const auto record = [&](const auto &self, const TypeRef &type) -> void {
      recordTypeUse(type);
      for (const auto &argument : type.arguments)
        self(self, argument);
    };
    for (const auto &operation : conceptInfo.operations) {
      record(record, operation.declaration->returnType());
      for (const auto &parameter : operation.declaration->parameters())
        record(record, parameter.type);
    }
    endTypeParameterScope();
  }
}
auto SemanticVisitor::Impl::visitVariableDecl(const VariableDecl &stmt)
    -> void {
  // An on-demand body can run after the lexical walk or in a worker with
  // its own declaration counter. A local initializer must still see the
  // namespace declarations that preceded its enclosing function.
  std::optional<DeclarationOrderScope> declarationOrder;
  if (!currentFunctionDeclaration ||
      !deferredBodyIndex.contains(currentFunctionDeclaration))
    declarationOrder.emplace(*this, stmt);
  // Runs once the declaration (and its construction) has been analyzed.
  struct WrittenRegions {
    Impl &impl;
    const VariableDecl &stmt;
    bool failedBinding = false;
    ~WrittenRegions() {
      const std::size_t before = impl.diagnostics.size();
      impl.validateWrittenConstructionRegions(stmt);
      if (!failedBinding && impl.diagnostics.size() == before)
        impl.validateWrittenDeclarationRegions(stmt);
    }
  } writtenRegions{*this, stmt};
  const SourceDebugRegionGuard sourceRegion{*this, stmt};
  const std::size_t declarationDiagnosticStart = diagnostics.size();
  if (stmt.isThreadLocal() && !validateThreadLocalDeclaration(stmt))
    return;
  const bool localStatic =
      functionDepth > 0 && stmt.isStatic() && !stmt.isThreadLocal();
  if (localStatic) {
    if (currentFunctionDeclaration && currentFunctionDeclaration->isMacro()) {
      // Typed macros already diagnose this in their body contract.
      if (currentFunctionDeclaration->isProceduralMacro())
        report(*stmt.staticKeyword(),
               "Procedural macros cannot define persistent static storage.",
               "GTI-S2057");
      return;
    }
    if (lambdaDepth != 0 ||
        (currentClass && !classInfo(*currentClass).genericParameters.empty()) ||
        (currentFunctionDeclaration &&
         !genericParametersFor(*currentFunctionDeclaration).empty()) ||
        !constexprForFrames.empty()) {
      report(*stmt.staticKeyword(),
             "Function-local static storage in a generic body, lambda or "
             "constexpr loop requires a concrete per-instance identity.",
             "GTI-S2057");
      return;
    }
    if (stmt.type().name.last().kind == TokenKind::AUTO) {
      report(stmt.type().name.last(),
             "Function-local static storage requires an explicit type.",
             "GTI-S2028");
      return;
    }
  }
  if (stmt.type().name.last().kind == TokenKind::AUTO) {
    semanticModel.recordFullExpression(stmt, stmt.initializer());
    const ProgramEffectOwner enclosingOwner = currentProgramEffectOwner;
    if (stmt.isThreadLocal()) {
      const SymbolId storage = recordBindingOccurrence(
          stmt.name(), SemanticType::Unknown, stmt.isMutable(),
          SemanticBindingKind::LocalVariable, false, false, false, true);
      requestSession.threadLocalDeclarations.insert_or_assign(storage, &stmt);
      currentProgramEffectOwner = {.kind = ProgramEffectOwnerKind::Initializer,
                                   .id = storage};
    }
    analyzeInferredVariable(stmt);
    currentProgramEffectOwner = enclosingOwner;
    if (stmt.isThreadLocal())
      recordThreadLocalDeclaration(stmt);
    return;
  }
  const bool localReference = functionDepth > 0 && !localStatic;
  const bool instanceField =
      currentClass && functionDepth == 0 && !stmt.isStatic();
  const ClassInfo *fieldOwner =
      instanceField ? &classInfo(*currentClass) : nullptr;
  // A field's implicit initialization is checked with its declaration.
  // A runtime use of the enclosing record is rejected at the use site.
  SyntaxTypeScope syntaxScope{allowProceduralSyntaxType,
                              allowProceduralSyntaxType};
  if (fieldOwner)
    allowProceduralSyntaxType = !fieldOwner->cAbiRecord &&
                                !fieldOwner->polymorphic &&
                                fieldOwner->kind != ClassKind::Union;
  if (localStatic)
    allowProceduralSyntaxType = false;
  if (!declarationChecked(stmt.name()))
    validateType(stmt.type());
  validateReferencePlacement(
      stmt.type(), localReference || instanceField,
      localReference ? "local binding"
                     : (instanceField ? "instance field" : "storage"));
  const SemanticType declaredType =
      typeOf(stmt.type(),
             stmt.isMutable() ? Mutability::Mutable : Mutability::Immutable);
  const bool openField = declaredType.kind == SemanticType::Class &&
                         !isConcreteExactSpecializationType(declaredType);
  const ExprPtr &initializer =
      !stmt.initializer() && instanceField && !openField &&
              declaredType.kind == SemanticType::Class &&
              isDefaultInitializable(declaredType, true)
          ? semanticModel.implicitFieldInitializer(stmt)
          : stmt.initializer();
  semanticModel.recordFullExpression(stmt, initializer);
  if (catalog.sealed)
    validateOrdinaryClassLayout(declaredType);
  if (instanceField && containsOwningPayloadEnum(declaredType) &&
      !(fieldOwner != nullptr &&
        (fieldOwner->kind == ClassKind::Class ||
         fieldOwner->kind == ClassKind::Struct) &&
        !fieldOwner->polymorphic && !fieldOwner->cAbiRecord &&
        !fieldOwner->cOpaqueHandle && !fieldOwner->storedReference &&
        !fieldOwner->compilerPrivate &&
        fieldOwner->compilerCapability == CompilerCapabilityTypeKind::None)) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2067", DiagnosticPhase::Semantics, stmt.name(),
        "Instance field '" + stmt.name().lexeme + "' has type '" +
            typeSpelling(declaredType) +
            "', which contains owning payload-enum state unsupported for "
            "this owner in the owning-field slice.");
    diagnostic.hints.emplace_back(
        "An owning payload-enum field, directly or in a fixed array, is "
        "supported only in an ordinary non-polymorphic GTI class or struct; "
        "keep layout-constrained and compiler-owned shapes in separate "
        "bindings.");
    diagnostics.emplace_back(std::move(diagnostic));
  }
  const SemanticBindingKind bindingKind =
      currentClass && functionDepth == 0
          ? (stmt.isStatic() ? SemanticBindingKind::StaticField
                             : SemanticBindingKind::Field)
          : (functionDepth > 0 && !localStatic
                 ? SemanticBindingKind::LocalVariable
                 : SemanticBindingKind::GlobalVariable);
  const bool internalLinkage =
      localStatic || (stmt.isStatic() && !currentClass);
  const SymbolId symbol = recordBindingOccurrence(
      stmt.name(), declaredType, stmt.isMutable(), bindingKind,
      bindingKind == SemanticBindingKind::StaticField, internalLinkage, false,
      stmt.isThreadLocal());
  if (stmt.isThreadLocal())
    requestSession.threadLocalDeclarations.insert_or_assign(symbol, &stmt);
  if (functionDepth > 0 && (localStatic || stmt.isThreadLocal()))
    semanticModel.recordStaticOwner(symbol, staticOwnerName());
  if (!instanceAnalysisActive && !isCompilerTrustedRequester(stmt.name()) &&
      bindingKind == SemanticBindingKind::LocalVariable && stmt.isMutable() &&
      stmt.mutKeyword() && !stmt.isRangeBinding() &&
      declaredType.kind != SemanticType::Reference && symbol != 0) {
    requestSession.mutableLocalCandidates.push_back(
        {.symbol = symbol,
         .keyword = *stmt.mutKeyword(),
         .name = stmt.name(),
         .owner = currentProgramEffectOwner});
  }
  attachDeclarationDocumentation(symbol, stmt);
  BindingInfo info =
      bindingInfo(declaredType, stmt.isMutable() ? AccessMode::Mutable
                                                 : AccessMode::ReadOnly);
  info.symbol = symbol;
  info.foreignStorage = stmt.linkage() == LanguageLinkage::C;
  info.staticStorage = stmt.isStatic();
  info.threadLocal = stmt.isThreadLocal();
  info.internalLinkage = internalLinkage;
  semanticModel.record(stmt, std::move(info));
  if (stmt.linkage() == LanguageLinkage::C) {
    validateExternCVariable(stmt, declaredType, symbol);
    declareNamespaceSymbol(currentNamespace, stmt.name(), declaredType,
                           stmt.isMutable(), false, symbol, &stmt,
                           std::nullopt);
    return;
  }
  if (std::find(requestSession.invalidOrdinaryLayouts.begin(),
                requestSession.invalidOrdinaryLayouts.end(),
                declaredType) != requestSession.invalidOrdinaryLayouts.end()) {
    // Preserve declaration identity for recovery, but do not attempt lifecycle
    // construction of a type whose owning layout proof already failed.
    return;
  }
  if (functionDepth > 0 && !stmt.isThreadLocal() && !localStatic)
    recordProgramCleanupEffects(declaredType, tokenSpan(stmt.name()));
  const bool globalStorage =
      stmt.isThreadLocal() || localStatic ||
      (functionDepth == 0 && (!currentClass || stmt.isStatic()));
  const bool processStorage = globalStorage && !stmt.isThreadLocal();
  SemanticType initializerType = SemanticType::Unknown;
  if (declaredType == SemanticType::Void) {
    report(stmt.type().name.last(), "Variables cannot have type void.");
  } else if (declaredType.kind == SemanticType::UniqueOwner && processStorage) {
    report(stmt.name(),
           "Compiler-private unique owners can only be local bindings, "
           "function values, or class fields.",
           "GTI-S2018");
  } else if (declaredType.kind == SemanticType::UniqueOwner && !initializer) {
    report(stmt.name(),
           "Compiler-private unique owner bindings require an initializer.",
           "GTI-S2018");
  } else if (typeTraits(declaredType).ownership == OwnershipKind::Unique &&
             processStorage) {
    report(stmt.name(),
           "Unique owners can only be local bindings, function values, or "
           "class fields.",
           "GTI-S2018");
  } else if (containsBorrowedState(declaredType) && globalStorage &&
             !(stmt.isConstexpr() && !stmt.isThreadLocal() &&
               declaredType.kind != SemanticType::Reference &&
               isSupportedConstexprType(declaredType))) {
    report(stmt.name(),
           "Values carrying stored references cannot have global or static "
           "storage duration.",
           "GTI-S2045");
  } else if (localStatic && requiresActiveCleanupFor(declaredType)) {
    report(stmt.name(),
           "Constant-initialized function-local static storage cannot "
           "retain a value that requires cleanup.",
           "GTI-S2061");
  } else if (processStorage && stmt.isConstexpr() &&
             requiresSourceCleanupFor(declaredType)) {
    const std::string storageKind =
        currentClass ? "Static field" : "Namespace global";
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2061", DiagnosticPhase::Semantics, stmt.name(),
        storageKind + " '" + stmt.name().lexeme + "' has type '" +
            typeSpelling(declaredType) +
            "', which requires source or owning cleanup; constexpr program "
            "storage cannot retain runtime ownership.");
    if (const std::optional<ActiveCleanupCause> cause =
            activeCleanupCause(declaredType);
        cause && cause->source != nullptr) {
      diagnostic.related.push_back({tokenSpan(*cause->source), cause->message});
    }
    diagnostic.hints.emplace_back(
        "Move the value into a local binding or remove its cleanup-owning "
        "component.");
    diagnostics.emplace_back(std::move(diagnostic));
  } else if (reportConcurrentGlobalPolicyFailure(stmt, declaredType,
                                                 globalStorage)) {
    // The helper emits the one profile-specific policy diagnostic.
  } else if (instanceField && declaredType.kind != SemanticType::Reference &&
             containsBorrowedState(declaredType) &&
             (!currentClass ||
              storedReferencePaths(SemanticType::classType(*currentClass))
                  .empty())) {
    if (std::none_of(diagnostics.begin(), diagnostics.end(),
                     [&](const Diagnostic &diagnostic) {
                       return diagnostic.code == "GTI-S2045" &&
                              diagnostic.primary == tokenSpan(stmt.name());
                     })) {
      report(stmt.name(),
             "Borrowed field state must use checked stored-reference paths "
             "through ordinary nominal fields; fallible and other non-nominal "
             "carriers cannot be stored as fields.",
             "GTI-S2045");
    }
  } else if (declaredType.kind == SemanticType::Reference && !initializer &&
             !instanceField) {
    report(stmt.name(), "Reference bindings require an initializer.",
           "GTI-S2017");
  } else if (!initializer) {
    const bool field = currentClass && functionDepth == 0 && !stmt.isStatic();
    const bool passiveStorageField =
        field && currentClass &&
        (classInfo(*currentClass).cAbiRecord ||
         classInfo(*currentClass).kind == ClassKind::Union);
    if (stmt.isConstexpr() || localStatic) {
      // Constant evaluation reports the missing initializer.
    } else if ((declaredType.kind == SemanticType::RawPointer ||
                declaredType.kind == SemanticType::NativeFunction) &&
               !passiveStorageField && !(field && instanceClassContextActive)) {
      report(stmt.name(),
             declaredType.kind == SemanticType::NativeFunction
                 ? "Native function bindings and fields require an "
                   "explicit initializer; use 'nullptr' when no callback "
                   "is installed."
                 : "Raw pointer bindings and fields require an explicit "
                   "initializer; use 'nullptr' when no address is "
                   "available.",
             declaredType.kind == SemanticType::NativeFunction ? "GTI-S2076"
                                                               : "GTI-S2056");
    } else if (stmt.isStatic() && currentClass) {
      report(stmt.name(),
             "Static class and struct fields require an in-class "
             "initializer.",
             "GTI-S2039");
    } else if (!field && declaredType.kind == SemanticType::Array) {
      report(stmt.name(),
             "Fixed array variables require an initializer; use '{}' to "
             "default-initialize every element.",
             "GTI-S2015");
    } else if (!field && declaredType.kind == SemanticType::Class) {
      report(stmt.name(),
             "Class and struct variables require explicit construction.");
    } else if (!field && declaredType.kind == SemanticType::Enum) {
      report(stmt.name(),
             "Scoped enum variables require an explicit enumerator "
             "initializer.",
             "GTI-S2036");
    } else if (!field && !stmt.isMutable()) {
      report(stmt.name(), "Immutable variable must have an initializer.");
    } else if (!field && !globalStorage && !stmt.isRangeBinding() &&
               declaredType.kind != SemanticType::Unknown) {
      Diagnostic diagnostic =
          makeDiagnostic("GTI-S2000", DiagnosticPhase::Semantics, stmt.name(),
                         "Mutable local variable '" + stmt.name().lexeme +
                             "' requires an initializer.");
      diagnostic.hints.emplace_back(
          "Initialize the binding where it is declared. A later assignment "
          "does not initialize an otherwise uninitialized local declaration.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
  if (initializer) {
    const bool enclosingFieldInitializer = analyzingFieldInitializer;
    const ProgramEffectOwner enclosingEffectOwner = currentProgramEffectOwner;
    if (globalStorage && symbol != 0) {
      currentProgramEffectOwner = {.kind = ProgramEffectOwnerKind::Initializer,
                                   .id = symbol};
    } else if (instanceField && currentClass) {
      currentProgramEffectOwner = {
          .kind = ProgramEffectOwnerKind::FieldInitializers,
          .id = *currentClass};
    }
    analyzingFieldInitializer = currentClass && functionDepth == 0;
    const bool directInitializer =
        exprAs<DirectInitializer>(initializer.get()) != nullptr;
    const bool establishesLoan =
        !directInitializer && (declaredType.kind == SemanticType::Reference ||
                               containsBorrowedState(declaredType));
    if (establishesLoan) {
      ++suppressLoanPlaceAccessDepth;
      ++programStoragePlaceUseDepth;
    }
    // A designated construction that omits a field expands its default there.
    const Expr *enclosingDefaultRoot = currentDefaultArgumentRoot;
    if (instanceField && stmt.initializer()) {
      currentDefaultArgumentRoot = stmt.initializer().get();
      defaultArgumentSyntax.insert_or_assign(
          currentDefaultArgumentRoot,
          RequestSessionState::DefaultSyntax{.location = stmt.name(),
                                             .field = true});
    }
    // Constant and synthesized range-element bindings keep exact types.
    initializerType =
        analyzeInitializer(initializer, declaredType, true,
                           !stmt.isConstexpr() && !stmt.isRangeBinding());
    currentDefaultArgumentRoot = enclosingDefaultRoot;
    if (declaredType.kind == SemanticType::Reference &&
        declaredType.referenceAccess == AccessMode::Mutable) {
      recordMutableBindingUse(initializer);
    }
    if (establishesLoan) {
      --suppressLoanPlaceAccessDepth;
      --programStoragePlaceUseDepth;
    }
    analyzingFieldInitializer = enclosingFieldInitializer;
    currentProgramEffectOwner = enclosingEffectOwner;
    // A written region the local's type gives what it holds must be
    // outlived by what the initializer supplies for it.
    const auto beforeBinding = diagnostics.size();
    validateBoundRegions(stmt);
    writtenRegions.failedBinding = std::any_of(
        diagnostics.begin() + beforeBinding, diagnostics.end(),
        [](const auto &diagnostic) { return diagnostic.code == "GTI-S2127"; });
  }

  const ExpressionInfo *initializerInfo =
      initializer ? semanticModel.findExpression(*initializer) : nullptr;
  const bool ownerDependentText =
      (declaredType.kind == SemanticType::StringView ||
       declaredType.kind == SemanticType::CString) &&
      initializerInfo != nullptr &&
      initializerInfo->traits.containsBorrowedState;
  if (ownerDependentText) {
    const bool cString = declaredType.kind == SemanticType::CString;
    // Global storage is checked as a borrow (L-OWN-02 phase 4).
    if (instanceField && !globalStorage) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2045", DiagnosticPhase::Semantics, stmt.name(),
          cString ? "A c_string field cannot be initialized with text that "
                    "borrows a local owner: stored text must outlive every "
                    "object that holds it."
                  : "A std::string_view field cannot be initialized with "
                    "text that borrows a local owner: stored text must "
                    "outlive every object that holds it.");
      diagnostic.hints.emplace_back(
          "Make the field an owning std::string, or initialize it with "
          "static text such as a string literal.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
    BindingInfo updated = *semanticModel.findBinding(stmt);
    updated.traits = initializerInfo->traits;
    semanticModel.record(stmt, std::move(updated));
  }
  const auto dependentValueTraits = retainDependentTextInitializer(
      stmt, declaredType, initializer, globalStorage, instanceField);
  const bool ownerDependentValue = dependentValueTraits.has_value();
  if (dependentValueTraits) {
    BindingInfo updated = *semanticModel.findBinding(stmt);
    updated.traits = *dependentValueTraits;
    semanticModel.record(stmt, std::move(updated));
  }
  // Only the native check follows what a static field borrows from a global.
  // Without it a mutable global could be replaced while the field is read.
  if (bindingKind == SemanticBindingKind::StaticField && !nativeConstants() &&
      (ownerDependentText || ownerDependentValue) && !stmt.isThreadLocal() &&
      classInfo(*currentClass).genericParameters.empty()) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2045", DiagnosticPhase::Semantics, stmt.name(),
        "A static field cannot be initialized with text that is borrowed "
        "from another value yet.");
    diagnostic.hints.emplace_back(
        "Make the field an owning std::string, or declare a view of a global "
        "as a global of the namespace.");
    diagnostics.emplace_back(std::move(diagnostic));
  }

  // A contextual construction or conversion is a fresh value of the declared
  // type.
  const bool contextualConstruction =
      initializer && recordsDeclarationConversion(*initializer);
  const bool initializerAssignable =
      !initializer || contextualConstruction ||
      isOwnershipAssignable(declaredType, initializerType, initializer);
  const auto initialValue =
      constexprBindingValue(stmt, declaredType,
                            diagnostics.size() == declarationDiagnosticStart &&
                                initializerAssignable);
  const auto constant = stmt.isConstexpr() ? initialValue : std::nullopt;
  if (localStatic && initialValue) {
    programEffects.erase(
        {.kind = ProgramEffectOwnerKind::Initializer, .id = symbol});
    requestSession.localStaticSteps.insert_or_assign(
        symbol, ProgramInitializationStep{
                    .sourceUnit = sourceUnitFor(stmt.name()),
                    .kind = ProgramStorageKind::FunctionLocal,
                    .role = ProgramInitializationStepRole::DataOnly,
                    .declaration = &stmt,
                    .symbol = symbol,
                    .declarationSpan = tokenSpan(stmt.name()),
                    .dataConstant = initialValue});
  }
  if (constant) {
    BindingInfo updated = *semanticModel.findBinding(stmt);
    updated.constant = *constant;
    semanticModel.record(stmt, std::move(updated));
  }

  const auto rawOrigins = declaredType.kind == SemanticType::RawPointer
                              ? rawPointerOrigins(initializer)
                              : std::vector<RawPointerOrigin>{};
  const auto rawFields =
      declaredType.kind == SemanticType::RawPointer
          ? std::vector<ProjectedRawPointerOrigins>{}
      : contextualConstruction
          ? contextualConstructionRawFields(*initializer, declaredType)
          : rawPointerFields(initializer.get());
  if (!predeclaredVariables.contains(&stmt)) {
    if (functionDepth == 0 && !currentClass) {
      declareNamespaceSymbol(currentNamespace, stmt.name(), declaredType,
                             stmt.isMutable(), stmt.isStatic(), symbol, &stmt,
                             constant);
    } else {
      declare(stmt.name(), declaredType, stmt.isMutable(), bindingKind, &stmt,
              nullptr, constant);
    }
  } else if (constant && currentClass) {
    if (Symbol *symbolInScope = resolveMutable(stmt.name())) {
      symbolInScope->constant = *constant;
    }
  }

  if (auto *target = resolveMutable(stmt.name())) {
    target->rawPointerOrigins = rawOrigins;
    target->rawPointerFields = rawFields;
    // An immutable local view keeps the text its initializer gave it.
    target->ownerlessText =
        target->bindingKind == SemanticBindingKind::LocalVariable &&
        !stmt.isMutable() && !stmt.isThreadLocal() && !localStatic &&
        (declaredType.kind == SemanticType::StringView ||
         declaredType.kind == SemanticType::CString) &&
        initializerType == declaredType &&
        ownerlessTextOrigin(initializer.get());
    if (target->bindingKind == SemanticBindingKind::LocalVariable &&
        target->type.kind != SemanticType::Reference &&
        initializerType == declaredType) {
      const auto complete =
          retainedValueBorrowDependencySet(declaredType, initializer);
      if (complete)
        target->completeBorrowSet = complete;
    }
  }
  // A local view holds what its initializer's text came from: a capture's
  // text, whose owner has no name, or another local view's (L-OWN-02).
  if ((declaredType.kind == SemanticType::StringView ||
       declaredType.kind == SemanticType::CString) &&
      initializer) {
    if (globalStorage)
      noteLocalTextEscape(initializer, LocalTextEscapeKind::Storage,
                          "given static storage duration");
    else if (const Symbol *declared = resolve(stmt.name()))
      if (const auto view = localTextView(*declared))
        noteLocalTextFlow(initializer, *view);
  }
  if (initializer && declaredType.kind == SemanticType::Reference &&
      exprAs<DirectInitializer>(initializer.get()) == nullptr) {
    validateReferenceBinding(declaredType, initializerType, initializer);
    if (declaredType.arguments.size() == 1 &&
        !isDirectOwnerType(declaredType.arguments[0])) {
      recordRetainedBorrow(stmt, initializer);
    }
  } else if (initializer) {
    if (initializerType != SemanticType::Unknown &&
        (containsBorrowedState(declaredType) || ownerDependentText ||
         ownerDependentValue)) {
      validateStoredBorrowInitialization(declaredType, initializer);
      recordRetainedBorrow(stmt, initializer);
    }
    if (!globalStorage &&
        (ownerDependentText || viewsOwnerText(initializer.get())))
      if (Symbol *declared = resolveMutable(stmt.name());
          declared != nullptr && localTextView(*declared))
        declared->viewsOwnerText = !declared->retainsDependency;
    if (!initializerAssignable && declaredType != SemanticType::Unknown &&
        initializerType != SemanticType::Unknown) {
      report(expressionToken(initializer),
             "Cannot initialize '" + stmt.name().lexeme + "' of type '" +
                 typeSpelling(declaredType) + "' with a value of type '" +
                 typeSpelling(initializerType) + "'.",
             "GTI-S2003");
      if (isMoveOnlyOwnerType(declaredType) &&
          declaredType == initializerType) {
        diagnostics.back().hints.emplace_back(
            "Move-only owners cannot be copied; transfer ownership "
            "explicitly with std::move(owner).");
      } else if (!stmt.isConstexpr() && !stmt.isRangeBinding() &&
                 !conversionOperatorCandidates(initializerType, declaredType,
                                               false)
                      .empty()) {
        diagnostics.back().hints.emplace_back(
            implicitConstructionHint(typeSpelling(declaredType) + "(...)"));
      } else if (!stmt.isConstexpr() && !stmt.isRangeBinding() &&
                 declarationConstructionApplies(initializer, declaredType,
                                                initializerType)) {
        diagnostics.back().hints.emplace_back(implicitConstructionHint(
            typeSpelling(declaredType) + " " + stmt.name().lexeme + "{...}"));
      }
    }
  }
  if (!globalStorage)
    recordCapturedTextCarriers(stmt);
  if (stmt.isThreadLocal())
    recordThreadLocalDeclaration(stmt);
}
auto SemanticVisitor::Impl::visitWhileStmt(const WhileStmt &stmt) -> void {
  semanticModel.recordFullExpression(stmt, stmt.condition());
  beginLoanFlowLoop(stmt);
  beginRawPointerLoop();
  const ScopeStack beforeCondition = scopes;
  const SemanticType conditionType =
      analyzeExpectedCallableResult(stmt.condition(), SemanticType::Bool);
  requireBool(stmt.condition(), conditionType,
              expressionToken(stmt.condition()),
              "While condition must be bool.");
  const ScopeStack beforeLoop = scopes;
  const std::optional<bool> condition = constantBoolean(stmt.condition());
  ++loopDepth;
  beginValueControlFlow(ValueControlFlowKind::Loop, stmt);
  if (condition == false) {
    analyzeMoveUnreachable(stmt.body());
  } else {
    analyzeLoopBody(stmt.body());
  }
  const ScopeStack bodyScopes = scopes;
  ValueControlFlowContext valueFlow = endValueControlFlow();
  --loopDepth;

  const FlowSummary bodyFlow = summarizeFlow(stmt.body().get());
  std::vector<ScopeStack> backedgeStates;
  if (condition != false && bodyFlow.canFallThrough) {
    backedgeStates.push_back(bodyScopes);
  }
  if (condition != false) {
    for (ScopeStack &continueState : valueFlow.continueStates) {
      backedgeStates.push_back(std::move(continueState));
    }
  }
  const ScopeStack afterIteration =
      mergedValueStates(beforeLoop, backedgeStates);
  if (!backedgeStates.empty()) {
    validateLoopBackedge(beforeCondition, afterIteration,
                         expressionToken(stmt.condition()));
  }

  const ScopeStack loanScopes =
      mergedValueStates(beforeLoop, {beforeLoop, bodyScopes});
  std::vector<ScopeStack> exitStates;
  if (condition != true) {
    exitStates.push_back(beforeLoop);
    if (!backedgeStates.empty() && condition != false) {
      exitStates.push_back(afterIteration);
    }
  }
  for (ScopeStack &breakState : valueFlow.breakStates) {
    exitStates.push_back(std::move(breakState));
  }
  const ScopeStack moveScopes = exitStates.empty()
                                    ? beforeLoop
                                    : mergedValueStates(beforeLoop, exitStates);
  scopes = loanScopes;
  applyMoveStates(moveScopes);
  endRawPointerLoop(afterIteration, !backedgeStates.empty());
  endLoanFlowLoop();
}

auto SemanticVisitor::Impl::visitAssignExpr(const Assign &expr) -> void {
  const bool qualified = expr.path().segments.size() > 1;
  if (qualified && reportCompilerPrivatePath(expr.path())) {
    currentType = analyze(expr.value());
    return;
  }
  if (qualified) {
    recordQualifiedPathUses(expr.path());
  }
  const Symbol *resolvedSymbol =
      qualified ? resolveQualified(expr.path()) : resolve(expr.name());
  if (resolvedSymbol == nullptr) {
    if (!qualified && resolveValueParameter(expr.name())) {
      analyze(expr.value());
      report(expr.name(),
             "Cannot assign to compile-time value parameter '" +
                 expr.name().lexeme + "'.",
             "GTI-S2026");
      currentType = SemanticType::UInt64;
      return;
    }
    if (!qualified && !reportMissingLambdaCapture(expr.name()) &&
        !reportInvisibleSymbol(expr.name(), expr.name().lexeme,
                               resolveGlobally(expr.name()))) {
      report(expr.name(), "Undefined variable '" + expr.name().lexeme + "'.",
             "GTI-S2001");
    } else if (qualified) {
      report(expr.name(),
             "Undefined qualified assignment target '" +
                 pathSpelling(expr.path()) + "'.",
             "GTI-S2001");
    }
    currentType = analyze(expr.value());
    return;
  }
  const Symbol symbol = *resolvedSymbol;
  if (qualified && !isCompilerTrustedRequester(expr.name()) &&
      symbol.compilerPrivate) {
    reportCompilerPrivateAccess(expr.name(), pathSpelling(expr.path()));
    currentType = analyze(expr.value());
    return;
  }
  if (symbol.ownerClass != 0 &&
      !canAccessMember(symbol.access, symbol.ownerClass,
                       symbol.staticMember || !currentClass
                           ? SemanticType::Unknown
                           : openClassType(*currentClass))) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2007", DiagnosticPhase::Semantics, expr.name(),
        std::string(symbol.staticMember ? "Static member '" : "Member '") +
            expr.name().lexeme + "' of '" +
            classInfo(symbol.ownerClass).name.lexeme + "' is " +
            std::string(accessModifierSpelling(symbol.access)) + ".");
    diagnostic.related.push_back(
        {tokenSpan(symbol.declaration), symbol.staticMember
                                            ? "Static member declared here."
                                            : "Member declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  const SemanticType targetType = symbol.type.kind == SemanticType::Reference &&
                                          symbol.type.arguments.size() == 1
                                      ? symbol.type.arguments[0]
                                      : symbol.type;
  Symbol *placeTarget = qualified ? resolveQualifiedPlaceSymbol(expr.path())
                                  : resolvePlaceSymbol(expr.name());
  SemanticPlace targetPlace =
      placeTarget == nullptr ? SemanticPlace{} : placeForSymbol(*placeTarget);
  // The result of assignment is a value, but its destination is still an
  // exact semantic place. Preserve it independently of result category so
  // implicit receiver fields cannot become namespace/global symbol storage
  // during HIR/MIR lowering.
  if (targetPlace.root != nullptr)
    semanticModel.recordPlace(expr, placeKey(targetPlace));
  if (expr.oper().kind != TokenKind::EQUAL &&
      symbol.valueState != ValueState::Available) {
    reportUnavailableValue(expr.name(), symbol);
  }
  const bool simpleAssignment = expr.oper().kind == TokenKind::EQUAL;
  bool targetStateValid = true;
  if (!simpleAssignment) {
    if (const ProjectedValueState *state =
            unavailableProjectedState(targetPlace)) {
      reportUnavailablePlace(expr.name(), *state, &targetPlace);
      targetStateValid = false;
    }
  } else if (const ProjectedValueState *state =
                 unavailableAncestorState(targetPlace)) {
    reportUnavailablePlace(expr.name(), *state, &targetPlace);
    targetStateValid = false;
  }
  SemanticType valueType;
  bool valueAnalyzed = false;
  const std::optional<OverloadedOperator> mutationOperator =
      compoundOperator(expr.oper().kind);
  if (!simpleAssignment && mutationOperator &&
      (targetType.kind == SemanticType::Class ||
       targetType.kind == SemanticType::TypeParameter)) {
    valueType =
        analyzeOperatorArgument(expr.value(), targetType, mutationOperator);
    valueAnalyzed = true;
    const bool symbolicMutation =
        targetType.kind == SemanticType::TypeParameter &&
        hasSymbolicOperatorRequirement(
            *mutationOperator, targetType,
            std::span<const SemanticType>(&valueType, 1));
    if (targetType.kind == SemanticType::Class || symbolicMutation) {
      ExprPtr receiver;
      if (expr.path().segments.size() == 1) {
        receiver = std::make_unique<Variable>(expr.name());
      } else {
        receiver =
            std::make_unique<QualifiedName>(NamePath(expr.path().segments));
      }
      const ExpressionInfo receiverInfo =
          classifyExpression(*receiver, targetType);
      const std::optional<CallableCandidate> selected = resolveOperator(
          expr, *mutationOperator, receiver, targetType, expr.oper(),
          std::span<const SemanticType>(&valueType, 1),
          std::span<const ExprPtr>(&expr.value(), 1), false, std::nullopt,
          OperatorReceiverState{.place = targetPlace,
                                .mutableReceiver =
                                    receiverInfo.access == AccessMode::Mutable,
                                .info = receiverInfo});
      currentType = selected ? callExpressionType(selected->returnType)
                             : SemanticType::Unknown;
      return;
    }
  }
  if (simpleAssignment && targetType.kind == SemanticType::Class) {
    // The target supplies a generic callable call's result type, exactly as
    // a declaration's type does, including to each arm of a conditional;
    // other values keep their own type for assignment-operator selection.
    const Expr *assigned = expr.value().get();
    while (const auto *group = exprAs<Grouping>(assigned))
      assigned = group->expression().get();
    const std::optional<SemanticType> enclosingInitializerType =
        contextualInitializerType;
    if (exprAs<ConditionalExpr>(assigned) != nullptr)
      contextualInitializerType = targetType;
    valueType = analyzeExpectedCallableResult(expr.value(), targetType);
    contextualInitializerType = enclosingInitializerType;
    // Analyzing the value can move the storage of the target's symbol.
    placeTarget = qualified ? resolveQualifiedPlaceSymbol(expr.path())
                            : resolvePlaceSymbol(expr.name());
    targetPlace =
        placeTarget == nullptr ? SemanticPlace{} : placeForSymbol(*placeTarget);
    if (assignsWithOperator(targetType, valueType, targetPlace)) {
      if (!requireAssignmentTarget(expr.oper(), targetPlace)) {
        currentType = SemanticType::Unknown;
        return;
      }
      ExprPtr receiver;
      if (expr.path().segments.size() == 1) {
        receiver = std::make_unique<Variable>(expr.name());
      } else {
        receiver =
            std::make_unique<QualifiedName>(NamePath(expr.path().segments));
      }
      const ExpressionInfo receiverInfo =
          classifyExpression(*receiver, targetType);
      const std::optional<CallableCandidate> selected = resolveOperator(
          expr, OverloadedOperator::Assignment, receiver, targetType,
          expr.oper(), std::span<const SemanticType>(&valueType, 1),
          std::span<const ExprPtr>(&expr.value(), 1), false, std::nullopt,
          OperatorReceiverState{.place = targetPlace,
                                .mutableReceiver =
                                    receiverInfo.access == AccessMode::Mutable,
                                .info = receiverInfo});
      currentType = selected ? callExpressionType(selected->returnType)
                             : SemanticType::Unknown;
      return;
    }
  } else if (!valueAnalyzed) {
    valueType =
        simpleAssignment
            ? analyzeInitializer(expr.value(), targetType)
            : analyzeOperatorArgument(expr.value(), targetType,
                                      compoundOperator(expr.oper().kind));
  }
  if (simpleAssignment)
    validateAssignedRegions(expr, &symbol);
  // Captured text has an owner the local replacement machinery cannot name.
  // Preserve its separate escape restriction; ordinary direct local text
  // slots use the MIR dependency flow checked below.
  const bool textTarget =
      simpleAssignment && (targetType.kind == SemanticType::StringView ||
                           targetType.kind == SemanticType::CString);
  if (const auto targetView =
          simpleAssignment ? localTextView(symbol) : std::nullopt)
    noteLocalTextFlow(expr.value(), *targetView);
  else if (textTarget)
    noteLocalTextEscape(expr.value(), LocalTextEscapeKind::Storage,
                        "assigned into an existing binding");
  // A direct automatic text binding is a tracked value slot: MIR derives
  // replacement dependencies from each actual write and checks their owners
  // along every control-flow path. Reference referents, captures and persistent
  // storage do not acquire that permission merely because their text type
  // matches a local value.
  const bool trackedTextSlot =
      textTarget && !symbol.lambdaCapture && localTextView(symbol).has_value();
  // Recursive RHS analysis can merge short-circuit branch scopes and move
  // their Symbol storage. Re-resolve the assignment place before retaining
  // or comparing any pointer-backed SemanticPlace state.
  placeTarget = qualified ? resolveQualifiedPlaceSymbol(expr.path())
                          : resolvePlaceSymbol(expr.name());
  targetPlace =
      placeTarget == nullptr ? SemanticPlace{} : placeForSymbol(*placeTarget);
  const auto *moveCall = exprAs<Call>(expr.value().get());
  const bool explicitMove =
      moveCall != nullptr &&
      resolvedIntrinsicKind(*moveCall) == IntrinsicKind::Move &&
      moveCall->arguments().size() == 1;
  const Variable *movedSource =
      explicitMove ? movedVariable(moveCall->arguments().front()) : nullptr;
  const bool directSelfMove =
      movedSource != nullptr &&
      localSymbolKey(movedSource->name()) == localSymbolKey(expr.name());
  const bool directSelfPlace =
      samePlace(targetPlace, movedSourcePlace(expr.value()));
  if (directSelfMove || directSelfPlace) {
    report(expr.name(), "Cannot move a binding into itself.", "GTI-S2018");
  }
  if (!symbol.assignable) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2002", DiagnosticPhase::Semantics, expr.name(),
        symbol.lambdaCapture ? "Cannot assign to immutable lambda capture '" +
                                   expr.name().lexeme + "'."
                             : "Cannot assign to immutable binding '" +
                                   expr.name().lexeme + "'.");
    if (!symbol.declaration.lexeme.empty()) {
      diagnostic.related.push_back(
          {tokenSpan(symbol.declaration), "Binding declared here."});
    }
    diagnostic.hints.emplace_back(
        symbol.lambdaCapture && symbol.type.kind == SemanticType::Reference
            ? "A shared capture is read-only; use '[mut &name]' when the "
              "source permits exclusive mutable access."
        : symbol.lambdaCapture
            ? "A lambda capture is an immutable snapshot unless the capture "
              "list declares it '[mut name]'."
        : symbol.constant
            ? "A constant cannot be mutated; use separate mutable storage if a "
              "changing value is needed."
        : target.executionProfile == ExecutionProfile::Concurrent &&
                (symbol.bindingKind == SemanticBindingKind::GlobalVariable ||
                 symbol.bindingKind == SemanticBindingKind::StaticField)
            ? "Concurrent globals and static fields must stay immutable. Use "
              "local mutable storage or an immutable value with an approved "
              "atomic or mutex contract for synchronized mutation."
            : "Bindings are immutable by default; add 'mut' to the "
              "declaration if mutation is required.");
    diagnostics.emplace_back(std::move(diagnostic));
  } else if (symbol.ownerClass != 0 && !symbol.staticMember &&
             !receiverAllowsMutation(currentReceiverMutability)) {
    const std::optional<ResolvedFieldUse> root =
        receiverRestrictedField(expr.name(), symbol);
    if (!root || !reportReceiverRestrictedMutation(expr.name(), *root)) {
      report(expr.name(), "Cannot mutate through a read-only receiver.");
    }
  } else {
  }
  const bool valueAssignable =
      !simpleAssignment ||
      isOwnershipAssignment(targetType, valueType, expr.value(), targetPlace);
  if (simpleAssignment && !valueAssignable) {
    const bool ownerAssignment =
        isMoveOnlyOwnerType(targetType) && targetType == valueType;
    const auto *valueInfo = semanticModel.findExpression(*expr.value());
    const bool moving =
        valueInfo != nullptr && valueInfo->category == ValueCategory::Value;
    const auto assignmentTraits = typeTraits(targetType);
    const bool unavailableAssignment =
        targetType == valueType && targetType != SemanticType::Unknown &&
        (moving ? !assignmentTraits.moveAssignable
                : !assignmentTraits.copyAssignable);
    report(expressionToken(expr.value()),
           ownerAssignment
               ? (moving ? "Move assignment is unavailable for type '"
                         : "Cannot copy assign move-only type '") +
                     typeSpelling(targetType) + "'."
           : unavailableAssignment
               ? std::string(moving ? "Move" : "Copy") +
                     " assignment is unavailable for type '" +
                     typeSpelling(targetType) + "'."
               : "Cannot assign a value of type '" + typeSpelling(valueType) +
                     "' to '" + expr.name().lexeme + "' of type '" +
                     typeSpelling(targetType) + "'.",
           "GTI-S2003");
    if (ownerAssignment) {
      diagnostics.back().hints.emplace_back(
          !typeTraits(targetType).moveAssignable
              ? "This type does not support move assignment; initialize a "
                "new binding from an owned value instead."
              : "Move-only owners cannot be copied; use std::move(owner) "
                "to transfer ownership.");
    } else if (unavailableAssignment) {
      diagnostics.back().hints.emplace_back(
          "Initialize a new binding instead of replacing this value by "
          "assignment. A mutable binding does not add assignment operations "
          "to its type.");
    }
  }
  if (!simpleAssignment) {
    if (targetType.kind == SemanticType::RawPointer &&
        (expr.oper().kind == TokenKind::PLUS_EQUAL ||
         expr.oper().kind == TokenKind::MINUS_EQUAL) &&
        isInteger(valueType) && targetType.arguments.size() == 1 &&
        targetType.arguments.front() != SemanticType::Void &&
        !isCOpaqueHandleType(targetType.arguments.front()) &&
        symbol.assignable) {
      requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                    "Raw pointer arithmetic");
    }
    validateCompoundAssignment(expr.oper(), targetType, valueType,
                               expr.value().get());
  }
  if (simpleAssignment && symbol.assignable && valueAssignable &&
      !directSelfMove && !directSelfPlace && targetStateValid) {
    if (targetType.kind == SemanticType::Class ||
        targetType.kind == SemanticType::Array)
      invalidateRawPointerOrigins(targetPlace);
    assignRawPointerFields(targetPlace, expr.value().get());
    if (!qualified) {
      if (Symbol *target = resolveMutable(expr.name())) {
        // A local text slot adopts the provenance of its new value. MIR
        // tracks the exact loan; expression classification also needs to
        // know whether a later call can relay owner-dependent text.
        if (trackedTextSlot) {
          const auto *source = semanticModel.findExpression(*expr.value());
          target->retainsDependency =
              source && source->traits.containsBorrowedState;
          // MIR keeps an earlier value's loan on this binding.
          target->viewsOwnerText |= viewsOwnerText(expr.value().get());
        }
        if (tracksValueState(*target)) {
          const ValueState reinitializeStateBefore =
              targetPlace.projections.empty()
                  ? target->valueState
                  : projectedValueState(*target, targetPlace.projections);
          target->valueState = ValueState::Available;
          target->moveOrigins.clear();
          semanticModel.recordOwnershipEvent(
              expr, {.kind = OwnershipEventKind::Reinitialize,
                     .place = placeKey(placeForSymbol(*target)),
                     .before = reinitializeStateBefore,
                     .after = ValueState::Available});
        }
        reinitializePlace(placeForSymbol(*target));
        target->completeBorrowSet =
            target->type.kind != SemanticType::Reference &&
                    targetType == valueType
                ? retainedValueBorrowDependencySet(targetType, expr.value())
                : std::nullopt;
      }
    }
  }
  currentType = targetType;
}

auto SemanticVisitor::Impl::analyzeCollectionInitializer(
    const ArrayInitializer &expr, const SemanticType &target) -> void {
  const ClassInfo *owner = classInfo(target);
  const auto reject = [&](const Token &site, const std::string &message) {
    report(site, message, "GTI-S2092");
  };
  const auto select =
      [&](const std::string &name) -> std::optional<CallableCandidate> {
    if (owner == nullptr) {
      return std::nullopt;
    }
    const auto member = owner->members.find(name);
    if (member == owner->members.end() ||
        member->second.access != AccessModifier::Public) {
      return std::nullopt;
    }
    const Symbol symbol = substituteSymbol(member->second.symbol, target);
    if (symbol.overloads.size() != 1) {
      return std::nullopt;
    }
    const CallableCandidate &candidate = symbol.overloads.front();
    if (!candidate.staticMember || candidate.compilerPrivate ||
        candidate.declaration == nullptr ||
        candidate.bodyDeclaration()->body() == nullptr ||
        candidate.declaration->hasCLinkage() ||
        candidate.record().requiresUnsafe ||
        candidate.record().intrinsic != IntrinsicKind::None ||
        !candidate.record().genericParameters.empty() ||
        candidate.record().parameterPack ||
        candidate.requiredParameterCount != candidate.parameterTypes.size() ||
        candidate.returnType != target) {
      return std::nullopt;
    }
    return candidate;
  };
  const auto initialize = select("collection_init");
  const auto insert = select("collection_insert");
  if (!initialize || !insert ||
      initialize->parameterTypes !=
          std::vector<SemanticType>{SemanticType::UInt64} ||
      insert->parameterTypes.size() != 2 ||
      insert->parameterTypes.front() != target ||
      insert->parameterTypes.back().kind == SemanticType::Reference ||
      insert->parameterTypes.back().kind == SemanticType::Array ||
      containsBorrowedState(target) || !typeTraits(target).movable) {
    reject(expr.brace(),
           "Collection initialization requires public, non-overloaded static "
           "functions 'C collection_init(uint64_t count)' and "
           "'C collection_insert(C collection, T element)' with owned value "
           "parameters and no method-local generics or defaults.");
    currentType = SemanticType::Unknown;
    return;
  }
  // These are ordinary statically selected calls. Substitute owner arguments
  // above, then use the same constraint authority as an explicit call; an
  // unused constrained hook must not disable explicit container construction.
  for (const CallableCandidate *hook : {&*initialize, &*insert}) {
    if (const auto failure = firstRequirementFailure(hook->requirements)) {
      reportConstraintFailure(expr.brace(), *failure);
      diagnostics.back().related.push_back(
          {tokenSpan(hook->declaration->name()),
           "This collection initialization hook requires the constraint."});
      currentType = SemanticType::Unknown;
      return;
    }
  }
  const SemanticType elementType = insert->parameterTypes.back();
  if (elementType == SemanticType::Void ||
      elementType.kind == SemanticType::Lambda ||
      elementType.kind == SemanticType::FunctionItem ||
      containsBorrowedState(elementType)) {
    reject(expr.brace(), "Collection elements require scalar, class, or enum "
                         "values without stored borrow dependencies; expected "
                         "values and confined callables are not supported.");
    currentType = SemanticType::Unknown;
    return;
  }
  bool valid = true;
  for (const ExprPtr &element : expr.elements()) {
    const SemanticType actual = analyzeInitializer(element, elementType);
    if (actual == SemanticType::Unknown) {
      valid = false;
      continue;
    }
    if (actual != elementType ||
        !isOwnershipAssignable(elementType, actual, element)) {
      reject(expressionToken(element),
             "Cannot initialize collection element of type '" +
                 typeSpelling(elementType) + "' from '" + typeSpelling(actual) +
                 "'.");
      diagnostics.back().related.push_back(
          {tokenSpan(insert->declaration->parameters().back().name),
           "The collection protocol declares its element type here."});
      diagnostics.back().hints.emplace_back(
          actual == elementType && isMoveOnlyOwnerType(actual)
              ? "Transfer a named move-only element with std::move, or supply "
                "a fresh value."
              : "Elements require the exact declared type; convert explicitly "
                "when necessary.");
      valid = false;
    }
    if ((elementType.kind == SemanticType::StringView ||
         elementType.kind == SemanticType::CString) &&
        !isOwnerDependentTextExpression(element)) {
      noteLocalTextEscape(element, LocalTextEscapeKind::Storage,
                          "stored in a collection");
    }
  }
  if (valid) {
    semanticModel.recordCollection(expr, {.type = target,
                                          .elementType = elementType,
                                          .initialize = initialize->id,
                                          .insert = insert->id});
  }
  currentType = valid ? target : SemanticType::Unknown;
}

auto SemanticVisitor::Impl::visitArrayInitializerExpr(
    const ArrayInitializer &expr) -> void {
  if (contextualInitializerType &&
      contextualInitializerType->kind == SemanticType::Class) {
    analyzeCollectionInitializer(
        expr, selectExactClassSpecialization(*contextualInitializerType));
    return;
  }
  if (!contextualInitializerType ||
      contextualInitializerType->kind != SemanticType::Array ||
      contextualInitializerType->arguments.size() != 1) {
    for (const ExprPtr &element : expr.elements()) {
      analyze(element);
    }
    report(expr.brace(),
           "Array initializer requires a fixed array type from its context.",
           "GTI-S2015");
    currentType = SemanticType::Unknown;
    return;
  }

  const SemanticType arrayType = *contextualInitializerType;
  const SemanticType elementType = arrayType.arguments[0];
  if (expr.packedBytes()) {
    currentType = arrayType;
    return;
  }
  if (arrayType.arrayLengthParameterId == 0 && !expr.elements().empty() &&
      expr.elements().size() != arrayType.arrayLength) {
    report(expr.brace(),
           "Fixed array initializer provides " +
               std::to_string(expr.elements().size()) + " elements but '" +
               typeSpelling(arrayType) + "' requires exactly " +
               std::to_string(arrayType.arrayLength) + ".",
           "GTI-S2015");
  }
  if (expr.elements().empty() &&
      (arrayType.arrayLengthParameterId != 0 || arrayType.arrayLength != 0) &&
      !isDefaultInitializable(elementType)) {
    report(expr.brace(),
           "Empty initialization of '" + typeSpelling(arrayType) +
               "' requires a default-initializable element type.",
           "GTI-S2015");
  } else if (expr.elements().empty() && arrayType.arrayLengthParameterId == 0 &&
             arrayType.arrayLength != 0 &&
             fixedArrayClassLeafType(elementType).kind == SemanticType::Class) {
    // A multidimensional array element is itself a fixed array; the
    // construction that must be resolved is the leaf class element's.
    if (std::optional<ResolvedConstructionInfo> construction =
            resolveDefaultConstruction(fixedArrayClassLeafType(elementType))) {
      recordDefaultArgumentDependencies(construction->defaultArguments);
      semanticModel.recordArrayElementConstruction(expr,
                                                   std::move(*construction));
    } else {
      report(expr.brace(),
             "Empty initialization of '" + typeSpelling(arrayType) +
                 "' has no exact accessible default element constructor.",
             "GTI-S2015");
    }
  }

  for (const ExprPtr &element : expr.elements()) {
    const SemanticType valueType = analyzeInitializer(element, elementType);
    // MIR retains an aggregate's complete owner set (L-OWN-02 phase 4).
    if ((elementType.kind == SemanticType::StringView ||
         elementType.kind == SemanticType::CString) &&
        !isOwnerDependentTextExpression(element)) {
      noteLocalTextEscape(element, LocalTextEscapeKind::Storage,
                          "nested in a fixed array");
    }
    if (!isOwnershipAssignable(elementType, valueType, element)) {
      const auto *info = semanticModel.findExpression(*element);
      const bool move = info && info->category == ValueCategory::Value;
      if (elementType == valueType && info &&
          !(move ? info->traits.movable : info->traits.copyable)) {
        report(expressionToken(element),
               "Cannot " + std::string(move ? "move" : "copy") +
                   " array element of non-" + (move ? "movable" : "copyable") +
                   " type '" + typeSpelling(elementType) + "'.",
               "GTI-S2003");
        continue;
      }
      report(expressionToken(element),
             "Cannot initialize array element of type '" +
                 typeSpelling(elementType) + "' with a value of type '" +
                 typeSpelling(valueType) + "'.",
             "GTI-S2003");
    }
  }
  currentType = arrayType;
}

auto SemanticVisitor::Impl::visitBinaryExpr(const Binary &expr) -> void {
  if (expr.oper().kind == TokenKind::COMMA) {
    discardResult(expr.left());
    if (discardedResults.contains(&expr))
      discardResult(expr.right());
  }
  const auto [leftType, rightType] = analyzeBinaryOperands(expr);
  validateSequencedTransientLoans(expr.left(), expr.right(), expr.oper());
  if (expr.oper().kind == TokenKind::PLUS &&
      leftType == SemanticType::StringView &&
      analyzeStringViewAddition(expr, rightType)) {
    recordLiteralTextConcatenation(expr);
    return;
  }

  if (leftType == SemanticType::StringView &&
      rightType != SemanticType::Unknown &&
      analyzeStringViewComparison(expr, rightType))
    return;

  if (analyzePayloadEnumComparison(expr, leftType, rightType))
    return;

  // An existence-only requirement can establish an operand operation without
  // knowing its result yet. Do not turn a dependent comparison into a bool
  // proof (or a false incompatibility): concrete reanalysis must resolve both
  // operands and select/check the comparison before executable lowering.
  if ((leftType == SemanticType::Unknown ||
       rightType == SemanticType::Unknown) &&
      (expr.oper().kind == TokenKind::EQUAL_EQUAL ||
       expr.oper().kind == TokenKind::BANG_EQUAL ||
       expr.oper().kind == TokenKind::LESS ||
       expr.oper().kind == TokenKind::LESS_EQUAL ||
       expr.oper().kind == TokenKind::GREATER ||
       expr.oper().kind == TokenKind::GREATER_EQUAL)) {
    currentType = SemanticType::Unknown;
    return;
  }

  if ((expr.oper().kind == TokenKind::PLUS ||
       expr.oper().kind == TokenKind::MINUS) &&
      (leftType.kind == SemanticType::RawPointer ||
       rightType.kind == SemanticType::RawPointer)) {
    if ((leftType.kind == SemanticType::RawPointer &&
         rejectCOpaquePointeeOperation(leftType, expr.oper(),
                                       "raw-pointer arithmetic")) ||
        (rightType.kind == SemanticType::RawPointer &&
         rejectCOpaquePointeeOperation(rightType, expr.oper(),
                                       "raw-pointer arithmetic"))) {
      currentType = SemanticType::Unknown;
      return;
    }
    const auto validPointer = [&](const SemanticType &type) {
      return type.kind == SemanticType::RawPointer &&
             type.arguments.size() == 1 &&
             type.arguments.front() != SemanticType::Void;
    };
    // Only the unknown operand's diagnosed failure is dependent. An invalid
    // known pointee (void or opaque) still needs its independent diagnostic.
    // Incomplete/deferred Unknown types have no root identity.
    if (validPointer(leftType) || validPointer(rightType)) {
      for (const auto *operand : {expr.left().get(), expr.right().get()}) {
        const auto cause = requestSession.recoveryCauses.find(operand);
        const auto *info = semanticModel.findExpression(*operand);
        if (cause != requestSession.recoveryCauses.end() && info != nullptr &&
            info->type == SemanticType::Unknown) {
          requestSession.recoveryCauses.insert_or_assign(&expr, cause->second);
          currentType = SemanticType::Unknown;
          return;
        }
      }
    }
    if (expr.oper().kind == TokenKind::PLUS) {
      if (validPointer(leftType) && isInteger(rightType)) {
        requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                      "Raw pointer arithmetic");
        currentType = leftType;
        return;
      }
      if (isInteger(leftType) && validPointer(rightType)) {
        requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                      "Raw pointer arithmetic");
        currentType = rightType;
        return;
      }
    } else {
      if (validPointer(leftType) && isInteger(rightType)) {
        requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                      "Raw pointer arithmetic");
        currentType = leftType;
        return;
      }
      if (validPointer(leftType) && leftType == rightType) {
        requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                      "Raw pointer arithmetic");
        currentType = SemanticType::Int64;
        return;
      }
    }
    report(expr.oper(),
           "Raw pointer arithmetic requires a non-void pointer and an "
           "integer offset, or two identical pointers for subtraction.",
           "GTI-S2056");
    currentType = SemanticType::Unknown;
    return;
  }

  const std::optional<OverloadedOperator> sourceOperator =
      binaryOperator(expr.oper().kind);
  const bool constrainedOperator =
      sourceOperator && leftType.kind == SemanticType::TypeParameter &&
      hasSymbolicOperatorRequirement(
          *sourceOperator, leftType,
          std::span<const SemanticType>(&rightType, 1));
  if ((leftType.kind == SemanticType::Class || constrainedOperator) &&
      sourceOperator) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, *sourceOperator, expr.left(), leftType, expr.oper(),
        std::span<const SemanticType>(&rightType, 1),
        std::span<const ExprPtr>(&expr.right(), 1));
    if (selected && *sourceOperator == OverloadedOperator::NotEqual &&
        expr.oper().generated &&
        (selected->parameterTypes.size() != 1 ||
         (selected->parameterTypes.front() != rightType &&
          selected->parameterTypes.front() !=
              SemanticType::referenceTo(rightType, AccessMode::ReadOnly)))) {
      report(expr.oper(),
             "Range iterator operator!= must accept its sentinel by "
             "value or read-only reference.",
             "GTI-S2022");
    }
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    if (selected && *sourceOperator == OverloadedOperator::Plus)
      recordLiteralTextConcatenation(expr);
    return;
  }

  switch (expr.oper().kind) {
  case TokenKind::COMMA:
    currentType = rightType;
    return;
  case TokenKind::EQUAL_EQUAL:
  case TokenKind::BANG_EQUAL:
    if (!isComparable(leftType, rightType, expr.left().get(),
                      expr.right().get())) {
      report(expr.oper(), "Equality operands have incompatible types.");
    }
    currentType = SemanticType::Bool;
    return;
  case TokenKind::GREATER:
  case TokenKind::GREATER_EQUAL:
  case TokenKind::LESS:
  case TokenKind::LESS_EQUAL:
    requireOrdered(leftType, rightType, expr.oper());
    if (isInteger(leftType) && isInteger(rightType) &&
        numericResult(leftType, rightType, expr.left().get(),
                      expr.right().get()) == SemanticType::Unknown) {
      report(expr.oper(),
             "Signed and unsigned operands have no safe common type.");
    }
    currentType = SemanticType::Bool;
    return;
  case TokenKind::PLUS:
  case TokenKind::MINUS:
  case TokenKind::STAR:
  case TokenKind::SLASH:
    requireNumeric(leftType, rightType, expr.oper());
    currentType = numericResult(leftType, rightType, expr.left().get(),
                                expr.right().get());
    if (isInteger(leftType) && isInteger(rightType) &&
        currentType == SemanticType::Unknown) {
      report(expr.oper(),
             "Signed and unsigned operands have no safe common type.");
    }
    if (expr.oper().kind == TokenKind::SLASH && isIntegral(leftType) &&
        isIntegral(rightType)) {
      validateIntegerDivisor(expr.oper(), expr.right().get());
    }
    return;
  case TokenKind::PERCENT:
  case TokenKind::AMPERSAND:
  case TokenKind::CARET:
  case TokenKind::PIPE:
    requireInteger(leftType, rightType, expr.oper());
    if (!isIntegral(leftType) || !isIntegral(rightType)) {
      currentType = SemanticType::Unknown;
      return;
    }
    currentType = numericResult(leftType, rightType, expr.left().get(),
                                expr.right().get());
    if (isInteger(leftType) && isInteger(rightType) &&
        currentType == SemanticType::Unknown) {
      report(expr.oper(),
             "Signed and unsigned operands have no safe common type.");
    }
    if (expr.oper().kind == TokenKind::PERCENT) {
      validateIntegerDivisor(expr.oper(), expr.right().get());
    }
    return;
  case TokenKind::SHIFT_LEFT:
  case TokenKind::SHIFT_RIGHT:
    requireInteger(leftType, rightType, expr.oper());
    if (!isIntegral(leftType) || !isIntegral(rightType)) {
      currentType = SemanticType::Unknown;
      return;
    }
    currentType = promotedInteger(leftType);
    validateShiftCount(currentType, expr.right().get(), expr.oper());
    return;
  default:
    currentType = SemanticType::Unknown;
  }
}

auto SemanticVisitor::Impl::analyzeEmbedBytes(const Call &call,
                                              const Token &keyword) -> void {
  currentType = SemanticType::Unknown;
  const auto *argument = call.arguments().size() == 1
                             ? exprAs<LiteralExpr>(call.arguments()[0].get())
                             : nullptr;
  const auto *spelling =
      argument ? std::get_if<std::string>(&argument->value()) : nullptr;
  if (!spelling || !call.typeArguments().empty() ||
      !call.lifetimeArguments().empty() || call.capturedArguments()) {
    report(keyword, "embed_bytes requires exactly one string literal path.",
           "GTI-S2129");
    return;
  }

  // The source graph confers the file-input authority. A fabricated macro
  // token or a different path at the same origin cannot read the host.
  const auto *unit =
      sourceGraph ? sourceGraph->findUnit(
                        sourceGraph->sourceUnitForPath(keyword.source.text()))
                  : nullptr;
  const EmbeddedFile *file = nullptr;
  if (unit) {
    const auto found = std::lower_bound(
        unit->embeddedFiles.begin(), unit->embeddedFiles.end(),
        keyword.position, [](const EmbeddedFile &input, std::size_t position) {
          return input.keyword.position < position;
        });
    if (found != unit->embeddedFiles.end() &&
        found->keyword.position == keyword.position &&
        found->spelling == *spelling)
      file = &*found;
  }
  if (!file || !file->bytes) {
    report(argument->token(),
           file ? file->error
                : "embed_bytes requires a path written directly at this source "
                  "site.",
           "GTI-S2129");
    return;
  }
  if (!arraySpanFactory()) {
    report(keyword, "Import std.span to use embed_bytes.", "GTI-S2129");
    return;
  }

  // Reuse the ordinary checked array-to-span call, including the borrow
  // from immutable static storage and the constexpr evaluation path.
  auto member = keyword;
  member.kind = TokenKind::IDENTIFIER;
  member.sourceLength = static_cast<std::uint32_t>(keyword.lexeme.size());
  member.lexeme = "as_span";
  member.generated = true;
  auto dot = member;
  dot.kind = TokenKind::DOT;
  dot.lexeme = ".";
  auto callee =
      std::make_unique<Get>(std::make_unique<Variable>(file->storageName()),
                            std::move(dot), std::move(member));
  auto alias = std::make_shared<Call>(std::move(callee), std::vector<TypeRef>{},
                                      call.paren(), ExprList{});
  const Expr &target = semanticModel.recordExpressionAlias(call, alias);
  currentType = analyze(target);
  if (currentType != SemanticType::Unknown)
    semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                    .span = tokenSpan(keyword),
                                    .kind = SemanticOccurrenceKind::Expression,
                                    .roles = OccurrenceRole::Call,
                                    .name = keyword.lexeme,
                                    .type = currentType,
                                    .traits = typeTraits(currentType)});
}

auto SemanticVisitor::Impl::visitCallExpr(const Call &expr) -> void {
  // Once the call is analyzed, its arguments meet the regions its explicit
  // region arguments or its receiver's written element type give them.
  struct CallRegionCoercions {
    Impl &self;
    const Call &call;
    ~CallRegionCoercions() { self.validateCallRegionCoercions(call); }
  } regionCoercions{*this, expr};
  if (const auto *callee = exprAs<Variable>(expr.callee().get());
      callee && callee->name().kind == TokenKind::EMBED_BYTES) {
    analyzeEmbedBytes(expr, callee->name());
    return;
  }
  if (expr.capturedArguments() && analyzeCapturedCall(expr))
    return;
  if (analyzeMacroCall(expr, macroStatementCall == &expr ? macroStatementContext
                                                         : nullptr))
    return;
  noteImmediateTaskArguments(expr);
  if (analyzeOwnedAsyncCall(expr))
    return;
  // How this call's result is used decides an accessor pair below; read it
  // before any child analysis supplies its own contexts.
  const std::optional<ResultUse> callUse = resultUseFor(expr);
  const bool immediateReceiver = immediateCallReceiver == &expr;
  struct RestoreImmediateReceiver {
    const Call *&slot;
    const Call *previous;
    ~RestoreImmediateReceiver() { slot = previous; }
  } restoreImmediate{immediateCallReceiver, immediateCallReceiver};
  immediateCallReceiver = directCall(expr.callee());
  if (const auto *member = exprAs<Get>(expr.callee().get());
      member != nullptr && member->access().kind == TokenKind::DOT)
    immediateCallReceiver = directCall(member->object());
  // In factory(callback)(args), only each call's own callee is a callee-name
  // context. Its arguments remain values, including exact function items.
  struct RestoreCalleeContext {
    bool &flag;
    bool previous;
    ~RestoreCalleeContext() { flag = previous; }
  } restoreCalleeContext{analyzingCallCallee, analyzingCallCallee};
  analyzingCallCallee = false;
  if (!constexprForFrames.empty() &&
      constexprForFrames.back().initializer == &expr) {
    // The generated `constexpr for` element initializer: default-construct
    // the current element in place of the synthesized callee.
    analyzeTypeParameterCall(expr, constexprForFrames.back().element);
    return;
  }
  if (designatedMoves.contains(&expr)) {
    analyzeMoveCall(expr, nullptr, immediateReceiver);
    return;
  }
  if (const auto enumerator = payloadEnumeratorForCallee(expr.callee())) {
    analyzePayloadConstruction(expr, *enumerator);
    return;
  }
  // Syntax capabilities use ordinary exact signature/argument checking. Only
  // their execution is intrinsic, under the explicit procedural MIR profile.
  if (const std::optional<CallableCandidate> intrinsic =
          intrinsicCandidate(expr.callee());
      intrinsic && !syntaxIntrinsic(intrinsic->record().intrinsic)) {
    if (intrinsic->record().intrinsic == IntrinsicKind::Move) {
      analyzeMoveCall(expr, &*intrinsic, immediateReceiver);
    } else {
      analyzeIntrinsicCall(expr, *intrinsic);
    }
    return;
  }
  if (const auto *callee = exprAs<Variable>(expr.callee().get())) {
    if (const std::optional<SemanticType> target =
            resolveTypeParameter(NamePath(callee->name()))) {
      analyzeTypeParameterCall(expr, *target);
      return;
    }
  }
  if (const std::optional<ResolvedTypeAlias> alias =
          typeAliasForCallee(expr.callee())) {
    const RegisteredTypeAlias &declaration = typeAliases[alias->id - 1];
    if (declaration.resolution != TypeAliasResolution::Resolved) {
      for (const ExprPtr &argument : expr.arguments()) {
        analyze(argument);
      }
      currentType = SemanticType::Unknown;
      return;
    }
    if (!validateTypeAliasAccess(*alias, expressionToken(expr.callee()))) {
      for (const ExprPtr &argument : expr.arguments()) {
        analyze(argument);
      }
      currentType = SemanticType::Unknown;
      return;
    }
    if (const auto *variable = exprAs<Variable>(expr.callee().get()))
      recordTypeUse(TypeRef(NamePath(variable->name())));
    else if (const auto *qualified = exprAs<QualifiedName>(expr.callee().get()))
      recordTypeUse(TypeRef(qualified->name()));
    if (alias->type.kind == SemanticType::TypeParameter) {
      analyzeTypeParameterCall(expr, alias->type);
      return;
    }
    if (!expr.typeArguments().empty()) {
      for (const TypeRef &argument : expr.typeArguments()) {
        validateType(argument);
      }
      report(expr.paren(),
             "Type alias '" + alias->qualifiedName +
                 "' does not take generic arguments.",
             "GTI-S2030");
    }
    if (isNumeric(alias->type) || alias->type == SemanticType::Char ||
        alias->type.kind == SemanticType::RawPointer) {
      analyzeAliasConversion(expr, alias->type, alias->qualifiedName);
      return;
    }

    ContextualCallArguments argumentAnalysis = analyzeContextualCallArguments(
        expr.arguments(),
        constructorArgumentResultUses(alias->type, expr.arguments().size()));
    std::vector<SemanticType> &argumentTypes = argumentAnalysis.types;
    if (alias->type.kind == SemanticType::Class) {
      // An alias constructs exactly as its class's own name does.
      const bool contextualArrayTail =
          resumeDeferredConstructorArguments(expr, argumentAnalysis);
      if (expr.arguments().size() == 1 && !contextualArrayTail &&
          analyzeExplicitConversion(expr, expr.arguments().front(),
                                    argumentTypes.front(), alias->type,
                                    expr.paren())) {
        return;
      }
      analyzeConstructorCall(expr, alias->type.classId, alias->type.arguments,
                             alias->type.valueArguments, argumentTypes,
                             expr.arguments(), expr.paren());
    } else {
      report(expressionToken(expr.callee()),
             "Type alias '" + alias->qualifiedName +
                 "' does not name a constructible class, numeric, character or "
                 "raw "
                 "pointer type.",
             "GTI-S2030");
      currentType = SemanticType::Unknown;
    }
    return;
  }
  // `C<X>::operation(...)`: through a requirement it is analyzed here; for a
  // concrete X it is an ordinary call to the selected block's function.
  std::optional<ProtocolOperationTarget> protocolTarget;
  if (const auto *qualified = exprAs<QualifiedName>(expr.callee().get());
      qualified != nullptr && qualified->ownerType()) {
    if (const std::optional<ConceptId> protocol =
            protocolConceptOwner(*qualified->ownerType(), currentNamespace)) {
      if (analyzeProtocolOperationCall(expr, *qualified, *protocol)) {
        return;
      }
      protocolTarget = protocolOperationTarget(*qualified);
    }
  }
  const bool enclosingCallCallee = analyzingCallCallee;
  analyzingCallCallee = true;
  SemanticType calleeType = SemanticType::Unknown;
  {
    // A member call's receiver is used through that member: a receiver that
    // is itself an accessor call selects its form from the member's needs.
    std::optional<ResultUseScope> receiverUse;
    if (const auto *member = exprAs<Get>(expr.callee().get());
        member != nullptr && member->access().kind != TokenKind::ARROW &&
        consultsResultUse(member->object().get()))
      receiverUse.emplace(
          *this, member->object().get(),
          prependResultUseStep({.kind = ResultUseStep::Kind::Member,
                                .name = member->name().lexeme},
                               callUse),
          callUse ? callUse->top : ResultUseAccess::Unknown);
    // Through `p->member`, the member's needs select the `operator->` step,
    // which the callee itself resolves.
    else if (member != nullptr && member->access().kind == TokenKind::ARROW)
      receiverUse.emplace(
          *this, member,
          prependResultUseStep({.kind = ResultUseStep::Kind::Member,
                                .name = member->name().lexeme},
                               callUse),
          callUse ? callUse->top : ResultUseAccess::Unknown, true);
    calleeType = analyze(expr.callee());
  }
  analyzingCallCallee = enclosingCallCallee;

  // A reflected invocation aliases the whole call before analyzing its
  // runtime inputs. Analyzing the written inputs first and their checked
  // aliases again would consume a moved receiver twice.
  if (const auto *member = exprAs<Get>(expr.callee().get());
      member != nullptr && member->name().lexeme == "invoke") {
    if (const SemanticType *objectType =
            semanticModel.findType(*member->object());
        objectType != nullptr && objectType->kind == SemanticType::Class &&
        objectType->classId != 0 && objectType->classId <= classes.size() &&
        classInfo(objectType->classId).compilerType ==
            CompilerTypeKind::MetaMethod) {
      analyzeMetaMethodInvoke(expr, *member, *objectType);
      return;
    }
  }

  // An argument is used as the parameters at its position declare. Only an
  // argument that can be an accessor's result needs them.
  std::vector<std::optional<ResultUseStep>> argumentUses;
  std::optional<ResolvedClassArguments> constructorArguments;
  if (calleeType.kind == SemanticType::TypeName) {
    constructorArguments = resolveClassArguments(
        calleeType.classId, expr.typeArguments(), expr.paren());
    argumentUses = constructorArgumentResultUses(
        SemanticType::classType(calleeType.classId, constructorArguments->types,
                                constructorArguments->values),
        expr.arguments().size());
  } else if ((calleeType == SemanticType::Function ||
              calleeType.kind == SemanticType::Lambda ||
              calleeType.kind == SemanticType::FunctionItem ||
              calleeType.kind == SemanticType::NativeFunction) &&
             std::any_of(expr.arguments().begin(), expr.arguments().end(),
                         [&](const ExprPtr &argument) {
                           return consultsResultUse(argument.get()) ||
                                  (calleeType == SemanticType::Function &&
                                   isDesignatedArgument(argument));
                         }))
    argumentUses = argumentResultUses(
        expr, calleeType,
        calleeType != SemanticType::Function ? std::nullopt
        : protocolTarget ? std::optional<Symbol>(protocolTarget->symbol)
                         : resolveExpressionSymbol(expr.callee()));
  ContextualCallArguments argumentAnalysis =
      analyzeContextualCallArguments(expr.arguments(), argumentUses);
  std::vector<SemanticType> &argumentTypes = argumentAnalysis.types;

  if (const auto *member = exprAs<Get>(expr.callee().get())) {
    const SemanticType *objectType = semanticModel.findType(*member->object());
    if (objectType != nullptr && objectType->kind == SemanticType::Class &&
        objectType->classId != 0 && objectType->classId <= classes.size()) {
      const CompilerTypeKind metaObject =
          classInfo(objectType->classId).compilerType;
      if (metaObject == CompilerTypeKind::MetaField &&
          (member->name().lexeme == "get" ||
           member->name().lexeme == "get_mut")) {
        analyzeMetaFieldAccess(expr, *member, *objectType,
                               member->name().lexeme == "get_mut");
        return;
      }
      if ((metaObject == CompilerTypeKind::MetaField ||
           metaObject == CompilerTypeKind::MetaType) &&
          member->name().lexeme == "attribute") {
        analyzeMetaAttributeAccess(expr, *member, *objectType,
                                   metaObject == CompilerTypeKind::MetaType);
        return;
      }
      if (metaObject == CompilerTypeKind::MetaField &&
          member->name().lexeme == "default_value") {
        analyzeMetaFieldDefault(expr, *member, *objectType);
        return;
      }
    }
  }

  if (calleeType.kind == SemanticType::NativeFunction) {
    if (argumentAnalysis.hasDeferred()) {
      const auto parameters = calleeType.nativeFunctionParameterTypes();
      if (!finishContextualCallArguments(
              std::vector<SemanticType>(parameters.begin(), parameters.end()),
              expr.arguments(), argumentAnalysis, expr.paren(),
              "Native function pointer")) {
        currentType = SemanticType::Unknown;
        return;
      }
    }
    {
      const auto parameters = calleeType.nativeFunctionParameterTypes();
      adoptFittingContextualIntegerLiteralArguments(
          std::vector<SemanticType>(parameters.begin(), parameters.end()),
          expr.arguments(), argumentTypes, &argumentAnalysis.deferred);
    }
    analyzeNativeIndirectCall(expr, calleeType, argumentTypes);
    return;
  }

  if (calleeType.kind == SemanticType::Lambda) {
    if (argumentAnalysis.hasDeferred()) {
      std::vector<SemanticType> parameters(
          calleeType.lambdaParameterTypes().begin(),
          calleeType.lambdaParameterTypes().end());
      if (!finishContextualCallArguments(parameters, expr.arguments(),
                                         argumentAnalysis, expr.paren(),
                                         "Lambda")) {
        currentType = SemanticType::Unknown;
        return;
      }
    }
    // A previous specialization cannot set a later literal's width.
    auto parameters =
        std::vector<SemanticType>(calleeType.lambdaParameterTypes().begin(),
                                  calleeType.lambdaParameterTypes().end());
    if (const auto *info = lambdaCallRecord(calleeType))
      for (std::size_t i = 0;
           i < std::min(parameters.size(), info->inferredParameters.size());
           ++i)
        if (info->inferredParameters[i])
          parameters[i] = SemanticType::Unknown;
    adoptFittingContextualIntegerLiteralArguments(parameters, expr.arguments(),
                                                  argumentTypes,
                                                  &argumentAnalysis.deferred);
    analyzeLambdaCall(expr, calleeType, argumentTypes);
    return;
  }

  if (calleeType.kind == SemanticType::FunctionItem) {
    if (argumentAnalysis.hasDeferred()) {
      std::vector<SemanticType> parameters(
          calleeType.functionItemParameterTypes().begin(),
          calleeType.functionItemParameterTypes().end());
      if (!finishContextualCallArguments(parameters, expr.arguments(),
                                         argumentAnalysis, expr.paren(),
                                         "Function item")) {
        currentType = SemanticType::Unknown;
        return;
      }
    }
    adoptFittingContextualIntegerLiteralArguments(
        std::vector<SemanticType>(
            calleeType.functionItemParameterTypes().begin(),
            calleeType.functionItemParameterTypes().end()),
        expr.arguments(), argumentTypes, &argumentAnalysis.deferred);
    analyzeFunctionItemCall(expr, calleeType, argumentTypes);
    return;
  }

  SemanticType deferredCalleeType = calleeType;
  if (deferredCalleeType.kind == SemanticType::Reference &&
      deferredCalleeType.arguments.size() == 1) {
    SemanticType referent = deferredCalleeType.arguments.front();
    deferredCalleeType = std::move(referent);
  }
  if (deferredCalleeType.kind == SemanticType::TypeParameter) {
    if (argumentAnalysis.hasDeferred()) {
      for (std::size_t index = 0; index < expr.arguments().size(); ++index) {
        if (!argumentAnalysis.deferred[index])
          continue;
        const ExprPtr &argument = expr.arguments()[index];
        if (isContextualArrayArgument(argument)) {
          report(expressionToken(argument),
                 "A brace argument requires a callable with a concrete fixed-"
                 "array parameter signature.",
                 "GTI-S2015");
          currentType = SemanticType::Unknown;
          return;
        }
        // The open receiver does not supply an argument type. Record a
        // result-inference obligation for direct nested callable producers,
        // then resolve the complete composition in concrete semantics. Do
        // not guess the inner result from the enclosing return type.
        argumentTypes[index] = isContextualCallableResultArgument(argument)
                                   ? analyzeExpectedCallableResult(
                                         argument, SemanticType::Unknown, true)
                                   : analyze(argument);
      }
    }
    analyzeDeferredCallableCall(expr, deferredCalleeType, argumentTypes);
    return;
  }

  if (calleeType.kind == SemanticType::Class) {
    if (std::any_of(expr.arguments().begin(), expr.arguments().end(),
                    [&](const ExprPtr &argument) {
                      return isContextualArrayArgument(argument) ||
                             isContextualNativeFunctionArgument(argument);
                    })) {
      report(expr.paren(),
             "Contextual brace arguments are not yet available through "
             "operator(); use a named function or constructor with an "
             "exact fixed-array parameter.",
             "GTI-S2015");
      currentType = SemanticType::Unknown;
      return;
    }
    if (!expr.typeArguments().empty()) {
      for (const TypeRef &argument : expr.typeArguments()) {
        validateType(argument);
      }
      report(expr.paren(),
             "operator() calls do not take explicit type arguments.",
             "GTI-S2022");
    }
    const CallableParameterContract *contract =
        callableParameterContract(expr.callee());
    const std::optional<CallableBoundary> boundary =
        contract == nullptr ? std::nullopt : std::optional{contract->boundary};
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, OverloadedOperator::Call, expr.callee(), calleeType, expr.paren(),
        argumentTypes, expr.arguments(), false, boundary, std::nullopt, false,
        false, &argumentAnalysis);
    const bool valid =
        selected && validateCallableReturn(expr, selected->returnType) &&
        validateCallableCapability(
            expr, callableInvocationCapability(selected->receiverMutability));
    if (valid && selected->declaration != nullptr)
      validateReceiverCallRegions(*expr.callee(), *selected->declaration,
                                  expr.arguments(), expr.paren());
    currentType = valid ? callExpressionType(selected->returnType)
                        : SemanticType::Unknown;
    return;
  }

  if (calleeType.kind == SemanticType::TypeName) {
    const ResolvedClassArguments &genericArguments = *constructorArguments;
    // A computed compiler type (`std::meta::field_type<T, I>`) may denote a
    // scalar once its arguments are concrete; the call is then the explicit
    // conversion that scalar's own name would spell.
    const SemanticType constructed = selectExactClassSpecialization(
        SemanticType::classType(calleeType.classId, genericArguments.types,
                                genericArguments.values));
    if (constructed.kind == SemanticType::Class && constructed.classId != 0 &&
        constructed.classId <= classes.size() &&
        containsOpenTypeParameter(constructed)) {
      // A computed type whose arguments are still open denotes nothing yet;
      // concrete reanalysis resolves the call once it does.
      switch (classInfo(constructed.classId).compilerType) {
      case CompilerTypeKind::MetaFieldType:
      case CompilerTypeKind::MetaPayloadType:
      case CompilerTypeKind::MetaParameterType:
      case CompilerTypeKind::MetaConstructorParameterType:
      case CompilerTypeKind::MetaReturnType:
      case CompilerTypeKind::MetaCallableSignature:
      case CompilerTypeKind::MetaCallableReturnType:
      case CompilerTypeKind::MetaListFirst:
      case CompilerTypeKind::MetaListRest:
        currentType = constructed;
        return;
      default:
        break;
      }
    }
    if (constructed != SemanticType::Unknown &&
        constructed.kind != SemanticType::Class &&
        !containsOpenTypeParameter(constructed)) {
      const std::optional<Token> target =
          builtinTypeToken(constructed, expr.paren());
      if (!target || expr.arguments().size() != 1) {
        report(expr.paren(),
               "'" + typeSpelling(constructed) +
                   "' is not a class type; a call constructs a class or "
                   "converts one value to a numeric type.",
               "GTI-S2014");
        currentType = SemanticType::Unknown;
        return;
      }
      auto conversion = std::make_shared<Conversion>(
          TypeRef(*target), expr.paren(), cloneExpr(*expr.arguments().front()));
      synthesizedExpressions.push_back(conversion);
      const Expr &alias = semanticModel.recordExpressionAlias(expr, conversion);
      currentType = analyze(alias);
      return;
    }
    const bool contextualArrayTail =
        resumeDeferredConstructorArguments(expr, argumentAnalysis);
    // `Target(source)` converts through a conversion operator of the source
    // when it declares one to exactly the target.
    if (expr.arguments().size() == 1 && !contextualArrayTail &&
        analyzeExplicitConversion(expr, expr.arguments().front(),
                                  argumentTypes.front(), constructed,
                                  expr.paren())) {
      return;
    }
    analyzeConstructorCall(expr, calleeType.classId, genericArguments.types,
                           genericArguments.values, argumentTypes,
                           expr.arguments(), expr.paren());
    return;
  }

  std::optional<Symbol> callee =
      protocolTarget ? std::optional<Symbol>(protocolTarget->symbol)
                     : resolveExpressionSymbol(expr.callee());
  const std::size_t genericDiagnosticStart = diagnostics.size();
  std::vector<SemanticType> explicitTypeArguments;
  explicitTypeArguments.reserve(expr.typeArguments().size());
  std::vector<CompileTimeValue> explicitValueArguments;
  explicitValueArguments.reserve(expr.typeArguments().size());
  bool sawExplicitValueArgument = false;
  std::size_t explicitArgumentIndex = 0;
  for (const TypeRef &argument : expr.typeArguments()) {
    // The target's parameter kind is authoritative. In particular a runtime
    // identifier in a value slot is a failed constant, not an unknown type.
    const bool targetRequiresValue =
        callee && !callee->overloads.empty() &&
        std::all_of(callee->overloads.begin(), callee->overloads.end(),
                    [&](const CallableCandidate &candidate) {
                      const auto &parameters =
                          candidate.record().genericParameters;
                      return explicitArgumentIndex < parameters.size() &&
                             parameters[explicitArgumentIndex].value;
                    });
    ++explicitArgumentIndex;
    std::optional<CompileTimeValue> value;
    if (targetRequiresValue ||
        argument.genericArgumentSyntax == GenericArgumentSyntax::Value ||
        (argument.genericArgumentSyntax ==
             GenericArgumentSyntax::UnresolvedIdentifier &&
         (value = genericValueArgument(argument)).has_value())) {
      sawExplicitValueArgument = true;
      if (!value) {
        value = genericValueArgument(argument);
      }
      if (!value) {
        if (!reportGenericValueArgumentFailure(
                argument, "Function value generic argument")) {
          report(argument.name.last(),
                 "A function value generic argument must be an in-scope "
                 "uint64_t compile-time value.",
                 "GTI-S2026");
        }
        explicitValueArguments.emplace_back();
      } else {
        explicitValueArguments.emplace_back(*value);
        if (argument.genericValueExpression) {
          recordArrayExtentUses(*argument.genericValueExpression);
        } else if (argument.name.last().kind == TokenKind::IDENTIFIER) {
          recordGenericParameterUse(argument.name.last(), *value,
                                    OccurrenceRole::Read);
        }
      }
      continue;
    }
    if (sawExplicitValueArgument) {
      report(argument.name.last(),
             "Explicit generic type arguments must appear before value "
             "arguments.",
             "GTI-S2026");
    }
    validateType(argument);
    const SemanticType argumentType = typeOf(argument);
    explicitTypeArguments.emplace_back(argumentType);
  }
  if (protocolTarget) {
    // The block's parameters, bound by the concept argument's pattern.
    explicitTypeArguments = protocolTarget->typeArguments;
  }
  const bool hasExplicitGenericArguments =
      !explicitTypeArguments.empty() || !explicitValueArguments.empty();
  if (hasErrorDiagnostics(
          std::span(diagnostics).subspan(genericDiagnosticStart))) {
    currentType = SemanticType::Unknown;
    return;
  }

  if (const auto *member = exprAs<Get>(expr.callee().get())) {
    // `->` designates the place its one checked access step returns, so a
    // builtin or required member is looked up on that place's type exactly
    // as `.` looks it up on the written object. A rejected step has already
    // been diagnosed by the callee's analysis.
    const SemanticType receiverType =
        member->access().kind == TokenKind::ARROW &&
                calleeType == SemanticType::Unknown
            ? SemanticType::Unknown
            : memberAccessObjectType(*member);
    if (containsOpenTypeParameter(receiverType)) {
      if (const auto result = symbolicMemberReturnType(
              receiverType, member->name().lexeme, true)) {
        std::optional<ExpandedStructuralRequirement> selected;
        bool ambiguous = false;
        const bool moved = isExplicitMoveReceiver(member->object());
        for (const auto &requirement : activeStructuralRequirements()) {
          if (requirement.kind != StructuralConstraintKind::ReadMember ||
              requirement.memberName != member->name().lexeme ||
              requirement.arguments.size() != argumentTypes.size() + 2 ||
              requirement.arguments[0] != receiverType ||
              requirement.consumingOperands.has_value() != moved ||
              (moved && member->access().kind != TokenKind::DOT) ||
              (requirement.mutableReceiver &&
               !memberReceiverIsMutable(*member)))
            continue;
          bool matches = true;
          for (std::size_t index = 0; index < argumentTypes.size(); ++index) {
            if (requirement.consumingOperands &&
                (requirement.arguments[index + 2] != argumentTypes[index] ||
                 (*requirement.consumingOperands)[index] !=
                     isExplicitMoveReceiver(expr.arguments()[index]))) {
              matches = false;
              break;
            }
            matches &= callArgumentMatches(requirement.arguments[index + 2],
                                           argumentTypes[index],
                                           expr.arguments()[index]);
          }
          if (!matches)
            continue;
          if (selected && selected->mutableReceiver &&
              !requirement.mutableReceiver)
            continue;
          if (selected && !selected->mutableReceiver &&
              requirement.mutableReceiver)
            selected.reset();
          if (selected && (selected->arguments != requirement.arguments ||
                           selected->borrowSource != requirement.borrowSource))
            ambiguous = true;
          if (selected && selected->arguments == requirement.arguments &&
              !selected->requiresUnsafe && requirement.requiresUnsafe)
            continue;
          selected = requirement;
        }
        if (hasExplicitGenericArguments || !selected || ambiguous) {
          report(expr.paren(),
                 "Call does not match the required member signature or "
                 "receiver access.",
                 "GTI-S2029");
          currentType = SemanticType::Unknown;
          return;
        }
        if (selected->requiresUnsafe) {
          requireUnsafe(expr, UnsafeOperationKind::DeclaredUnsafeCall,
                        expr.paren(), "Calling an unsafe required member");
        }
        ResolvedCallInfo resolved{
            .provisionalRequirement = true,
            .returnType = selected->arguments[1],
            .parameterTypes = std::vector<SemanticType>(
                selected->arguments.begin() + 2, selected->arguments.end()),
            .receiverMode = moved ? CallReceiverMode::Consuming
                            : selected->mutableReceiver
                                ? CallReceiverMode::MutablePlace
                                : CallReceiverMode::ReadOnlyPlace};
        if (selected->borrowSource) {
          resolved.borrowOrigin = *selected->borrowSource == 0
                                      ? BorrowOriginKind::Receiver
                                      : BorrowOriginKind::Argument;
          resolved.borrowArgument =
              *selected->borrowSource == 0 ? 0 : *selected->borrowSource - 2;
          resolved.borrowAccess = resolved.returnType.referenceAccess;
          // A borrow-carrying value result is described by the same call
          // facts a concrete carrier-returning call publishes: its access is
          // its stored references', and an argument origin names the
          // argument whose dependencies the value retains. The carrier's
          // stored references are resolved by now, unlike when the concept
          // was declared, so its access is checked against the origin here.
          if (resolved.returnType.kind != SemanticType::Reference) {
            const auto paths = storedReferencePaths(resolved.returnType);
            resolved.borrowAccess =
                std::any_of(paths.begin(), paths.end(),
                            [](const StoredReferencePath &path) {
                              return path.reference.referenceAccess ==
                                     AccessMode::Mutable;
                            })
                    ? AccessMode::Mutable
                    : AccessMode::ReadOnly;
            const bool mutableOrigin =
                *selected->borrowSource == 0
                    ? selected->mutableReceiver
                    : selected->arguments[*selected->borrowSource]
                              .referenceAccess == AccessMode::Mutable;
            if (resolved.borrowAccess == AccessMode::Mutable &&
                !mutableOrigin) {
              report(expr.paren(),
                     "The required borrow-carrying result grants mutable "
                     "access, but its borrow origin is read-only.",
                     "GTI-S2029");
              currentType = SemanticType::Unknown;
              return;
            }
            if (resolved.borrowOrigin == BorrowOriginKind::Argument)
              resolved.borrowArguments = {resolved.borrowArgument};
          }
        }
        semanticModel.record(expr, std::move(resolved));
        currentType = callExpressionType(selected->arguments[1]);
        return;
      }
    }
    if (receiverType.kind == SemanticType::TypeParameter) {
      const bool generatedRangeEndpoint =
          member->name().generated && (member->name().lexeme == "begin" ||
                                       member->name().lexeme == "begin_mut" ||
                                       member->name().lexeme == "end");
      const std::optional<SemanticType> result =
          symbolicRangeMemberReturnType(receiverType, member->name().lexeme);
      if (result && generatedRangeEndpoint) {
        if (hasExplicitGenericArguments) {
          report(expr.paren(),
                 "Structural range members do not take generic arguments.",
                 "GTI-S2029");
        }
        if (!argumentTypes.empty()) {
          report(expr.paren(), "Structural range members take no arguments.",
                 "GTI-S2029");
        }
        const bool borrowedEndpoint = member->name().lexeme == "begin" ||
                                      member->name().lexeme == "begin_mut";
        const bool mutableEndpoint = member->name().lexeme == "begin_mut";
        semanticModel.record(
            expr,
            ResolvedCallInfo{
                .returnType = *result,
                .borrowOrigin = borrowedEndpoint ? BorrowOriginKind::Receiver
                                                 : BorrowOriginKind::None,
                .borrowAccess = mutableEndpoint ? AccessMode::Mutable
                                                : AccessMode::ReadOnly,
                .receiverMode = mutableEndpoint
                                    ? CallReceiverMode::MutablePlace
                                    : CallReceiverMode::ReadOnlyPlace});
        currentType = *result;
        return;
      }
    }
    if (receiverType.kind == SemanticType::Array) {
      if (hasExplicitGenericArguments) {
        report(expr.paren(),
               "Fixed array member functions do not take generic arguments.");
      }
      analyzeArrayMemberCall(expr, *member, argumentTypes, expr.paren());
      return;
    }
    if (receiverType.kind == SemanticType::StringView) {
      if (hasExplicitGenericArguments) {
        report(expr.paren(),
               "String-view member functions do not take generic arguments.",
               "GTI-S2035");
      }
      analyzeStringViewMemberCall(expr, *member, argumentTypes, expr.paren());
      return;
    }
  }

  if (calleeType != SemanticType::Unknown &&
      calleeType != SemanticType::Function) {
    report(expr.paren(), "Can only call functions.");
    currentType = SemanticType::Unknown;
    return;
  }
  if (!callee || callee->type != SemanticType::Function ||
      callee->overloads.empty()) {
    currentType = SemanticType::Unknown;
    return;
  }

  if (applyRequiredFreeCall(expr, argumentTypes, *callee))
    return;

  if (hasPackExpansion(argumentTypes) &&
      std::none_of(callee->overloads.begin(), callee->overloads.end(),
                   [](const CallableCandidate &candidate) {
                     return candidate.record().parameterPack;
                   })) {
    analyzeFixedPackForwardingCall(expr, *callee, argumentTypes,
                                   hasExplicitGenericArguments);
    return;
  }

  if (callee->overloads.size() == 1) {
    const CallableCandidate &candidate = callee->overloads.front();
    CallableCandidate resolved = candidate;
    const std::size_t contextualDiagnostics = diagnostics.size();
    bool valid = contextualizeFunctionItemArguments(
        candidate, explicitTypeArguments, explicitValueArguments,
        expr.arguments(), argumentAnalysis, true);
    if (!valid && diagnostics.size() != contextualDiagnostics) {
      // Context selection already owns this failure. A function item's type
      // has no source spelling, so a subsequent request to write F explicitly
      // is neither an independent error nor an actionable repair.
      currentType = SemanticType::Unknown;
      return;
    }
    valid = applyFunctionTypeArguments(
                resolved, explicitTypeArguments, explicitValueArguments,
                argumentTypes, expr.arguments(), argumentAnalysis.deferred,
                expr.paren(), true) &&
            valid;
    if (valid && reportUnsupportedCallableProjection(candidate, resolved,
                                                     expr.paren())) {
      currentType = SemanticType::Unknown;
      return;
    }
    std::vector<SemanticType> resolvedTypeArguments;
    std::vector<CompileTimeValue> resolvedValueArguments;
    CallableCandidate trial;
    ConstraintFailure constraintFailure;
    if (tryInstantiateFunction(
            candidate, explicitTypeArguments, explicitValueArguments,
            argumentTypes, expr.arguments(), trial, resolvedTypeArguments,
            resolvedValueArguments, &constraintFailure, true)) {
      resolved = std::move(trial);
    } else if (hasConstraintFailure(constraintFailure)) {
      if (valid) {
        reportConstraintFailure(expr.paren(), constraintFailure);
      }
      valid = false;
    }

    const bool instantiatedPackForwardingShape =
        candidate.record().parameterPack && !resolved.parameterPack &&
        hasPackExpansion(argumentTypes) &&
        argumentTypes.size() == resolved.parameterTypes.size();
    if (resolved.parameterPack) {
      valid = false;
    } else if (!instantiatedPackForwardingShape &&
               !acceptsArgumentShape(resolved, argumentTypes)) {
      const bool exactArity =
          resolved.requiredParameterCount == resolved.parameterTypes.size();
      report(expr.paren(),
             exactArity ? "Function expects " +
                              std::to_string(resolved.parameterTypes.size()) +
                              " argument" +
                              (resolved.parameterTypes.size() == 1 ? "" : "s") +
                              " but received " +
                              std::to_string(argumentTypes.size()) + "."
                        : "Function expects between " +
                              std::to_string(resolved.requiredParameterCount) +
                              " and " +
                              std::to_string(resolved.parameterTypes.size()) +
                              " arguments but received " +
                              std::to_string(argumentTypes.size()) + ".",
             "GTI-S2005");
      valid = false;
    } else if (valid && consumingResultCarriesBorrow(resolved)) {
      // The selected signature itself is unusable: a consumed receiver
      // cannot keep a returned borrow alive. Checking the arguments against
      // a result that cannot exist would only report its consequences.
      reportConsumingBorrowedResult(resolved, expr.paren());
      currentType = SemanticType::Unknown;
      return;
    } else {
      std::vector<std::size_t> ephemeralBorrowArguments;
      std::vector<std::size_t> literalArguments;
      for (std::size_t index = 0; index < argumentTypes.size(); ++index) {
        const CallArgumentMatchKind match = functionCallArgumentMatch(
            resolved, index, argumentTypes[index], expr.arguments()[index],
            argumentAnalysis.deferred[index]);
        if (match == CallArgumentMatchKind::EphemeralReadBorrow) {
          ephemeralBorrowArguments.push_back(index);
        } else if (match == CallArgumentMatchKind::ContextualIntegerLiteral) {
          literalArguments.push_back(index);
        } else if (match == CallArgumentMatchKind::Mismatch) {
          if ((resolved.parameterTypes[index].kind != SemanticType::Reference ||
               ephemeralBorrowTargetSupported(resolved, index)) &&
              implicitArgumentPotential(expr.arguments()[index],
                                        argumentTypes[index],
                                        resolved.parameterTypes[index])) {
            const Token parameter =
                index < resolved.declaration->parameters().size()
                    ? resolved.declaration->parameters()[index].name
                    : resolved.declaration->name();
            valid = applyImplicitArgument(
                        expr.arguments()[index], argumentTypes[index],
                        resolved.parameterTypes[index], parameter) &&
                    valid;
            if (valid && resolved.parameterTypes[index].kind ==
                             SemanticType::Reference) {
              if (!temporaryReadBorrowArgumentMatches(
                      resolved.parameterTypes[index],
                      resolved.parameterTypes[index].arguments.front(),
                      expr.arguments()[index])) {
                reportCallArgumentMismatch(
                    index, resolved.parameterTypes[index], argumentTypes[index],
                    expr.arguments()[index], "Function");
                valid = false;
              } else {
                ephemeralBorrowArguments.push_back(index);
              }
            }
            continue;
          }
          if (isDesignatedArgument(expr.arguments()[index])) {
            report(
                expressionToken(expr.arguments()[index]),
                "A designated argument requires an eligible struct parameter.",
                "GTI-S2091");
          } else if (isContextualArrayArgument(expr.arguments()[index])) {
            const auto *initializer =
                exprAs<ArrayInitializer>(expr.arguments()[index].get());
            if (resolved.parameterTypes[index].kind != SemanticType::Array) {
              report(expressionToken(expr.arguments()[index]),
                     "A brace argument requires one exact fixed-array "
                     "parameter type from the selected function.",
                     "GTI-S2015");
            } else {
              report(expressionToken(expr.arguments()[index]),
                     "Brace argument provides " +
                         std::to_string(initializer == nullptr
                                            ? 0
                                            : initializer->elements().size()) +
                         " elements but parameter type '" +
                         typeSpelling(resolved.parameterTypes[index]) +
                         "' requires exactly " +
                         std::to_string(
                             resolved.parameterTypes[index].arrayLength) +
                         ".",
                     "GTI-S2015");
            }
          } else {
            reportCallArgumentMismatch(
                index, resolved.parameterTypes[index], argumentTypes[index],
                expr.arguments()[index], "Function", &resolved);
          }
          valid = false;
        }
      }
      if (valid) {
        adoptContextualIntegerLiteralArguments(resolved.parameterTypes,
                                               expr.arguments(), argumentTypes,
                                               literalArguments);
      }
      if (valid && argumentAnalysis.hasDeferred()) {
        valid = finishContextualCallArguments(
                    resolved.parameterTypes, expr.arguments(), argumentAnalysis,
                    expr.paren(), "Function") &&
                valid;
      }

      if (valid && analyzeMacroSelection(expr, resolved, resolvedTypeArguments,
                                         resolvedValueArguments))
        return;

      const CallReceiverMode receiverMode =
          callReceiverMode(expr.callee(), resolved);
      valid = validateSelectedFunction(resolved, expr.callee(), expr.paren(),
                                       expr.arguments(), receiverMode) &&
              valid;
      if (valid && resolved.declaration != nullptr)
        validateCallTypeOutlives(expr, *resolved.declaration);
      valid = validateConfinedCallableArguments(
                  candidate, resolved, argumentTypes, expr.arguments()) &&
              valid;
      if (valid) {
        recordResolvedCall(
            expr, resolved, resolvedTypeArguments, resolvedValueArguments,
            std::move(ephemeralBorrowArguments),
            lambdaArgumentBoundaries(argumentTypes), receiverMode);
      }
      currentType = valid ? callExpressionType(resolved.returnType)
                          : SemanticType::Unknown;
      return;
    }

    currentType = SemanticType::Unknown;
    return;
  }

  struct ViableOverload {
    const CallableCandidate *source = nullptr;
    CallableCandidate function;
    std::vector<SemanticType> typeArguments;
    std::vector<CompileTimeValue> valueArguments;
    std::vector<std::size_t> ephemeralBorrowArguments;
    std::vector<std::size_t> contextualIntegerLiteralArguments;
    ContextualCallArguments argumentAnalysis;
    CallReceiverMode receiverMode = CallReceiverMode::None;
    std::vector<std::size_t> checkedArguments;
  };
  std::vector<ViableOverload> viable;
  // Retain a causal copy failure only for otherwise exact candidates: the
  // candidate accepts every argument type, and only the written value
  // category (a named non-copyable value or a non-movable temporary) keeps a
  // by-value argument from initializing its exact-type parameter. An
  // unrelated arity, type, constraint or receiver failure must not masquerade
  // as a request to transfer ownership.
  struct RejectedCopyOverload {
    const CallableCandidate *source = nullptr;
    CallableCandidate function;
    std::size_t argument;
    SemanticType argumentType;
  };
  std::vector<RejectedCopyOverload> rejectedCopies;
  // The first argument type mismatch of each accessible candidate that
  // accepts the argument shape. When exactly one candidate accepts that shape
  // it is the only overload the call could mean, so its own mismatch, with
  // that parameter's guidance, is the diagnosis rather than a list of every
  // overload.
  std::vector<RejectedCopyOverload> rejectedArguments;
  std::size_t shapeCandidates = 0;
  std::vector<ConstraintFailure> constraintFailures;
  bool rejectedMutableReceiver = false;
  bool rejectedConsumingReceiver = false;
  std::optional<CallableCandidate> rejectedMutableFunction;
  bool rejectedCompilerPrivate = false;
  for (const bool allowChecked : {false, true}) {
    if (allowChecked) {
      const bool hasCheckedParameter =
          std::any_of(callee->overloads.begin(), callee->overloads.end(),
                      [&](const auto &candidate) {
                        return std::any_of(candidate.parameterTypes.begin(),
                                           candidate.parameterTypes.end(),
                                           [&](const auto &type) {
                                             return implicitArgumentNonDeduced(
                                                 type, SemanticType::Unknown);
                                           });
                      });
      if (!hasCheckedParameter)
        break;
      constraintFailures.clear();
      rejectedCopies.clear();
      rejectedArguments.clear();
      shapeCandidates = 0;
    }
    for (const CallableCandidate &candidate : callee->overloads) {
      ContextualCallArguments candidateArguments = argumentAnalysis;
      if (!acceptsArgumentShape(candidate, candidateArguments.types))
        continue;
      if (isCompilerTrustedRequester(expr.paren()) ||
          !candidate.compilerPrivate)
        ++shapeCandidates;
      if (!contextualizeFunctionItemArguments(
              candidate, explicitTypeArguments, explicitValueArguments,
              expr.arguments(), candidateArguments, false)) {
        continue;
      }
      CallableCandidate resolved;
      std::vector<SemanticType> resolvedTypeArguments;
      std::vector<CompileTimeValue> resolvedValueArguments;
      std::vector<std::size_t> resolvedEphemeralBorrowArguments;
      std::vector<std::size_t> resolvedLiteralArguments;
      ConstraintFailure constraintFailure;
      if (!tryInstantiateFunction(
              candidate, explicitTypeArguments, explicitValueArguments,
              candidateArguments.types, expr.arguments(), resolved,
              resolvedTypeArguments, resolvedValueArguments, &constraintFailure,
              allowChecked)) {
        // A constraint explains the call only for a candidate whose
        // non-generic parameters accept their arguments; otherwise the call
        // never meant that overload (a leading `output_target&` cannot take a
        // string literal), and its unmet constraint would hide the one that
        // matters.
        const auto dependent = [](const auto &self,
                                  const SemanticType &type) -> bool {
          return type.kind == SemanticType::TypeParameter ||
                 type.kind == SemanticType::TypePack ||
                 std::any_of(type.arguments.begin(), type.arguments.end(),
                             [&](const SemanticType &argument) {
                               return self(self, argument);
                             });
        };
        bool concreteMismatch = false;
        for (std::size_t index = 0;
             !concreteMismatch && index < candidateArguments.types.size() &&
             index < candidate.parameterTypes.size();
             ++index) {
          if (candidateArguments.deferred[index] ||
              dependent(dependent, candidate.parameterTypes[index]))
            continue;
          concreteMismatch =
              functionCallArgumentMatch(candidate, index,
                                        candidateArguments.types[index],
                                        expr.arguments()[index], false) ==
              CallArgumentMatchKind::Mismatch;
        }
        if (hasConstraintFailure(constraintFailure) && !concreteMismatch) {
          constraintFailures.emplace_back(std::move(constraintFailure));
        }
        continue;
      }
      bool exact = true;
      std::vector<std::size_t> checkedArguments;
      std::optional<std::size_t> rejectedCopy;
      std::optional<std::size_t> mismatchedArgument;
      for (std::size_t index = 0; index < candidateArguments.types.size();
           ++index) {
        const CallArgumentMatchKind match = functionCallArgumentMatch(
            resolved, index, candidateArguments.types[index],
            expr.arguments()[index], candidateArguments.deferred[index]);
        if (match == CallArgumentMatchKind::Mismatch) {
          const bool copyFailure =
              !candidateArguments.deferred[index] &&
              index < resolved.parameterTypes.size() &&
              callArgumentRejectedByOwnership(resolved.parameterTypes[index],
                                              candidateArguments.types[index],
                                              expr.arguments()[index]);
          if (copyFailure) {
            if (!rejectedCopy)
              rejectedCopy = index;
            continue;
          }
          if (allowChecked &&
              (resolved.parameterTypes[index].kind != SemanticType::Reference ||
               ephemeralBorrowTargetSupported(resolved, index)) &&
              implicitArgumentPotential(expr.arguments()[index],
                                        candidateArguments.types[index],
                                        resolved.parameterTypes[index])) {
            checkedArguments.push_back(index);
          } else {
            exact = false;
            if (!candidateArguments.deferred[index])
              mismatchedArgument = index;
            break;
          }
        }
        if (match == CallArgumentMatchKind::EphemeralReadBorrow) {
          resolvedEphemeralBorrowArguments.push_back(index);
        } else if (match == CallArgumentMatchKind::ContextualIntegerLiteral) {
          resolvedLiteralArguments.push_back(index);
        }
      }
      if (!exact) {
        if (mismatchedArgument &&
            *mismatchedArgument < resolved.parameterTypes.size() &&
            (isCompilerTrustedRequester(expr.paren()) ||
             !resolved.compilerPrivate))
          rejectedArguments.push_back(
              {&candidate, std::move(resolved), *mismatchedArgument,
               candidateArguments.types[*mismatchedArgument]});
        continue;
      }
      const CallReceiverMode receiverMode =
          callReceiverMode(expr.callee(), resolved);
      if (resolved.receiverMutability == ReceiverMutability::Consuming &&
          receiverMode != CallReceiverMode::Consuming) {
        rejectedConsumingReceiver = true;
        continue;
      }
      if (resolved.ownerClass != 0 && !resolved.staticMember &&
          resolved.receiverMutability == ReceiverMutability::Mutable &&
          !receiverModeAllowsMutation(receiverMode)) {
        rejectedMutableReceiver = true;
        if (!rejectedMutableFunction) {
          rejectedMutableFunction = resolved;
        }
        continue;
      }
      if (!isCompilerTrustedRequester(expr.paren()) &&
          resolved.compilerPrivate) {
        rejectedCompilerPrivate = true;
        continue;
      }
      if (rejectedCopy) {
        rejectedCopies.push_back({&candidate, std::move(resolved),
                                  *rejectedCopy,
                                  candidateArguments.types[*rejectedCopy]});
        continue;
      }
      viable.push_back(
          {&candidate, std::move(resolved), std::move(resolvedTypeArguments),
           std::move(resolvedValueArguments),
           std::move(resolvedEphemeralBorrowArguments),
           std::move(resolvedLiteralArguments), std::move(candidateArguments),
           receiverMode, std::move(checkedArguments)});
    }

    if (!viable.empty())
      break;
  }

  // Checked construction is a final tier; no numeric or receiver ranking
  // chooses between its candidates.
  const bool ordinaryTier = std::any_of(
      viable.begin(), viable.end(), [](const ViableOverload &candidate) {
        return candidate.checkedArguments.empty();
      });
  if (ordinaryTier)
    std::erase_if(viable, [](const ViableOverload &candidate) {
      return !candidate.checkedArguments.empty();
    });

  // Exact candidates form the first tier. A candidate reached only through
  // a call-only temporary borrow or a written integer literal's adopted type
  // is considered when no exact candidate exists, and selection still
  // requires one unique candidate; neither mismatch kind ranks candidates.
  const auto fallbackCandidate = [](const ViableOverload &candidate) {
    return !candidate.ephemeralBorrowArguments.empty() ||
           !candidate.contextualIntegerLiteralArguments.empty();
  };
  if (ordinaryTier && std::any_of(viable.begin(), viable.end(),
                                  [&](const ViableOverload &candidate) {
                                    return !fallbackCandidate(candidate);
                                  })) {
    std::erase_if(viable, fallbackCandidate);
  }

  if (ordinaryTier &&
      std::any_of(viable.begin(), viable.end(),
                  [](const ViableOverload &candidate) {
                    return candidate.function.receiverMutability ==
                           ReceiverMutability::Consuming;
                  })) {
    std::erase_if(viable, [](const ViableOverload &candidate) {
      return candidate.function.receiverMutability !=
             ReceiverMutability::Consuming;
    });
  }

  const auto mutableForm = [](const ViableOverload &candidate) {
    return candidate.function.ownerClass != 0 &&
           !candidate.function.staticMember &&
           candidate.function.receiverMutability ==
               ReceiverMutability::Mutable &&
           receiverModeAllowsMutation(candidate.receiverMode);
  };
  const auto readOnlyForm = [](const ViableOverload &candidate) {
    return candidate.function.ownerClass != 0 &&
           !candidate.function.staticMember &&
           candidate.function.receiverMutability ==
               ReceiverMutability::ReadOnly;
  };
  // An accessor pair returns `T&` from a read-only receiver and `mut T&`
  // from a mutable one. A mutable receiver selects the mutable form only when
  // the result's use needs mutation; a read-only use borrows the owner as
  // shared, so other reads of it stay valid.
  const auto readOnlyAccessor =
      std::find_if(viable.begin(), viable.end(), [&](const auto &candidate) {
        return readOnlyForm(candidate) &&
               candidate.function.returnType.kind == SemanticType::Reference &&
               candidate.function.returnType.referenceAccess ==
                   AccessMode::ReadOnly;
      });
  const bool readOnlyAccessorUse =
      callUse && readOnlyAccessor != viable.end() &&
      std::any_of(viable.begin(), viable.end(),
                  [&](const ViableOverload &candidate) {
                    return mutableForm(candidate) &&
                           candidate.function.returnType.kind ==
                               SemanticType::Reference &&
                           candidate.function.returnType.referenceAccess ==
                               AccessMode::Mutable &&
                           callExpressionType(candidate.function.returnType) ==
                               callExpressionType(
                                   readOnlyAccessor->function.returnType);
                  }) &&
      accessorResultUse(*callUse, readOnlyAccessor->function.returnType) ==
          ResultUseAccess::ReadOnly;
  if (ordinaryTier && readOnlyAccessorUse) {
    std::erase_if(viable, mutableForm);
  } else if (ordinaryTier &&
             std::any_of(viable.begin(), viable.end(), mutableForm)) {
    std::erase_if(viable, readOnlyForm);
  }

  std::vector<SemanticType> rankingArgumentTypes =
      viable.empty() ? argumentTypes : viable.front().argumentAnalysis.types;
  for (std::size_t index = 0; index < rankingArgumentTypes.size(); ++index) {
    if (std::any_of(viable.begin(), viable.end(),
                    [&](const ViableOverload &row) {
                      return index < row.argumentAnalysis.types.size() &&
                             row.argumentAnalysis.types[index].kind ==
                                 SemanticType::FunctionItem;
                    })) {
      // Contextual function-item selection is a viability decision, never an
      // overload-ranking conversion. Other written arguments may still rank
      // the enclosing call normally.
      rankingArgumentTypes[index] = SemanticType::Unknown;
    }
  }
  for (const ViableOverload &row : viable) {
    for (const auto *fallback : {&row.ephemeralBorrowArguments,
                                 &row.contextualIntegerLiteralArguments}) {
      for (const std::size_t index : *fallback) {
        if (index < rankingArgumentTypes.size())
          rankingArgumentTypes[index] = SemanticType::Unknown;
      }
    }
  }
  if (ordinaryTier)
    retainBestCallConversionMatches(viable, rankingArgumentTypes,
                                    [](const ViableOverload &candidate)
                                        -> const std::vector<SemanticType> & {
                                      return candidate.function.parameterTypes;
                                    });

  const bool hasUnknownArgument = std::any_of(
      argumentTypes.begin(), argumentTypes.end(),
      [](const SemanticType &type) { return type == SemanticType::Unknown; });
  if (viable.size() != 1) {
    if (!hasUnknownArgument || argumentAnalysis.hasDeferred()) {
      if (viable.empty() && rejectedCompilerPrivate) {
        reportCompilerPrivateAccess(expr.paren(), "function overload");
        currentType = SemanticType::Unknown;
        return;
      }
      if (viable.empty() && rejectedConsumingReceiver) {
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2022", DiagnosticPhase::Semantics, expr.paren(),
            "A consuming method requires an owned temporary or an explicitly "
            "moved receiver.");
        diagnostic.hints.emplace_back("Use std::move(value).method(...) to "
                                      "transfer ownership of a named value.");
        diagnostics.emplace_back(std::move(diagnostic));
        currentType = SemanticType::Unknown;
        return;
      }
      if (viable.empty() && rejectedMutableReceiver) {
        const auto *member = exprAs<Get>(expr.callee().get());
        if (member != nullptr && rejectedMutableFunction) {
          reportMutableReceiverFailure(member->object(), expr.paren(),
                                       *rejectedMutableFunction,
                                       "Mutable method");
        } else {
          report(expr.paren(), "Mutable method requires a mutable receiver.");
        }
        currentType = SemanticType::Unknown;
        return;
      }
      if (viable.empty() && rejectedCopies.size() == 1) {
        // Exactly one overload accepts every argument type and is rejected
        // only because a by-value argument cannot be copied or moved. Report
        // that first cause at the argument, as a single-candidate call does,
        // rather than listing every overload of the set.
        const auto &rejected = rejectedCopies.front();
        const std::size_t diagnosticCount = diagnostics.size();
        reportCallArgumentMismatch(
            rejected.argument,
            rejected.function.parameterTypes[rejected.argument],
            rejected.argumentType, expr.arguments()[rejected.argument],
            "Function", &rejected.function);
        if (diagnostics.size() > diagnosticCount &&
            rejected.source->declaration != nullptr) {
          diagnostics.back().related.push_back(
              {tokenSpan(rejected.source->declaration->name()),
               "Exact-type candidate: " +
                   functionSignatureSpelling(*rejected.source)});
        }
        currentType = SemanticType::Unknown;
        return;
      }
      if (viable.empty() && constraintFailures.size() == 1) {
        reportConstraintFailure(expr.paren(), constraintFailures.front());
        currentType = SemanticType::Unknown;
        return;
      }
      // Only an ordinary candidate: a generic, pack or defaulted one has its
      // own deduction and arity explanations in the overload report.
      const auto ordinaryCandidate = [](const CallableCandidate &candidate) {
        return candidate.record().genericParameters.empty() &&
               !candidate.parameterPack &&
               candidate.requiredParameterCount ==
                   candidate.parameterTypes.size();
      };
      if (viable.empty() && constraintFailures.empty() &&
          rejectedCopies.empty() && shapeCandidates == 1 &&
          rejectedArguments.size() == 1 &&
          ordinaryCandidate(*rejectedArguments.front().source)) {
        const auto &rejected = rejectedArguments.front();
        const std::size_t diagnosticCount = diagnostics.size();
        reportCallArgumentMismatch(
            rejected.argument,
            rejected.function.parameterTypes[rejected.argument],
            rejected.argumentType, expr.arguments()[rejected.argument],
            "Function", &rejected.function);
        if (diagnostics.size() > diagnosticCount &&
            rejected.source->declaration != nullptr) {
          diagnostics.back().related.push_back(
              {tokenSpan(rejected.source->declaration->name()),
               "Only candidate accepting " +
                   std::to_string(argumentTypes.size()) +
                   (argumentTypes.size() == 1 ? " argument: "
                                              : " arguments: ") +
                   functionSignatureSpelling(*rejected.source)});
        }
        currentType = SemanticType::Unknown;
        return;
      }
      std::vector<const CallableCandidate *> exactMatches;
      exactMatches.reserve(viable.size());
      for (const ViableOverload &match : viable) {
        exactMatches.emplace_back(&match.function);
      }
      reportOverloadResolutionFailure(expr, *callee, argumentTypes,
                                      exactMatches, constraintFailures);
      if (!ordinaryTier && !exactMatches.empty()) {
        diagnostics.back().message =
            "Call is ambiguous; multiple overloads accept implicit "
            "argument construction.";
        for (auto &related : diagnostics.back().related)
          if (related.message.starts_with("Exact candidate: "))
            related.message.replace(0, 17, "Converting candidate: ");
      }
      if (!viable.empty() &&
          std::all_of(
              viable.begin(), viable.end(),
              [](const ViableOverload &candidate) {
                return !candidate.contextualIntegerLiteralArguments.empty();
              })) {
        appendContextualIntegerLiteralAmbiguityHint(
            viable.front().contextualIntegerLiteralArguments);
      }
    }
    currentType = SemanticType::Unknown;
    return;
  }

  for (const auto index : viable.front().checkedArguments) {
    const auto &selected = viable.front().function;
    const Token parameter = index < selected.declaration->parameters().size()
                                ? selected.declaration->parameters()[index].name
                                : selected.declaration->name();
    if (!applyImplicitArgument(expr.arguments()[index], argumentTypes[index],
                               selected.parameterTypes[index], parameter)) {
      currentType = SemanticType::Unknown;
      return;
    }
    if (selected.parameterTypes[index].kind == SemanticType::Reference) {
      if (!temporaryReadBorrowArgumentMatches(
              selected.parameterTypes[index],
              selected.parameterTypes[index].arguments.front(),
              expr.arguments()[index])) {
        reportCallArgumentMismatch(index, selected.parameterTypes[index],
                                   argumentTypes[index],
                                   expr.arguments()[index], "Function");
        currentType = SemanticType::Unknown;
        return;
      }
      viable.front().ephemeralBorrowArguments.push_back(index);
    }
  }
  adoptContextualIntegerLiteralArguments(
      viable.front().function.parameterTypes, expr.arguments(),
      viable.front().argumentAnalysis.types,
      viable.front().contextualIntegerLiteralArguments);
  if (argumentAnalysis.hasDeferred() &&
      !finishContextualCallArguments(
          viable.front().function.parameterTypes, expr.arguments(),
          viable.front().argumentAnalysis, expr.paren(), "Function")) {
    currentType = SemanticType::Unknown;
    return;
  }

  if (analyzeMacroSelection(expr, viable.front().function,
                            viable.front().typeArguments,
                            viable.front().valueArguments))
    return;
  if (!validateSelectedFunction(viable.front().function, expr.callee(),
                                expr.paren(), expr.arguments(),
                                viable.front().receiverMode)) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (!validateConfinedCallableArguments(
          *viable.front().source, viable.front().function,
          viable.front().argumentAnalysis.types, expr.arguments())) {
    currentType = SemanticType::Unknown;
    return;
  }
  recordResolvedCall(
      expr, viable.front().function, viable.front().typeArguments,
      viable.front().valueArguments,
      std::move(viable.front().ephemeralBorrowArguments),
      lambdaArgumentBoundaries(argumentTypes), viable.front().receiverMode);
  currentType = callExpressionType(viable.front().function.returnType);
}

auto SemanticVisitor::Impl::isCharacterCodeConversion(
    const SemanticType &source, const SemanticType &target) -> bool {
  return (source == SemanticType::Char &&
          (target == SemanticType::UInt8 || target == SemanticType::UInt32)) ||
         (source == SemanticType::UInt8 && target == SemanticType::Char);
}

auto SemanticVisitor::Impl::analyzeConstantCharacterConversion(
    const Expr &source, const ExprPtr &operand, const SemanticType &valueType,
    const SemanticType &targetType) -> bool {
  if (targetType != SemanticType::Char || valueType == SemanticType::UInt8 ||
      !isInteger(valueType))
    return false;
  ConstexprInterpreter context = makeConstexprInterpreter();
  context.requireMir = true;
  context.recordValues = false;
  context.immediateRoot = &source;
  ConstexprEvaluation result = evaluateConstexprExpression(operand, context);
  if (result.genericDependency) {
    currentType = targetType;
    return true; // Concrete reanalysis must establish the constant value.
  }
  const auto *integer =
      result.value ? std::get_if<ConstantInteger>(&*result.value) : nullptr;
  if (!integer || integer->negative || integer->magnitude > 255) {
    report(expressionToken(operand),
           integer
               ? "Character conversion requires an integer constant in the "
                 "range 0..255."
               : "Character conversion requires a constant integer expression; "
                 "runtime integers must convert explicitly through uint8_t.",
           "GTI-S2014");
    if (!result.detail.empty())
      diagnostics.back().hints.push_back(result.detail);
    if (!result.limitHint.empty())
      diagnostics.back().hints.push_back(result.limitHint);
    currentType = SemanticType::Unknown;
    return true;
  }
  // Publish a proven value through the existing immediate-expression boundary.
  // The operand is evaluated only by CTFE, never by runtime optimization.
  const ConstantValue value =
      CharacterLiteral{static_cast<std::uint8_t>(integer->magnitude)};
  semanticModel.recordImmediateInvocation(
      source, {.info = expressionInfo(targetType), .value = value});
  semanticModel.recordConstant(source, value);
  semanticModel.recordDefinedFailure(source, {});
  discardImmediateProgramEffects(source);
  currentType = targetType;
  return true;
}

auto SemanticVisitor::Impl::analyzeTypeParameterCall(
    const Call &expr, const SemanticType &targetType) -> void {
  bool valid = true;
  if (!expr.typeArguments().empty()) {
    for (const TypeRef &argument : expr.typeArguments()) {
      validateType(argument);
    }
    report(expr.paren(),
           "A generic type-parameter conversion does not take type "
           "arguments.",
           "GTI-S2029");
    valid = false;
  }
  if (valid && targetType.kind == SemanticType::Class) {
    // Concrete construction replaces the open type-parameter intrinsic.
    // Retaining both would publish a callable intrinsic and a constructor
    // selection for one expression, with incompatible HIR/MIR contracts.
    semanticModel.suppressInheritedCall(expr);
    auto arguments = analyzeContextualCallArguments(
        expr.arguments(),
        constructorArgumentResultUses(targetType, expr.arguments().size()));
    if (expr.arguments().size() == 1 &&
        analyzeExplicitConversion(expr, expr.arguments().front(),
                                  arguments.types.front(), targetType,
                                  expr.paren()))
      return;
    analyzeConstructorCall(expr, targetType.classId, targetType.arguments,
                           targetType.valueArguments, arguments.types,
                           expr.arguments(), expr.paren());
    return;
  }
  if (valid && targetType.kind == SemanticType::TypeParameter) {
    std::vector<ExpandedStructuralRequirement> constructions;
    for (const auto &requirement : activeStructuralRequirements())
      if (requirement.kind == StructuralConstraintKind::ReadMember &&
          requirement.memberName == "$construct" &&
          requirement.arguments.size() == expr.arguments().size() + 2 &&
          requirement.arguments[0] == targetType &&
          requirement.arguments[1] == targetType)
        constructions.push_back(requirement);
    if (!constructions.empty()) {
      const auto arguments = analyzeContextualCallArguments(expr.arguments());
      for (const auto &requirement : constructions) {
        bool matches = true;
        for (std::size_t index = 0; index < arguments.types.size(); ++index)
          matches =
              matches && callArgumentMatches(requirement.arguments[index + 2],
                                             arguments.types[index],
                                             expr.arguments()[index]);
        if (!matches)
          continue;
        if (requirement.requiresUnsafe && unsafeDepth == 0) {
          report(expr.paren(),
                 "The required construction needs an unsafe block.",
                 "GTI-S2029");
          currentType = SemanticType::Unknown;
          return;
        }
        const std::span parameters(requirement.arguments.begin() + 2,
                                   requirement.arguments.end());
        validateMutableCallArgumentLoans(parameters, expr.arguments(),
                                         expr.paren());
        validateCallPlaceExclusivity(parameters, expr.arguments(),
                                     expr.paren());
        // This is open-body proof only. Concrete reanalysis above selects the
        // real constructor/conversion before any HIR/MIR executable call
        // exists.
        currentType = targetType;
        return;
      }
      report(expr.paren(),
             "The active requirements do not prove this exact construction.",
             "GTI-S2029");
      currentType = SemanticType::Unknown;
      return;
    }
  }
  if (!expr.arguments().empty() &&
      exprAs<PackExpansion>(expr.arguments().back().get()) != nullptr) {
    const ContextualCallArguments analysis =
        analyzeContextualCallArguments(expr.arguments());
    const auto arguments =
        concreteCallArguments(analysis.types, expr.arguments());
    // A forwarded pack has no declaration-wide arity or constructor signature.
    // Only concrete semantic reanalysis may select its executable construction;
    // no provisional constructor/call target is published for HIR to execute.
    if (targetType.kind == SemanticType::TypeParameter || !arguments) {
      currentType = valid ? targetType : SemanticType::Unknown;
      return;
    }
    semanticModel.suppressInheritedCall(expr);
    if (!valid) {
      currentType = SemanticType::Unknown;
      return;
    }
    if (targetType.kind == SemanticType::Class) {
      analyzeConstructorCallArguments(
          expr, targetType.classId, targetType.arguments,
          targetType.valueArguments, *arguments, expr.paren());
      return;
    }
    if (arguments->empty() && isDefaultInitializable(targetType, true)) {
      currentType = targetType;
      semanticModel.record(
          expr,
          ResolvedCallInfo{
              .returnType = targetType,
              .parameterTypes = analysis.types,
              .typeArguments = {targetType},
              .intrinsic = IntrinsicKind::DefaultTypeParameterConstruction});
      return;
    }
    const bool scalar =
        isNumeric(targetType) || targetType == SemanticType::Bool ||
        targetType == SemanticType::Char ||
        targetType == SemanticType::NullPtr ||
        targetType.kind == SemanticType::RawPointer ||
        targetType.kind == SemanticType::NativeFunction ||
        (targetType.kind == SemanticType::Enum && targetType.enumId != 0 &&
         targetType.enumId <= enums.size() &&
         !enums[targetType.enumId - 1].payload);
    if (arguments->size() == 1 && arguments->front().type == targetType &&
        scalar) {
      currentType = targetType;
      semanticModel.record(
          expr,
          ResolvedCallInfo{.returnType = targetType,
                           .parameterTypes = analysis.types,
                           .typeArguments = {targetType},
                           .intrinsic =
                               IntrinsicKind::ExactTypeParameterConstruction});
      return;
    }
    report(expr.paren(),
           "Forwarded construction requires a class constructor or one exact "
           "scalar value (or a default-initializable type and an empty pack).",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }
  if (expr.arguments().empty()) {
    if (!satisfiesConstraint(
            targetType,
            constraintBit(GenericConstraintKind::DefaultInitializable))) {
      report(expressionToken(expr.callee()),
             "Generic default construction of '" + typeSpelling(targetType) +
                 "' requires the default-initialization capability.",
             "GTI-S2029");
      valid = false;
    }
    currentType = valid ? targetType : SemanticType::Unknown;
    if (valid) {
      semanticModel.record(
          expr,
          ResolvedCallInfo{
              .returnType = targetType,
              .typeArguments = {targetType},
              .intrinsic = IntrinsicKind::DefaultTypeParameterConstruction});
    }
    return;
  }
  if (expr.arguments().size() != 1) {
    for (const ExprPtr &argument : expr.arguments()) {
      analyze(argument);
    }
    report(expr.paren(),
           "A numeric conversion requires exactly one value argument.",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }

  if (targetType.kind == SemanticType::RawPointer) {
    analyzeAliasConversion(expr, targetType, typeSpelling(targetType));
    if (!valid)
      currentType = SemanticType::Unknown;
    return;
  }
  const SemanticType valueType = analyze(expr.arguments().front());
  if (valid && targetType.kind == SemanticType::TypeParameter &&
      valueType.kind == SemanticType::RawPointer) {
    // Pointer-shaped input permits dependent explicit address policy. The
    // concrete instance must resolve and validate the destination before HIR.
    currentType = targetType;
    return;
  }
  if (valid && analyzeConstantCharacterConversion(
                   expr, expr.arguments().front(), valueType, targetType))
    return;
  const bool characterCodeConversion =
      isCharacterCodeConversion(valueType, targetType);
  if (!isNumeric(targetType) && !characterCodeConversion) {
    report(expressionToken(expr.callee()),
           "Generic conversion target '" + typeSpelling(targetType) +
               "' requires the numeric capability.",
           "GTI-S2029");
    valid = false;
  }
  if (valueType != SemanticType::Unknown && !isNumeric(valueType) &&
      !characterCodeConversion) {
    report(expressionToken(expr.arguments().front()),
           "Cannot explicitly convert '" + typeSpelling(valueType) + "' to '" +
               typeSpelling(targetType) +
               "'; numeric conversions require a numeric value.",
           "GTI-S2014");
    valid = false;
  }

  currentType = valid ? targetType : SemanticType::Unknown;
  if (valid) {
    semanticModel.record(
        expr, ResolvedCallInfo{
                  .returnType = targetType,
                  .parameterTypes = {valueType},
                  .typeArguments = {targetType},
                  .intrinsic = IntrinsicKind::NumericTypeParameterConversion});
  }
}

auto SemanticVisitor::Impl::analyzeAliasConversion(
    const Call &expr, const SemanticType &targetType,
    const std::string &aliasName) -> void {
  if (expr.arguments().size() != 1) {
    for (const ExprPtr &argument : expr.arguments()) {
      analyze(argument);
    }
    report(expr.paren(),
           "An explicit conversion requires exactly one value argument.",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }

  const SemanticType valueType = analyze(expr.arguments().front());
  if (analyzeExplicitConversion(expr, expr.arguments().front(), valueType,
                                targetType, expressionToken(expr.callee()))) {
    return;
  }
  if (valueType.kind == SemanticType::Class) {
    reportMissingConversionOperator(expressionToken(expr.arguments().front()),
                                    valueType, targetType);
    currentType = SemanticType::Unknown;
    return;
  }
  if (targetType.kind == SemanticType::RawPointer) {
    const bool shaped =
        valueType.kind == SemanticType::RawPointer &&
        valueType.arguments.size() == 1 && targetType.arguments.size() == 1 &&
        valueType.arguments.front().kind != SemanticType::RawPointer &&
        targetType.arguments.front().kind != SemanticType::RawPointer;
    const bool compatible =
        shaped &&
        (valueType.pointerAccess == AccessMode::Mutable ||
         targetType.pointerAccess == AccessMode::ReadOnly) &&
        (valueType.arguments.front() == targetType.arguments.front() ||
         valueType.arguments.front() == SemanticType::Void ||
         targetType.arguments.front() == SemanticType::Void);
    if (!compatible) {
      report(expressionToken(expr.callee()),
             "Explicit raw pointer conversion requires typed/void pointers "
             "or the same pointee type, and cannot remove pointee constness.",
             "GTI-S2014");
      currentType = SemanticType::Unknown;
      return;
    }
    if (targetType.arguments.front() != SemanticType::Void) {
      for (const auto &origin : rawPointerOrigins(expr.arguments().front())) {
        if (origin.pointeeType != SemanticType::Unknown &&
            origin.pointeeType != targetType.arguments.front()) {
          diagnostics.push_back(makeDiagnostic(
              origin.possible ? DiagnosticId::RawAuditPotential
                              : DiagnosticId::RawAuditViolation,
              expressionToken(expr.callee()),
              {std::string(origin.possible
                               ? "Explicit raw pointer conversion may "
                                 "contradict a possible pointee type '"
                               : "Explicit raw pointer conversion "
                                 "contradicts the known pointee type '") +
               typeSpelling(origin.pointeeType) + "'."}));
          diagnostics.back().related.push_back(
              {origin.addressSite,
               "Pointee type retained at this conversion."});
          break;
        }
      }
    }
    currentType = targetType;
    semanticModel.record(
        expr,
        ResolvedCallInfo{.returnType = targetType,
                         .parameterTypes = {valueType},
                         .intrinsic = IntrinsicKind::RawPointerConversion});
    return;
  }
  if (analyzeConstantCharacterConversion(expr, expr.arguments().front(),
                                         valueType, targetType))
    return;
  const bool characterCodeConversion =
      isCharacterCodeConversion(valueType, targetType);
  if (targetType == SemanticType::Char && !characterCodeConversion) {
    report(expressionToken(expr.arguments().front()),
           "Character conversion requires uint8_t or a constant integer "
           "expression in the range 0..255.",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }
  if (valueType != SemanticType::Unknown && !isNumeric(valueType) &&
      !characterCodeConversion) {
    report(expressionToken(expr.arguments().front()),
           "Cannot explicitly convert '" + typeSpelling(valueType) + "' to '" +
               aliasName + "'; numeric conversions require a numeric value.",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }
  if (isInteger(targetType) && isInteger(valueType)) {
    if (const std::optional<IntegerConstant> constant =
            integerConstant(expr.arguments().front().get());
        constant && !integerFits(targetType, *constant)) {
      report(expressionToken(expr.arguments().front()),
             "Integer value is outside the range of '" + aliasName + "'.",
             "GTI-S2014");
    }
  }

  currentType = targetType;
  semanticModel.record(
      expr,
      ResolvedCallInfo{.returnType = targetType,
                       .parameterTypes = {valueType},
                       .intrinsic = IntrinsicKind::NumericAliasConversion});
}

auto SemanticVisitor::Impl::visitConditionalExpr(const ConditionalExpr &expr)
    -> void {
  if (discardedResults.contains(&expr)) {
    discardResult(expr.thenExpression());
    discardResult(expr.elseExpression());
  }
  // Each arm is the conditional's value and has its use. An arm keeps that
  // use even when the other arm's type is expected of it.
  const std::optional<ResultUse> use = resultUseFor(expr);
  const auto armUse = [&](std::optional<ResultUseScope> &scope,
                          const ExprPtr &arm) {
    scope.emplace(*this, arm.get(),
                  use ? use->steps : std::vector<ResultUseStep>{},
                  use ? use->top : ResultUseAccess::Unknown);
  };
  const SemanticType conditionType =
      analyzeExpectedCallableResult(expr.condition(), SemanticType::Bool);
  requireBool(expr.condition(), conditionType,
              expressionToken(expr.condition()),
              "Conditional expression condition must be bool.");

  const ScopeStack beforeBranches = scopes;
  const SemanticType contextualType =
      contextualInitializerType.value_or(SemanticType::Unknown);
  ++loanFlow.rawConditionalExpressionDepth;
  // An auto initializer can defer an arm's callable result until concrete
  // semantic reanalysis. A discarded conditional keeps the existing void-call
  // requirement; unresolved must not silently stand for void in a value join.
  const bool inferredValue = contextualInitializerType.has_value();
  std::optional<ResultUseScope> thenUse;
  armUse(thenUse, expr.thenExpression());
  const SemanticType thenType =
      contextualType == SemanticType::Unknown && !inferredValue
          ? analyze(expr.thenExpression())
          : analyzeExpectedCallableResult(expr.thenExpression(), contextualType,
                                          contextualType ==
                                              SemanticType::Unknown);
  thenUse.reset();
  consumeProgramTemporary(expr.thenExpression());
  const ScopeStack thenScopes = scopes;

  // An enclosing assignment may hold a place rooted in the current scopes.
  restoreScopeState(beforeBranches);
  const SemanticType elseExpectation =
      contextualType == SemanticType::Unknown ? thenType : contextualType;
  std::optional<ResultUseScope> elseUse;
  armUse(elseUse, expr.elseExpression());
  const SemanticType elseType =
      elseExpectation == SemanticType::Unknown && !inferredValue
          ? analyze(expr.elseExpression())
          : analyzeExpectedCallableResult(
                expr.elseExpression(), elseExpectation,
                elseExpectation == SemanticType::Unknown);
  elseUse.reset();
  consumeProgramTemporary(expr.elseExpression());
  --loanFlow.rawConditionalExpressionDepth;
  const ScopeStack elseScopes = scopes;

  restoreScopeState(beforeBranches);
  mergeValueStates(beforeBranches, thenScopes, elseScopes);
  const ScopeStack loanScopes = scopes;
  ScopeStack moveScopes = loanScopes;
  if (const std::optional<bool> condition = constantBoolean(expr.condition())) {
    moveScopes = *condition ? thenScopes : elseScopes;
  }
  restoreScopeState(loanScopes);
  applyMoveStates(moveScopes);

  if (thenType == SemanticType::Unknown || elseType == SemanticType::Unknown) {
    currentType = SemanticType::Unknown;
    return;
  }
  SemanticType joinedType = thenType;
  if (thenType != elseType) {
    const bool thenPointerJoin =
        thenType.kind == SemanticType::RawPointer &&
        isAssignable(thenType, elseType, expr.elseExpression().get());
    const bool elsePointerJoin =
        elseType.kind == SemanticType::RawPointer &&
        isAssignable(elseType, thenType, expr.thenExpression().get());
    if (thenPointerJoin) {
      joinedType = thenType;
    } else if (elsePointerJoin) {
      joinedType = elseType;
    } else {
      report(expr.colon(),
             "Conditional expression arms must have the same exact type; "
             "the true arm is '" +
                 typeSpelling(thenType) + "' and the false arm is '" +
                 typeSpelling(elseType) + "'.",
             "GTI-S2050");
      currentType = SemanticType::Unknown;
      return;
    }
  }

  currentType = joinedType;
  if (currentType == SemanticType::Void) {
    return;
  }

  const SemanticTypeTraits traits = typeTraits(currentType);
  // The joined view can be the input to an owning field construction.
  // Follow only the value arms and grouping, never an unrelated argument
  // nested in the initializer. MIR still checks both loans at the call.
  const auto copiedIntoField = [&] {
    if (!analyzingConstructorInitializer || analyzingFieldInitializer ||
        contextualType.kind != SemanticType::Class ||
        containsBorrowedState(contextualType) ||
        mayRetainText(contextualType, TextStorageCheck::StoredValue))
      return false;
    const auto suppliesValue = [&](const auto &self,
                                   const Expr *value) -> bool {
      while (const auto *group = exprAs<Grouping>(value))
        value = group->expression().get();
      if (value == &expr)
        return true;
      const auto *join = exprAs<ConditionalExpr>(value);
      return join && (self(self, join->thenExpression().get()) ||
                      self(self, join->elseExpression().get()));
    };
    return suppliesValue(suppliesValue, contextualInitializerExpression);
  };
  const bool viewJoin =
      currentType.kind == SemanticType::StringView &&
      ((!analyzingConstructorInitializer && !analyzingFieldInitializer) ||
       copiedIntoField());
  if (traits.containsBorrowedState ||
      (!viewJoin && (isOwnerDependentTextExpression(expr.thenExpression()) ||
                     isOwnerDependentTextExpression(expr.elseExpression())))) {
    report(expr.question(),
           "Conditional expressions cannot yet produce a value of type '" +
               typeSpelling(currentType) +
               "' because it contains borrowed state.",
           "GTI-S2051");
    return;
  }

  const auto validateArmMaterialization = [&](const ExprPtr &arm,
                                              std::string_view name) {
    const ExpressionInfo *info =
        arm ? semanticModel.findExpression(*arm) : nullptr;
    if (info == nullptr || info->category != ValueCategory::Place ||
        traits.copyable) {
      return;
    }
    report(expressionToken(arm),
           std::string("The ") + std::string(name) +
               " arm is a place of non-copyable type '" +
               typeSpelling(currentType) +
               "'; transfer it explicitly with std::move(...).",
           "GTI-S2052");
  };
  validateArmMaterialization(expr.thenExpression(), "true");
  validateArmMaterialization(expr.elseExpression(), "false");

  if (!traits.movable) {
    report(expr.question(),
           "Conditional result type '" + typeSpelling(currentType) +
               "' is not movable and cannot be merged into one value.",
           "GTI-S2053");
  }
}

auto SemanticVisitor::Impl::visitConversionExpr(const Conversion &expr)
    -> void {
  validateType(expr.targetType());
  const SemanticType targetType = typeOf(expr.targetType());
  SemanticType valueType = SemanticType::Unknown;
  {
    // The value is read by a built-in conversion or used as the receiver of
    // a conversion operator.
    std::optional<ResultUseScope> use;
    if (consultsResultUse(expr.value().get()))
      use.emplace(*this, expr.value().get(),
                  std::vector{operatorResultUseStep(
                      conversionOperatorKind(targetType))},
                  ResultUseAccess::ReadOnly);
    valueType = analyze(expr.value());
  }
  // A class value converts only through its own conversion operator to
  // exactly the target.
  if (analyzeExplicitConversion(expr, expr.value(), valueType, targetType,
                                expr.targetType().name.last())) {
    return;
  }
  if (valueType.kind == SemanticType::Class &&
      targetType != SemanticType::Unknown) {
    reportMissingConversionOperator(expressionToken(expr.value()), valueType,
                                    targetType);
    currentType = SemanticType::Unknown;
    return;
  }
  if (analyzeConstantCharacterConversion(expr, expr.value(), valueType,
                                         targetType))
    return;
  const bool characterCodeConversion =
      isCharacterCodeConversion(valueType, targetType);
  if (!isNumeric(targetType) && !characterCodeConversion) {
    report(expr.targetType().name.last(),
           "Explicit conversions currently require a numeric target type.",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }
  if (valueType != SemanticType::Unknown && !isNumeric(valueType) &&
      !characterCodeConversion) {
    report(expressionToken(expr.value()),
           "Cannot explicitly convert '" + typeSpelling(valueType) + "' to '" +
               typeSpelling(targetType) +
               "'; numeric conversions require a numeric value.",
           "GTI-S2014");
    currentType = SemanticType::Unknown;
    return;
  }
  if (isInteger(targetType) && isInteger(valueType)) {
    if (const std::optional<IntegerConstant> constant =
            integerConstant(expr.value().get());
        constant && !integerFits(targetType, *constant)) {
      report(expressionToken(expr.value()),
             "Integer value is outside the range of '" +
                 typeSpelling(targetType) + "'.",
             "GTI-S2014");
    }
  }
  currentType = targetType;
}

auto SemanticVisitor::Impl::analyzeDesignatedInitializer(
    const DirectInitializer &expr) -> void {
  const SemanticType target =
      contextualInitializerType
          ? selectExactClassSpecialization(*contextualInitializerType)
          : SemanticType::Unknown;
  const ClassInfo *owner =
      target.kind == SemanticType::Class ? classInfo(target) : nullptr;
  // An enclosing return/call's scalar expectation is not a struct destination
  // for this list. Refine the existing rejection without changing acceptance
  // of eligible contextual construction, including nested designated fields.
  if (owner == nullptr && (target == SemanticType::Unknown ||
                           contextualInitializerExpression != &expr)) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2091", DiagnosticPhase::Semantics, expr.brace(),
        "A designated initializer requires a destination struct type; this "
        "expression has no contextual destination type.");
    diagnostic.hints.emplace_back(
        "Initialize a binding with an explicit struct type using this list, "
        "then use that value in the expression.");
    diagnostics.emplace_back(std::move(diagnostic));
    currentType = SemanticType::Unknown;
    return;
  }
  if (owner == nullptr || owner->kind != ClassKind::Struct ||
      !owner->designatedConstructor) {
    report(
        expr.brace(),
        "Designated construction requires a struct with public fields, "
        "no constructors other than a structural default, and no inheritance; "
        "fixed-array, nested borrowed-state, and native-layout fields are "
        "not supported here.",
        "GTI-S2091");
    currentType = SemanticType::Unknown;
    return;
  }
  const ConstructorInfo &constructor = *owner->designatedConstructor;
  std::vector<const Expr *> inputs(owner->fields.size(), nullptr);
  std::vector<AnalyzedCallArgument> arguments;
  if (owner->storedReference)
    arguments.resize(inputs.size());
  std::vector<SemanticType> types;
  bool valid = true;
  std::vector<BorrowedFieldOrigin> textOrigins;
  for (const FieldInfo &entry : owner->fields) {
    const Symbol &declared =
        owner->members.at(entry.declaration->name().lexeme).symbol;
    const auto &field =
        types.emplace_back(substituteSymbol(declared, target).type);
    // Open value parameters can acquire a carrier only at substitution.
    // A generated value transfer is not a direct reference binding.
    if (declared.type.kind != SemanticType::Reference &&
        !containsOpenTypeParameter(field) && containsBorrowedState(field)) {
      report(expr.brace(),
             "Designated construction cannot initialize nested borrowed state "
             "in field '" +
                 entry.declaration->name().lexeme + "'.",
             "GTI-S2091");
      currentType = SemanticType::Unknown;
      return;
    }
  }
  for (std::size_t i = 0; i < expr.designators().size(); ++i) {
    const Token &name = expr.designators()[i];
    auto found =
        std::find_if(owner->fields.begin(), owner->fields.end(),
                     [&](const FieldInfo &field) {
                       return field.declaration->name().lexeme == name.lexeme;
                     });
    if (found == owner->fields.end()) {
      report(name,
             "Unknown instance field '" + name.lexeme + "' in struct '" +
                 owner->name.lexeme + "'.",
             "GTI-S2091");
      valid = false;
      continue;
    }
    const std::size_t index = std::distance(owner->fields.begin(), found);
    if (inputs[index] != nullptr) {
      report(name,
             "Duplicate designated initializer for field '" + name.lexeme +
                 "'.",
             "GTI-S2091");
      valid = false;
      continue;
    }
    inputs[index] = expr.arguments()[i].get();
    const bool reference = types[index].kind == SemanticType::Reference;
    SemanticType actual =
        reference ? analyze(expr.arguments()[i])
                  : analyzeInitializer(expr.arguments()[i], types[index]);
    // The destination is already selected. As at a by-value call boundary,
    // permit one implicit constructor after exact initialization fails.
    // Reference fields always bind the original place.
    bool converted = false;
    if (!reference && types[index].kind == SemanticType::Class &&
        actual != types[index] &&
        !isOwnershipAssignable(types[index], actual, expr.arguments()[i]) &&
        implicitArgumentPotential(expr.arguments()[i], actual, types[index])) {
      if (!applyImplicitArgument(expr.arguments()[i], actual, types[index],
                                 found->declaration->name())) {
        valid = false;
        continue;
      }
      actual = types[index];
      converted = true;
    }
    if (reference && actual != SemanticType::Unknown) {
      const auto before = diagnostics.size();
      validateReferenceBinding(types[index], actual, expr.arguments()[i]);
      if (diagnostics.size() != before)
        valid = false;
    }
    if (owner->storedReference)
      arguments[index] = {.type = actual, .expression = &expr.arguments()[i]};
    const bool needsExplicitNumericConversion =
        actual != types[index] && isNumeric(actual) &&
        isNumeric(types[index]) &&
        !isContextualIntegerLiteral(expr.arguments()[i].get());
    if (!reference && !converted && actual != SemanticType::Unknown &&
        (needsExplicitNumericConversion ||
         !isOwnershipAssignable(types[index], actual, expr.arguments()[i]))) {
      Diagnostic diagnostic =
          makeDiagnostic("GTI-S2091", DiagnosticPhase::Semantics, name,
                         "Cannot initialize designated field '" + name.lexeme +
                             "' of type '" + typeSpelling(types[index]) +
                             "' from '" + typeSpelling(actual) + "'.");
      if (actual == types[index] && isMoveOnlyOwnerType(actual)) {
        diagnostic.hints.emplace_back(
            "This field is move-only; transfer a named owner with std::move, "
            "or supply a fresh value.");
      }
      if (needsExplicitNumericConversion) {
        diagnostic.hints.emplace_back(
            "Designated construction requires an exact numeric field type; "
            "convert this value explicitly to '" +
            typeSpelling(types[index]) + "'.");
      }
      diagnostic.related.push_back(
          {tokenSpan(found->declaration->name()), "Field declared here."});
      diagnostics.push_back(std::move(diagnostic));
      valid = false;
    }
    const auto &member = owner->members.at(name.lexeme);
    if (types[index].kind == SemanticType::StringView ||
        types[index].kind == SemanticType::CString)
      noteLocalTextEscape(expr.arguments()[i], LocalTextEscapeKind::Storage,
                          "stored in a field");
    if ((types[index].kind == SemanticType::StringView ||
         types[index].kind == SemanticType::CString) &&
        isOwnerDependentTextExpression(expr.arguments()[i])) {
      // The struct value carries the argument's owner dependency at this
      // field (L-OWN-02), as a constructor that stores a text parameter does.
      const SymbolId field = toolingSymbolFor(member.symbol);
      auto dependencies =
          directTextField(target, field)
              ? textFieldOwnerDependency(expr.arguments()[i], field)
              : std::vector<SemanticLoanDependency>{};
      const bool restrictedOwner =
          !dependencies.empty() &&
          (!textPublicationOwner(target) ||
           !constructionKeepsPublishedText(target, nullptr));
      if (restrictedOwner)
        dependencies.clear();
      if (!dependencies.empty()) {
        textOrigins.push_back({.resultFields = {field},
                               .origin = BorrowOriginKind::Argument,
                               .parameter = index,
                               .access = AccessMode::ReadOnly});
      }
    }
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(name),
         .kind = SemanticOccurrenceKind::Expression,
         .symbol = toolingSymbolFor(member.symbol),
         .roles = OccurrenceRole::Reference | OccurrenceRole::Write,
         .name = name.lexeme,
         .type = types[index]});
  }
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    if (inputs[index] == nullptr) {
      const VariableDecl &field = *owner->fields[index].declaration;
      inputs[index] = field.initializer().get();
      if (inputs[index] == nullptr) {
        report(expr.brace(),
               "Missing initializer for field '" + field.name().lexeme +
                   "'; the field has no declaration default.",
               "GTI-S2091");
        valid = false;
      } else {
        recordDefaultArgumentDependencies(std::span(&inputs[index], 1));
        const SemanticType actual = semanticModel.typeOf(*inputs[index]);
        if (owner->storedReference)
          arguments[index] = {.type = actual,
                              .expression = &field.initializer()};
        if (actual != types[index] && isNumeric(actual) &&
            isNumeric(types[index]) &&
            !isContextualIntegerLiteral(inputs[index])) {
          report(expr.brace(),
                 "Default initializer for designated field '" +
                     field.name().lexeme +
                     "' requires an explicit conversion to '" +
                     typeSpelling(types[index]) + "'.",
                 "GTI-S2091");
          valid = false;
        }
      }
    }
  }
  if (valid && owner->storedReference) {
    // Use the ordinary binding, exclusivity, lifetime and publication checks.
    analyzeConstructorCallArguments(expr, target.classId, target.arguments,
                                    target.valueArguments, std::move(arguments),
                                    expr.brace());
    return;
  }
  if (valid) {
    ResolvedConstructionInfo construction{
        .constructor = constructor.id,
        .declaration = constructor.declaration,
        .constructedType = target,
        .parameterTypes = std::move(types),
        .designatedArguments = std::move(inputs)};
    if (!textOrigins.empty()) {
      construction.borrowOrigin = BorrowOriginKind::Argument;
      construction.borrowArgument = textOrigins.front().parameter;
      construction.borrowAccess = AccessMode::ReadOnly;
      construction.borrowFields = std::move(textOrigins);
      construction.dependentTextPublication = true;
    }
    semanticModel.record(expr, std::move(construction));
  }
  currentType = valid ? target : SemanticType::Unknown;
}

auto SemanticVisitor::Impl::visitDirectInitializerExpr(
    const DirectInitializer &expr) -> void {
  if (!expr.designators().empty()) {
    analyzeDesignatedInitializer(expr);
    return;
  }
  std::vector<SemanticType> argumentTypes;
  argumentTypes.reserve(expr.arguments().size());
  const auto argumentUses =
      contextualInitializerType
          ? constructorArgumentResultUses(*contextualInitializerType,
                                          expr.arguments().size())
          : std::vector<std::optional<ResultUseStep>>{};
  bool deferredCallableTail = false;
  for (std::size_t index = 0; index < expr.arguments().size(); ++index) {
    const ExprPtr &argument = expr.arguments()[index];
    deferredCallableTail = deferredCallableTail ||
                           isDesignatedArgument(argument) ||
                           isContextualCallableResultArgument(argument);
    std::optional<ResultUseScope> argumentUse;
    if (index < argumentUses.size() && argumentUses[index])
      argumentUse.emplace(*this, argument.get(),
                          std::vector{*argumentUses[index]},
                          ResultUseAccess::Unknown);
    argumentTypes.emplace_back(deferredCallableTail ? SemanticType::Unknown
                                                    : analyze(argument));
  }

  if (!contextualInitializerType) {
    report(expr.brace(),
           "'auto' cannot use direct brace initialization because the "
           "constructed class type is not known; use 'auto name = "
           "Type(arguments)'.",
           "GTI-S2028");
    currentType = SemanticType::Unknown;
    return;
  }

  const SemanticType targetType = *contextualInitializerType;
  if (targetType == SemanticType::Unknown) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (targetType.kind != SemanticType::Class) {
    if (targetType.kind == SemanticType::Reference) {
      report(expr.brace(),
             "Direct brace construction cannot initialize a reference; "
             "bind an existing addressable value with '='.",
             "GTI-S2038");
    } else if (targetType.kind == SemanticType::Array) {
      report(expr.brace(),
             "Direct brace construction is limited to classes and "
             "structs; initialize a fixed array with '= {...}'.",
             "GTI-S2038");
    } else if (targetType.kind == SemanticType::Enum) {
      report(expr.brace(),
             "Scoped enums require an explicit enumerator initializer "
             "with '='.",
             "GTI-S2038");
    } else {
      report(expr.brace(),
             "Direct brace construction is limited to classes and "
             "structs.",
             "GTI-S2038");
    }
    currentType = SemanticType::Unknown;
    return;
  }

  analyzeConstructorCall(expr, targetType.classId, targetType.arguments,
                         targetType.valueArguments, argumentTypes,
                         expr.arguments(), expr.brace());
}

auto SemanticVisitor::Impl::visitDereferenceSetExpr(const DereferenceSet &expr)
    -> void {
  const SemanticType ownerType = analyzeProjectionBase(expr.object());
  const bool simpleAssignment = expr.oper().kind == TokenKind::EQUAL;
  SemanticType valueTarget = SemanticType::Unknown;
  bool mutableTarget = isMutableObject(expr.object());
  if (ownerType.kind == SemanticType::RawPointer) {
    if (rejectCOpaquePointeeOperation(ownerType, expr.dereference(),
                                      "raw-pointer dereference")) {
      analyze(expr.value());
      currentType = SemanticType::Unknown;
      return;
    }
    if (ownerType.arguments.size() != 1 ||
        ownerType.arguments.front() == SemanticType::Void) {
      report(expr.dereference(), "void* cannot be dereferenced.", "GTI-S2056");
    } else {
      valueTarget = ownerType.arguments.front();
    }
    mutableTarget = ownerType.pointerAccess == AccessMode::Mutable;
    if (valueTarget != SemanticType::Unknown && mutableTarget) {
      requireUnsafe(expr, UnsafeOperationKind::RawDereference,
                    expr.dereference(), "Raw pointer dereference");
      validateRawPointerAccess(expr.object(), expr.dereference(),
                               AccessMode::Mutable);
    }
  } else if (ownerType.kind == SemanticType::Class ||
             (ownerType.kind == SemanticType::TypeParameter &&
              hasSymbolicOperatorRequirement(OverloadedOperator::Dereference,
                                             ownerType))) {
    const std::optional<CallableCandidate> selected =
        resolveOperator(expr, OverloadedOperator::Dereference, expr.object(),
                        ownerType, expr.dereference(), {}, {}, false,
                        std::nullopt, std::nullopt, !simpleAssignment);
    if (selected) {
      valueTarget = callExpressionType(selected->returnType);
      mutableTarget =
          selected->returnType.kind == SemanticType::Reference &&
          selected->returnType.referenceAccess == AccessMode::Mutable;
    }
  } else if (ownerType != SemanticType::Unknown) {
    report(expr.dereference(),
           "Dereference assignment requires an owning value or a class "
           "defining operator*.",
           "GTI-S2022");
  }

  SemanticPlace targetPlace = semanticPlace(expr.object());
  if (targetPlace.root != nullptr) {
    targetPlace.projections.push_back(
        {.kind = PlaceProjectionKind::Dereference});
  }
  const std::optional<OverloadedOperator> mutationOperator =
      compoundOperator(expr.oper().kind);
  const bool overloadedMutation = !simpleAssignment && mutationOperator &&
                                  valueTarget.kind == SemanticType::Class;
  const bool preferReadOnlyRhsProjection =
      simpleAssignment && ownerType.kind != SemanticType::RawPointer &&
      mutableTarget;
  if (preferReadOnlyRhsProjection) {
    ++preferReadOnlySubscriptReceiverDepth;
  }
  const SemanticType valueType =
      simpleAssignment
          ? analyzeInitializer(expr.value(), valueTarget)
          : analyzeOperatorArgument(expr.value(), valueTarget,
                                    compoundOperator(expr.oper().kind));
  if (preferReadOnlyRhsProjection) {
    --preferReadOnlySubscriptReceiverDepth;
  }
  if (simpleAssignment && ownerType.kind != SemanticType::RawPointer &&
      (valueTarget.kind == SemanticType::StringView ||
       valueTarget.kind == SemanticType::CString))
    noteLocalTextEscape(expr.value(), LocalTextEscapeKind::Storage,
                        "assigned through a checked reference");
  if (!mutableTarget) {
    report(expr.dereference(),
           ownerType.kind == SemanticType::RawPointer
               ? "Cannot write through const raw "
                 "pointer memory."
               : "Dereference assignment requires "
                 "mutable access.",
           "GTI-S2002");
  } else if (!overloadedMutation) {
    if (targetPlace.root != nullptr) {
    }
  }
  if (simpleAssignment &&
      assignsWithOperator(valueTarget, valueType, targetPlace)) {
    currentType = SemanticType::Unknown;
    if (mutableTarget)
      callAssignmentOperator(expr, expr.oper(), expr.object(), valueTarget,
                             valueType, expr.value(), targetPlace);
    return;
  }
  if (simpleAssignment && !isOwnershipAssignment(valueTarget, valueType,
                                                 expr.value(), targetPlace)) {
    const ExpressionInfo *valueInfo =
        semanticModel.findExpression(*expr.value());
    const bool moving =
        valueInfo != nullptr && valueInfo->category == ValueCategory::Value;
    const bool sameType =
        valueTarget == valueType && valueTarget != SemanticType::Unknown;
    report(expressionToken(expr.value()),
           sameType
               ? "Cannot " + std::string(moving ? "move" : "copy") +
                     " assign type '" + typeSpelling(valueTarget) +
                     "' through a dereference: that assignment is unavailable."
               : "Cannot assign a value of type '" + typeSpelling(valueType) +
                     "' through a dereference of type '" +
                     typeSpelling(valueTarget) + "'.",
           "GTI-S2003");
    if (sameType && !moving && typeTraits(valueTarget).moveAssignable) {
      diagnostics.back().hints.emplace_back(
          "Use an owned value or explicit std::move(source) to transfer "
          "ownership, or clone the value when the source must be preserved.");
    }
  }
  if (overloadedMutation && mutableTarget) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, *mutationOperator, expr.object(), valueTarget, expr.oper(),
        std::span<const SemanticType>(&valueType, 1),
        std::span<const ExprPtr>(&expr.value(), 1), false, std::nullopt,
        OperatorReceiverState{.place = targetPlace, .mutableReceiver = true});
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }
  if (!simpleAssignment && !overloadedMutation) {
    validateCompoundAssignment(expr.oper(), valueTarget, valueType,
                               expr.value().get());
  }
  if (ownerType.kind == SemanticType::RawPointer && simpleAssignment &&
      mutableTarget &&
      isOwnershipAssignment(valueTarget, valueType, expr.value(),
                            targetPlace)) {
    assignRawPointerFields(targetPlace, expr.value().get());
  }
  currentType = valueTarget;
}

auto SemanticVisitor::Impl::visitPlaceSetExpr(const PlaceSet &expr) -> void {
  const SemanticType targetType = analyzeProjectionBase(expr.target());
  const ExpressionInfo *target = semanticModel.findExpression(*expr.target());
  const bool mutableTarget = target != nullptr &&
                             target->category == ValueCategory::Place &&
                             target->access == AccessMode::Mutable;
  const bool simpleAssignment = expr.oper().kind == TokenKind::EQUAL;
  const SemanticType valueType =
      simpleAssignment
          ? analyzeInitializer(expr.value(), targetType)
          : analyzeOperatorArgument(expr.value(), targetType,
                                    compoundOperator(expr.oper().kind));
  if (simpleAssignment && (targetType.kind == SemanticType::StringView ||
                           targetType.kind == SemanticType::CString))
    noteLocalTextEscape(expr.value(), LocalTextEscapeKind::Storage,
                        "assigned through a checked reference");
  if (targetType == SemanticType::Unknown) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (!mutableTarget) {
    report(expr.oper(),
           "Assignment requires a mutable place; an owned call result or "
           "read-only reference is not writable.",
           "GTI-S2002");
    currentType = targetType;
    return;
  }

  const SemanticPlace targetPlace = semanticPlace(expr.target());
  if (targetPlace.root != nullptr) {
  }
  // Unlike a source operator's reserved projection, an ordinary accessor
  // executes fully before the right operand. Its mutable result remains
  // borrowed until the store, so later operands cannot access that owner.
  if (const auto production = transientBorrowProduction(expr.target());
      production && production->access == AccessMode::Mutable) {
    std::vector<SemanticLoanPlace> reads;
    std::vector<TransientBorrowProduction> productions;
    appendTransientReadPlaces(expr.value(), reads, productions);
    std::vector<SemanticLoanPlace> mutations;
    appendTransientMutationPlaces(expr.value(), mutations);
    const auto overlaps = [&](const SemanticLoanPlace &place) {
      return loanPlacesOverlap(production->place, place);
    };
    if (std::any_of(reads.begin(), reads.end(), overlaps) ||
        std::any_of(mutations.begin(), mutations.end(), overlaps)) {
      report(expr.oper(),
             "The right operand accesses storage still mutably borrowed "
             "by the assignment target.",
             "GTI-S2017");
      diagnostics.back().related.push_back(
          {tokenSpan(expressionToken(expr.target())),
           "This target produces the mutable reference before the right "
           "operand is evaluated."});
    }
  }
  const auto mutationOperator = compoundOperator(expr.oper().kind);
  if (!simpleAssignment && mutationOperator &&
      targetType.kind == SemanticType::Class) {
    const auto selected = resolveOperator(
        expr, *mutationOperator, expr.target(), targetType, expr.oper(),
        std::span<const SemanticType>(&valueType, 1),
        std::span<const ExprPtr>(&expr.value(), 1));
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }
  if (simpleAssignment &&
      assignsWithOperator(targetType, valueType, targetPlace)) {
    callAssignmentOperator(expr, expr.oper(), expr.target(), targetType,
                           valueType, expr.value(), targetPlace);
    return;
  }
  if (simpleAssignment && !isOwnershipAssignment(targetType, valueType,
                                                 expr.value(), targetPlace)) {
    report(expressionToken(expr.value()),
           "Cannot assign a value of type '" + typeSpelling(valueType) +
               "' to a mutable place of type '" + typeSpelling(targetType) +
               "'.",
           "GTI-S2003");
  } else if (simpleAssignment && targetPlace.root != nullptr) {
    reinitializePlace(targetPlace);
    assignRawPointerFields(targetPlace, expr.value().get());
  } else if (!simpleAssignment) {
    validateCompoundAssignment(expr.oper(), targetType, valueType,
                               expr.value().get());
  }
  currentType = targetType;
}

auto SemanticVisitor::Impl::visitGetExpr(const Get &expr) -> void {
  // A field read uses its object through that field. A member callee has no
  // use of its own: its call keyed the receiver's use to the object.
  SemanticType objectType = SemanticType::Unknown;
  // The `operator->` step's referent is used through this field or, for a
  // callee, through the member its call names.
  std::optional<ResultUse> arrowUse;
  {
    const std::optional<ResultUse> use = resultUseFor(expr);
    if (use && expr.access().kind == TokenKind::ARROW)
      arrowUse = ResultUse{
          .expression = &expr,
          .steps = use->arrowCallee ? use->steps
                                    : prependResultUseStep(
                                          {.kind = ResultUseStep::Kind::Field,
                                           .name = expr.name().lexeme},
                                          use),
          .top = use->top};
    std::optional<ResultUseScope> objectUse;
    if (use && consultsResultUse(expr.object().get()))
      objectUse.emplace(
          *this, expr.object().get(),
          arrowUse
              ? prependResultUseStep({.kind = ResultUseStep::Kind::Operator,
                                      .operation = OverloadedOperator::Arrow},
                                     arrowUse)
              : prependResultUseStep({.kind = ResultUseStep::Kind::Field,
                                      .name = expr.name().lexeme},
                                     use),
          use->top);
    objectType = analyzeProjectionBase(expr.object());
  }
  if (foldAttributeMemberRead(expr, objectType)) {
    return;
  }
  if (expr.access().kind == TokenKind::ARROW) {
    objectType =
        arrowTargetType(expr, expr.object(), objectType, expr.access(), false,
                        readOnlyAccessorOperator(arrowUse, objectType,
                                                 OverloadedOperator::Arrow));
    if (objectType == SemanticType::Unknown) {
      currentType = SemanticType::Unknown;
      return;
    }
  }
  if (expr.name().completion) {
    const ExpressionInfo *receiver =
        semanticModel.findExpression(*expr.object());
    const bool mutableReceiver = receiver != nullptr &&
                                 receiver->category == ValueCategory::Place &&
                                 receiver->access == AccessMode::Mutable;
    captureMemberCompletion(expr.name(), objectType, mutableReceiver);
    currentType = SemanticType::Unknown;
    return;
  }
  const bool generatedRangeEndpoint =
      expr.name().generated &&
      (expr.name().lexeme == "begin" || expr.name().lexeme == "begin_mut" ||
       expr.name().lexeme == "end");
  const std::optional<SemanticType> symbolicRangeMember =
      objectType.kind == SemanticType::TypeParameter
          ? symbolicRangeMemberReturnType(objectType, expr.name().lexeme)
          : std::nullopt;
  if (symbolicRangeMember && expr.name().lexeme != "size" &&
      !generatedRangeEndpoint) {
    report(expr.name(),
           "Direct structural range endpoint extraction is not supported "
           "yet. Use range-based for iteration.",
           "GTI-S2029");
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbolicRangeMember) {
    if (!analyzingCallCallee) {
      report(expr.name(),
             "Structural range member names must be called immediately.");
    }
    currentType = SemanticType::Function;
    return;
  }
  if (containsOpenTypeParameter(objectType) &&
      symbolicMemberReturnType(objectType, expr.name().lexeme, true)) {
    if (!analyzingCallCallee) {
      report(expr.name(), "Required member names must be called immediately.");
    }
    currentType = SemanticType::Function;
    return;
  }
  if (objectType.kind == SemanticType::Array) {
    const bool generatedRangeEndpoint =
        expr.name().generated &&
        (expr.name().lexeme == "begin" || expr.name().lexeme == "begin_mut" ||
         expr.name().lexeme == "end");
    if (expr.name().lexeme == "size" || expr.name().lexeme == "as_span" ||
        generatedRangeEndpoint) {
      if (!analyzingCallCallee) {
        report(expr.name(),
               "Function names must be called; function values are not "
               "supported yet.");
      }
      currentType = SemanticType::Function;
    } else {
      report(expr.name(),
             "Unknown fixed array member '" + expr.name().lexeme + "'.",
             "GTI-S2016");
      currentType = SemanticType::Unknown;
    }
    return;
  }
  if (objectType.kind == SemanticType::StringView) {
    if (expr.name().lexeme == "size" || expr.name().lexeme == "empty" ||
        textViewMemberFactory(expr.name().lexeme).has_value()) {
      if (!analyzingCallCallee) {
        report(expr.name(),
               "Function names must be called; function values are not "
               "supported yet.");
      }
      currentType = SemanticType::Function;
    } else {
      report(expr.name(),
             "Unknown std::string_view member '" + expr.name().lexeme + "'.",
             "GTI-S2035");
      currentType = SemanticType::Unknown;
    }
    return;
  }
  const MemberInfo *member = resolveMember(
      objectType, expr.name(),
      analyzingCallCallee ? std::nullopt : std::optional{AccessMode::ReadOnly});
  if (member == nullptr) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (objectType.kind == SemanticType::Class && objectType.classId != 0 &&
      objectType.classId <= classes.size() &&
      classInfo(objectType.classId).kind == ClassKind::Union) {
    requireUnsafe(expr, UnsafeOperationKind::UnionMember, expr.name(),
                  "Union member access");
  }
  if (member->symbol.staticMember) {
    report(expr.name(),
           "Static member '" + expr.name().lexeme +
               "' must be accessed through its class or struct name.",
           "GTI-S2039");
    currentType = SemanticType::Unknown;
    return;
  }
  const SemanticType memberType =
      substituteSymbol(member->symbol, objectType).type;
  currentType = memberType.kind == SemanticType::Reference &&
                        memberType.arguments.size() == 1
                    ? memberType.arguments.front()
                    : memberType;
  if (currentType == SemanticType::Function && !analyzingCallCallee) {
    report(expr.name(),
           "Function names must be called; function values are not "
           "supported yet.");
    // An explicit call can have effects, even on a read-only receiver. Offer
    // it for review only when the declaration itself proves a zero-arg call.
    if (expr.access().kind == TokenKind::DOT && !expr.name().generated &&
        !macroExpansionDepth && !macroContext(expr.name()) &&
        !instanceAnalysisActive &&
        classInfo(objectType)->kind != ClassKind::Union &&
        member->symbol.overloads.size() == 1) {
      const CallableCandidate &method = member->symbol.overloads.front();
      if (method.declarationRecord && method.declaration &&
          !method.declaration->isConsteval() &&
          !method.record().macroExpansion && !method.compilerPrivate &&
          !method.record().requiresUnsafe && !method.staticMember &&
          method.receiverMutability == ReceiverMutability::ReadOnly &&
          method.parameterTypes.empty() && !method.parameterPack &&
          method.record().genericParameters.empty() &&
          method.requirements.empty() &&
          method.returnType != SemanticType::Void &&
          !semanticModel.isCompilerPrivateType(method.returnType) &&
          canAccessMember(method.access, method.ownerClass, objectType)) {
        auto insertion = tokenSpan(expr.name());
        insertion.start = insertion.end;
        diagnostics.back().fixes.push_back(
            {.span = std::move(insertion),
             .replacement = "()",
             .message = "Call '" + expr.name().lexeme + "()'",
             .preferred = false,
             .applicability = RepairApplicability::RequiresReview});
      }
    }
  }
}

auto SemanticVisitor::Impl::visitGroupingExpr(const Grouping &expr) -> void {
  if (discardedResults.contains(&expr))
    discardResult(expr.expression());
  if (expr.unsafeKeyword())
    enterUnsafeRegion(*expr.unsafeKeyword(), true);
  {
    const ResultUseScope use(*this, expr.expression().get(),
                             resultUseFor(expr));
    currentType = analyze(expr.expression());
    if (currentType == SemanticType::Unknown) {
      const auto cause =
          requestSession.recoveryCauses.find(expr.expression().get());
      if (cause != requestSession.recoveryCauses.end())
        requestSession.recoveryCauses.insert_or_assign(&expr, cause->second);
    }
  }
  if (expr.unsafeKeyword())
    leaveUnsafeRegion();
}

auto SemanticVisitor::Impl::visitIndexExpr(const Index &expr) -> void {
  // The object is used through operator[], whose own accessor pair follows
  // this subscript's use.
  const std::optional<ResultUse> use = resultUseFor(expr);
  SemanticType objectType = SemanticType::Unknown;
  {
    std::optional<ResultUseScope> objectUse;
    if (use && consultsResultUse(expr.object().get()))
      objectUse.emplace(
          *this, expr.object().get(),
          prependResultUseStep(
              operatorResultUseStep(OverloadedOperator::Subscript), use),
          use->top);
    objectType = analyzeProjectionBase(expr.object());
  }
  const SemanticType indexType = analyzeOperatorArgument(
      expr.index(), objectType, OverloadedOperator::Subscript);
  semanticModel.recordPlaceSelection(expr, nextPlaceSelectionId++);
  if (objectType.kind == SemanticType::RawPointer) {
    if (rejectCOpaquePointeeOperation(objectType, expr.bracket(),
                                      "raw-pointer indexing")) {
      currentType = SemanticType::Unknown;
      return;
    }
    const bool validIndex =
        isInteger(indexType) || indexType == SemanticType::Unknown;
    if (!validIndex) {
      report(expressionToken(expr.index()),
             "Raw pointer index must have an integer type.", "GTI-S2056");
    }
    const bool validPointee =
        objectType.arguments.size() == 1 &&
        objectType.arguments.front() != SemanticType::Void;
    if (!validPointee) {
      report(expr.bracket(), "void* cannot be indexed.", "GTI-S2056");
      currentType = SemanticType::Unknown;
    } else {
      currentType = objectType.arguments.front();
    }
    if (validIndex && validPointee) {
      requireUnsafe(expr, UnsafeOperationKind::RawIndex, expr.bracket(),
                    "Raw pointer indexing");
      validateRawPointerAccess(expr.object(), expr.bracket(),
                               AccessMode::ReadOnly);
    }
    return;
  }
  if (objectType.kind == SemanticType::StringView) {
    currentType = analyzeStringViewIndexAfterOperands(
        expr.object(), expr.index(), indexType, expr.bracket());
    return;
  }
  if (objectType.kind == SemanticType::Class ||
      (objectType.kind == SemanticType::TypeParameter &&
       hasSymbolicOperatorRequirement(
           OverloadedOperator::Subscript, objectType,
           std::span<const SemanticType>(&indexType, 1)))) {
    const bool mutableReferenceContext =
        contextualInitializerType &&
        contextualInitializerType->kind == SemanticType::Reference &&
        contextualInitializerType->referenceAccess == AccessMode::Mutable;
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, OverloadedOperator::Subscript, expr.object(), objectType,
        expr.bracket(), std::span<const SemanticType>(&indexType, 1),
        std::span<const ExprPtr>(&expr.index(), 1), false, std::nullopt,
        std::nullopt, false,
        (preferReadOnlySubscriptReceiverDepth != 0 &&
         !mutableReferenceContext) ||
            readOnlyAccessorOperator(use, objectType,
                                     OverloadedOperator::Subscript));
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }
  currentType = analyzeArrayIndexAfterOperands(objectType, expr.index(),
                                               indexType, expr.bracket());
}

auto SemanticVisitor::Impl::visitIndexSetExpr(const IndexSet &expr) -> void {
  const SemanticType objectType = analyzeProjectionBase(expr.object());
  const SemanticType indexType = analyzeOperatorArgument(
      expr.index(), objectType, OverloadedOperator::Subscript);
  const bool simpleAssignment = expr.oper().kind == TokenKind::EQUAL;
  semanticModel.recordPlaceSelection(expr, nextPlaceSelectionId++);
  if (objectType.kind == SemanticType::StringView) {
    const SemanticType elementType = analyzeStringViewIndexAfterOperands(
        expr.object(), expr.index(), indexType, expr.bracket());
    const SemanticType valueType =
        simpleAssignment
            ? analyzeInitializer(expr.value(), elementType)
            : analyzeOperatorArgument(expr.value(), elementType,
                                      compoundOperator(expr.oper().kind));
    report(expr.bracket(),
           "Cannot assign through std::string_view; character access is "
           "read-only.",
           "GTI-S2035");
    if (simpleAssignment &&
        !isAssignable(elementType, valueType, expr.value().get())) {
      report(expressionToken(expr.value()),
             "Cannot assign a value of type '" + typeSpelling(valueType) +
                 "' to a string-view character of type 'char'.",
             "GTI-S2003");
    }
    currentType = elementType;
    return;
  }
  SemanticType elementType = SemanticType::Unknown;
  const ResolvedOperatorInfo *resolvedOperator = nullptr;
  if (objectType.kind == SemanticType::RawPointer) {
    if (rejectCOpaquePointeeOperation(objectType, expr.bracket(),
                                      "raw-pointer indexing")) {
      analyze(expr.value());
      currentType = SemanticType::Unknown;
      return;
    }
    const bool validIndex =
        isInteger(indexType) || indexType == SemanticType::Unknown;
    if (!validIndex) {
      report(expressionToken(expr.index()),
             "Raw pointer index must have an integer type.", "GTI-S2056");
    }
    const bool validPointee =
        objectType.arguments.size() == 1 &&
        objectType.arguments.front() != SemanticType::Void;
    if (!validPointee) {
      report(expr.bracket(), "void* cannot be indexed.", "GTI-S2056");
    } else {
      elementType = objectType.arguments.front();
    }
    if (validIndex && validPointee &&
        objectType.pointerAccess == AccessMode::Mutable) {
      requireUnsafe(expr, UnsafeOperationKind::RawIndex, expr.bracket(),
                    "Raw pointer indexing");
      validateRawPointerAccess(expr.object(), expr.bracket(),
                               AccessMode::Mutable);
    }
  } else if (objectType.kind == SemanticType::Class ||
             (objectType.kind == SemanticType::TypeParameter &&
              hasSymbolicOperatorRequirement(
                  OverloadedOperator::Subscript, objectType,
                  std::span<const SemanticType>(&indexType, 1)))) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, OverloadedOperator::Subscript, expr.object(), objectType,
        expr.bracket(), std::span<const SemanticType>(&indexType, 1),
        std::span<const ExprPtr>(&expr.index(), 1), false, std::nullopt,
        std::nullopt, !simpleAssignment);
    if (selected) {
      elementType = callExpressionType(selected->returnType);
      resolvedOperator = simpleAssignment
                             ? semanticModel.findOperator(expr)
                             : semanticModel.findProjectionOperator(expr);
    }
  } else {
    elementType = analyzeArrayIndexAfterOperands(objectType, expr.index(),
                                                 indexType, expr.bracket());
  }
  SemanticPlace targetPlace = semanticPlace(expr);
  const std::optional<OverloadedOperator> mutationOperator =
      compoundOperator(expr.oper().kind);
  const bool overloadedMutation = !simpleAssignment && mutationOperator &&
                                  elementType.kind == SemanticType::Class;
  const bool trackedFixedArrayElement =
      objectType.kind == SemanticType::Array && targetPlace.root != nullptr &&
      !targetPlace.projections.empty() &&
      (targetPlace.projections.back().kind ==
           PlaceProjectionKind::ConstantIndex ||
       targetPlace.projections.back().kind ==
           PlaceProjectionKind::DynamicIndex);
  bool targetStateValid = true;
  if (trackedFixedArrayElement) {
    if (!simpleAssignment) {
      if (const ProjectedValueState *state =
              unavailableProjectedState(targetPlace)) {
        reportUnavailablePlace(expr.bracket(), *state, &targetPlace);
        targetStateValid = false;
      }
    } else if (const ProjectedValueState *state =
                   unavailableAncestorState(targetPlace)) {
      reportUnavailablePlace(expr.bracket(), *state, &targetPlace);
      targetStateValid = false;
    }
  }
  const bool preferReadOnlyRhsSubscripts =
      simpleAssignment && resolvedOperator != nullptr &&
      resolvedOperator->returnType.kind == SemanticType::Reference &&
      resolvedOperator->returnType.referenceAccess == AccessMode::Mutable;
  if (preferReadOnlyRhsSubscripts) {
    ++preferReadOnlySubscriptReceiverDepth;
  }
  const SemanticType valueType =
      simpleAssignment
          ? analyzeInitializer(expr.value(), elementType)
          : analyzeOperatorArgument(expr.value(), elementType,
                                    compoundOperator(expr.oper().kind));
  if (preferReadOnlyRhsSubscripts) {
    --preferReadOnlySubscriptReceiverDepth;
  }
  const SemanticPlace movedSource = movedSourcePlace(expr.value());
  const bool directSelfMove =
      trackedFixedArrayElement && samePlace(targetPlace, movedSource);
  bool uncertainMoveAlias = false;
  if (trackedFixedArrayElement && movedSource.root != nullptr &&
      !directSelfMove) {
    const PlaceRelationResult relation =
        placeRelation(placeKey(targetPlace), placeKey(movedSource));
    uncertainMoveAlias = !relation.compatibleDomain ||
                         relation.relation == PlaceRelation::MayAlias ||
                         relation.relation == PlaceRelation::LeftStrictPrefix ||
                         relation.relation == PlaceRelation::RightStrictPrefix;
  }
  if (directSelfMove) {
    report(expr.bracket(), "Cannot move a place into itself.", "GTI-S2018");
  } else if (uncertainMoveAlias) {
    report(expr.bracket(),
           "Cannot assign a moved value through an index that may alias "
           "its source place.",
           "GTI-S2018");
  }
  const bool mutableElement =
      objectType.kind == SemanticType::RawPointer
          ? objectType.pointerAccess == AccessMode::Mutable
      : resolvedOperator != nullptr
          ? resolvedOperator->returnType.kind == SemanticType::Reference &&
                resolvedOperator->returnType.referenceAccess ==
                    AccessMode::Mutable
          : isMutableObject(expr.object());
  if (!mutableElement) {
    if (objectType.kind == SemanticType::RawPointer) {
      report(expr.bracket(), "Cannot write through const raw pointer memory.",
             "GTI-S2002");
    } else if (objectType.kind == SemanticType::Class ||
               objectType.kind == SemanticType::TypeParameter) {
      report(expr.bracket(),
             "operator[] does not provide mutable element access.",
             "GTI-S2002");
    } else if (!reportReceiverRestrictedMutation(expr.object())) {
      report(expr.bracket(),
             "Cannot assign through an immutable fixed array binding.",
             "GTI-S2002");
      appendReadOnlyPlaceContext(diagnostics.back(), expr.object());
    }
  } else if (!overloadedMutation) {
  }
  if (simpleAssignment &&
      assignsWithOperator(elementType, valueType, targetPlace)) {
    currentType = SemanticType::Unknown;
    if (mutableElement && targetStateValid && !directSelfMove &&
        !uncertainMoveAlias)
      callAssignmentOperator(expr, expr.oper(), expr.object(), elementType,
                             valueType, expr.value(), targetPlace);
    return;
  }
  const bool valueAssignable =
      !simpleAssignment ||
      isOwnershipAssignment(elementType, valueType, expr.value(), targetPlace);
  // Preserve a conditional text-storage obligation in the open generic
  // body. Concrete non-text instances clear and rederive their contracts;
  // forwarding helpers need this relation before the writer is instantiated.
  // A checked source accessor publishes a typed mutable place. Its retaining
  // write is proved in MIR against the actual owner and source dependencies;
  // this is not the ownerless-only fixed-array/raw-storage contract.
  const auto *accessor =
      resolvedOperator ? semanticModel.findFunction(resolvedOperator->function)
                       : nullptr;
  const bool checkedRetainingAccessor =
      resolvedOperator && mutableElement &&
      resolvedOperator->dispatch == CallDispatch::Static &&
      resolvedOperator->borrowOrigin == BorrowOriginKind::Receiver &&
      resolvedOperator->borrowFields.empty() &&
      resolvedOperator->borrowArguments.empty() && accessor &&
      accessor->bodyDeclaration() && accessor->linkage == LanguageLinkage::Gti;
  const bool retainingReceiver =
      hasMirRetainingReceiver(targetPlace) || checkedRetainingAccessor;
  if (simpleAssignment && !overloadedMutation && !retainingReceiver &&
      objectType.kind == SemanticType::Array &&
      elementType.kind == SemanticType::TypeParameter)
    (void)requireOwnerlessTextParameter(expr.value());
  if (simpleAssignment && !checkedRetainingAccessor &&
      objectType.kind != SemanticType::RawPointer &&
      (elementType.kind == SemanticType::StringView ||
       elementType.kind == SemanticType::CString))
    noteLocalTextEscape(expr.value(), LocalTextEscapeKind::Storage,
                        "assigned through a checked index");
  if (simpleAssignment && !valueAssignable) {
    report(expressionToken(expr.value()),
           "Cannot assign a value of type '" + typeSpelling(valueType) +
               "' to an array element of type '" + typeSpelling(elementType) +
               "'.",
           "GTI-S2003");
  }
  if (overloadedMutation && mutableElement) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, *mutationOperator, expr.object(), elementType, expr.oper(),
        std::span<const SemanticType>(&valueType, 1),
        std::span<const ExprPtr>(&expr.value(), 1), false, std::nullopt,
        OperatorReceiverState{.place = targetPlace, .mutableReceiver = true});
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }
  if (!simpleAssignment && !overloadedMutation) {
    // An element behind a raw pointer is a raw access already, which also
    // selects its place. One expression has one unsafe operation.
    if (elementType.kind == SemanticType::RawPointer &&
        objectType.kind != SemanticType::RawPointer &&
        (expr.oper().kind == TokenKind::PLUS_EQUAL ||
         expr.oper().kind == TokenKind::MINUS_EQUAL) &&
        isInteger(valueType) && elementType.arguments.size() == 1 &&
        elementType.arguments.front() != SemanticType::Void &&
        !isCOpaqueHandleType(elementType.arguments.front()) && mutableElement) {
      requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                    "Raw pointer arithmetic");
    }
    validateCompoundAssignment(expr.oper(), elementType, valueType,
                               expr.value().get());
  }
  if (simpleAssignment && trackedFixedArrayElement && mutableElement &&
      valueAssignable && targetStateValid && !directSelfMove &&
      !uncertainMoveAlias) {
    if (elementType.kind == SemanticType::Class ||
        elementType.kind == SemanticType::Array)
      invalidateRawPointerOrigins(targetPlace);
    assignRawPointerFields(targetPlace, expr.value().get());
    const ValueState reinitializeStateBefore =
        projectedValueState(*targetPlace.root, targetPlace.projections);
    reinitializePlace(targetPlace);
    semanticModel.recordOwnershipEvent(
        expr, {.kind = OwnershipEventKind::Reinitialize,
               .place = placeKey(targetPlace),
               .before = reinitializeStateBefore,
               .after = ValueState::Available});
  }
  if (objectType.kind == SemanticType::RawPointer && simpleAssignment &&
      mutableElement && valueAssignable) {
    assignRawPointerFields(targetPlace, expr.value().get());
  }
  currentType = elementType;
}

auto SemanticVisitor::Impl::analyzeCaptureValue(const LambdaCapture &capture)
    -> SemanticType {
  struct OrdinaryExpression {
    bool &flag;
    bool enclosing;
    ~OrdinaryExpression() { flag = enclosing; }
  } ordinary{analyzingCaptureList, analyzingCaptureList};
  analyzingCaptureList = false;
  const ExprPtr &initializer = capture.initializer;
  const Expr *inner = initializer.get();
  while (const auto *grouping = exprAs<Grouping>(inner))
    inner = grouping->expression().get();
  std::optional<ResultUseScope> use;
  use.emplace(*this, initializer.get(), std::vector<ResultUseStep>{},
              ResultUseAccess::ReadOnly);
  const SemanticType type =
      exprAs<ConditionalExpr>(inner)
          ? analyzeInitializer(initializer, SemanticType::Unknown)
          : analyzeExpectedCallableResult(initializer, SemanticType::Unknown);
  use.reset();
  if (type.kind == SemanticType::TypeName) {
    (void)reportTypeUsedAsValue(*initializer, type);
    return SemanticType::Unknown;
  }
  if (type == SemanticType::Void || type == SemanticType::Function ||
      type.kind == SemanticType::Reference) {
    report(capture.name,
           "Lambda capture '" + capture.name.lexeme +
               "' requires an initializer with a complete value type.",
           "GTI-S2027");
    return SemanticType::Unknown;
  }
  if (type == SemanticType::Unknown)
    return type;
  if (!containsOpenTypeParameter(type) && !typeTraits(type).movable) {
    report(expressionToken(initializer),
           "Lambda capture '" + capture.name.lexeme +
               "' cannot hold a value of type '" + typeSpelling(type) +
               "', which cannot be moved.",
           "GTI-S2003");
    return SemanticType::Unknown;
  }
  if (!isOwnershipAssignable(type, type, initializer)) {
    report(expressionToken(initializer),
           "Cannot initialize lambda capture '" + capture.name.lexeme +
               "' by copying move-only type '" + typeSpelling(type) + "'.",
           "GTI-S2003");
    diagnostics.back().hints.emplace_back(
        "Transfer ownership with std::move, or make an independent value with "
        "a clone operation if the type provides one.");
    return type;
  }
  // A view of a local owner is tracked through the local that names it, and
  // an expression's own view has no such name.
  if (const ExpressionInfo *info = semanticModel.findExpression(*initializer);
      info != nullptr && info->traits.containsBorrowedState &&
      !containsBorrowedState(type)) {
    // An expression's own view is a temporary loan that ends with the
    // statement; MIR cannot yet extend it to the closure, so it is rejected
    // here until it can.
    if (exprAs<Variable>(initializer.get()) == nullptr) {
      report(expressionToken(initializer),
             "Lambda capture '" + capture.name.lexeme +
                 "' cannot hold text that borrows a local owner.",
             "GTI-S2045");
      if (!diagnostics.empty())
        diagnostics.back().hints.emplace_back(
            "Name the view with a local first, or capture an owning "
            "std::string.");
    }
    return type;
  }
  if ((type.kind == SemanticType::StringView ||
       type.kind == SemanticType::CString) &&
      exprAs<Variable>(initializer.get()) == nullptr)
    noteLocalTextEscape(initializer, LocalTextEscapeKind::Storage,
                        "captured by a lambda");
  if (containsBorrowedState(type))
    validateStoredBorrowInitialization(type, initializer);
  return type;
}

auto SemanticVisitor::Impl::visitLambdaExpr(const Lambda &expr) -> void {
  checkLambda(expr, nullptr, {}, {});
}

auto SemanticVisitor::Impl::specializeLambda(
    const LambdaInfo &environment, const std::vector<SemanticType> &arguments)
    -> std::optional<LambdaInfo> {
  for (const auto &[owner, declaration] : lambdaSpecializations) {
    if (owner != environment.type)
      continue;
    const auto *existing = semanticModel.findLambda(declaration);
    if (!existing || existing->environmentType != owner ||
        existing->parameterTypes.size() != arguments.size())
      continue;
    bool matches = true;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
      if (!environment.inferredParameters[i])
        continue;
      const auto &type = existing->parameterTypes[i];
      matches &= (type.kind == SemanticType::Reference ? type.arguments.front()
                                                       : type) == arguments[i];
    }
    if (matches)
      return *existing;
  }
  const auto before = diagnostics.size();
  if (environment.captures.size() !=
      environment.declaration->captures().size()) {
    report(environment.declaration->bracket(),
           "Generic lambda capture information is incomplete.", "GTI-S2027");
    return std::nullopt;
  }
  auto syntax = std::make_shared<ExpressionStmt>(
      environment.declaration->bracket(), cloneExpr(*environment.declaration));
  const auto *copy = exprAs<Lambda>(syntax->expression().get());
  if (copy) {
    checkLambda(*copy, &environment, syntax, arguments);
    if (const auto *facts = semanticModel.findLambda(*copy)) {
      if (facts->capability != environment.capability)
        report(copy->bracket(),
               "Generic lambda specializations must use captures with the same "
               "invocation capability.",
               "GTI-S2027");
      if (diagnostics.size() == before) {
        lambdaSpecializations.emplace_back(environment.type, facts->id);
        return *facts;
      }
    }
  }
  if (diagnostics.size() == before)
    report(environment.declaration->bracket(),
           "Cannot specialize this generic lambda.", "GTI-S2027");
  return std::nullopt;
}

auto SemanticVisitor::Impl::lambdaSites(const Token &bracket,
                                        std::uint32_t expansion) const
    -> std::vector<LambdaSite> {
  std::vector<LambdaSite> sites{
      {LambdaSite::Bracket, sourceUnitFor(bracket), bracket.position}};
  // Expansion numbers are request-local. Follow their lexical parents now,
  // before the expansion scopes and AST are released.
  while (expansion) {
    Token domain;
    domain.expansion = expansion;
    const ExpansionSite *origin = nullptr;
    if (const auto *context = macroContext(domain)) {
      if (context->origin)
        origin = &*context->origin;
    } else {
      for (const auto &frame : constexprForFrames)
        if (frame.expansion == expansion) {
          origin = &frame.origin;
          break;
        }
    }
    if (!origin || origin->parent >= expansion)
      return {};
    sites.push_back(origin->site);
    expansion = origin->parent;
  }
  return sites;
}

auto SemanticVisitor::Impl::checkLambda(
    const Lambda &expr, const LambdaInfo *environment,
    std::shared_ptr<const ExpressionStmt> specialization,
    std::vector<SemanticType> deductions) -> void {
  const LambdaInfo *lexicalLambda =
      instanceAnalysisActive && instanceBaseModel != nullptr
          ? instanceBaseModel->findLambda(expr)
          : nullptr;
  const auto *context = macroContext(expr.bracket());
  const auto sourceExpansion = context && context->callableSourceExpansion
                                   ? *context->callableSourceExpansion
                                   : expr.bracket().expansion;
  const auto sourceKey = std::tuple{expr.bracket().source.text(),
                                    expr.bracket().position, sourceExpansion};
  auto [sourceIdentity, inserted] =
      requestSession.sourceLambdaIdentities.try_emplace(sourceKey);
  if (inserted) {
    nextLambdaId = std::max(nextLambdaId, instanceLambdaCeiling);
    sourceIdentity->second = {
        .id = lexicalLambda == nullptr ? nextLambdaId++ : lexicalLambda->id,
        .declaration = &expr};
  }
  const LambdaId id = environment ? nextLambdaId++ : sourceIdentity->second.id;
  nextLambdaId = std::max(nextLambdaId, id + 1);
  std::vector<bool> inferredParameters;
  bool generic = false;
  for (const auto &p : expr.parameters()) {
    // A single nominal type was already legal as an unnamed parameter.
    const bool inferred =
        environment ? environment->inferredParameters[inferredParameters.size()]
                    : p.infersLambdaType() &&
                          (p.type.reference ||
                           typeOf(TypeRef(p.name)) == SemanticType::Unknown);
    inferredParameters.push_back(inferred);
    generic |= inferred;
  }
  if (generic && requestSession.lambdaQuery && deductions.empty()) {
    // Only the isolated query may see a provisional callable. Its body and
    // captures are checked in the real declaration scope once types are known.
    currentType = SemanticType::lambdaType(id, SemanticType::Void, {}, {});
    semanticModel.record(expr,
                         LambdaInfo{.id = id,
                                    .declaration = &expr,
                                    .type = currentType,
                                    .returnType = SemanticType::Void,
                                    .traits = lambdaTraitsForCaptures({})});
    return;
  }
  if (generic && !environment && deductions.empty()) {
    // A directly initialized signature wrapper supplies one exact argument
    // tuple. Its constructor must still accept the checked concrete closure.
    const auto *direct =
        exprAs<DirectInitializer>(contextualInitializerExpression);
    if (direct && direct->arguments().size() == 1 &&
        direct->arguments().front().get() == &expr &&
        contextualInitializerType &&
        contextualInitializerType->kind == SemanticType::Class &&
        contextualInitializerType->arguments.size() == 1) {
      const auto &signature = contextualInitializerType->arguments.front();
      if (signature.kind == SemanticType::FunctionSignature &&
          signature.arguments.size() == expr.parameters().size() + 1) {
        for (std::size_t i = 1; i < signature.arguments.size(); ++i)
          deductions.push_back(callExpressionType(signature.arguments[i]));
      }
    }
  }
  if (generic && !environment && deductions.empty()) {
    // A macro in a replayed argument may need a deferred constexpr helper.
    // Let the owner complete it and replay with fresh flow before accepting
    // the signature, just as for a typed macro's argument probe.
    deductions = withBodyDemands([&] {
      auto probe = unevaluatedExpressionWorker();
      auto query =
          std::make_shared<RequestSessionContext::LambdaSignatureQuery>();
      query->source = &expr;
      query->id = id;
      probe->requestSession.lambdaQuery = query;
      probe->instanceAnalysisActive = instanceAnalysisActive;
      probe->instanceBaseModel = instanceBaseModel;
      probe->instanceTypeSubstitution = instanceTypeSubstitution;
      probe->instanceValueSubstitution = instanceValueSubstitution;
      // The fork inherits flow after the prefix of the current statement.
      // Only this first replay can revisit moves already applied to that flow.
      probe->lambdaReplayEvents =
          semanticModel.ownershipEventExpressions().subspan(
              lambdaStatementEventStart);
      auto remaining = lambdaStatementTail;
      for (const auto &statement : lambdaStatementTail) {
        probe->lambdaStatementTail = remaining;
        remaining = remaining.subspan(1);
        probe->analyze(statement);
        probe->lambdaReplayEvents = {};
        if (!query->arguments.empty())
          break;
      }
      return std::move(query->arguments);
    });
    if (deductions.size() != expr.parameters().size()) {
      report(expr.bracket(),
             "Cannot deduce generic lambda parameters from a call of matching "
             "arity.",
             "GTI-S2027");
      currentType = SemanticType::Unknown;
      return;
    }
  }
  // An omitted annotation supplies no contextual type to any return.
  // Check both spellings against the same callable boundary once known.
  SemanticType returnType = SemanticType::Unknown;
  const auto validateResult = [&](const Token &site) {
    if (returnType.kind == SemanticType::FunctionSignature) {
      report(site,
             "A lambda cannot return a function signature; return an owning "
             "value instead.",
             "GTI-S2093");
    }
    validateOwningPayloadEnumByValueBoundary(returnType, site, "lambda return",
                                             true);
    if (expr.isAsync()) {
      checkAsyncLambda(expr, returnType);
    } else if (returnType.kind != SemanticType::Reference &&
               containsBorrowedState(returnType)) {
      report(site,
             "Lambda return types cannot carry borrowed state until lambda "
             "owner-dependency summaries are supported.",
             "GTI-S2027");
    }
  };
  if (!expr.infersReturnType()) {
    const auto &site = expr.returnType().name.last();
    if (site.kind == TokenKind::AUTO) {
      report(site, "Omit '-> auto' to infer a lambda's value result.",
             "GTI-S2027");
    } else {
      validateType(expr.returnType());
    }
    returnType = typeOf(expr.returnType());
    validateResult(site);
  }

  std::vector<SemanticType> parameterTypes;
  parameterTypes.reserve(expr.parameters().size());
  for (const Parameter &parameter : expr.parameters()) {
    SemanticType declaredType;
    if (inferredParameters[parameterTypes.size()]) {
      declaredType = deductions[parameterTypes.size()];
      if (declaredType == SemanticType::Unknown ||
          declaredType == SemanticType::Void ||
          declaredType == SemanticType::Function ||
          declaredType.kind == SemanticType::TypeName ||
          declaredType.kind == SemanticType::Reference ||
          declaredType.kind == SemanticType::TypePack ||
          containsLambdaType(declaredType)) {
        report(parameter.name,
               "Cannot deduce this lambda parameter from a non-value argument.",
               "GTI-S2027");
        currentType = SemanticType::Unknown;
        return;
      }
      if (parameter.type.reference)
        declaredType = SemanticType::referenceTo(
            declaredType, parameter.mutability == Mutability::Mutable
                              ? AccessMode::Mutable
                              : AccessMode::ReadOnly);
    } else if (parameter.infersLambdaType()) {
      declaredType = typeOf(TypeRef(parameter.name));
    } else {
      const bool previousAllowPack = allowPackTypeReference;
      allowPackTypeReference = parameter.pack.has_value();
      validateType(parameter.type);
      allowPackTypeReference = previousAllowPack;
      validateReferencePlacement(parameter.type, true, "lambda parameter");
      declaredType = parameterBindingType(parameter);
    }
    const SemanticType parameterType =
        parameter.pack && declaredType.kind == SemanticType::TypeParameter
            ? SemanticType::typePack(declaredType.genericParameterId)
            : declaredType;
    validateOwningPayloadEnumByValueBoundary(
        parameterType, parameter.type.name.last(), "lambda parameter", true);
    const SymbolId parameterSymbol =
        recordParameterBinding(parameter, parameterType);
    BindingInfo parameterInfo =
        bindingInfo(parameterType, parameter.mutability == Mutability::Mutable
                                       ? AccessMode::Mutable
                                       : AccessMode::ReadOnly);
    parameterInfo.symbol = parameterSymbol;
    semanticModel.record(parameter, std::move(parameterInfo));
    if (parameterType == SemanticType::Void) {
      report(parameter.type.name.last(),
             "Lambda parameters cannot have type void.", "GTI-S2027");
    }
    if (parameter.pack && (&parameter != &expr.parameters().back() ||
                           parameterType.kind != SemanticType::TypePack)) {
      report(*parameter.pack,
             "A lambda parameter pack must be final and name an enclosing "
             "type pack.",
             "GTI-S2027");
    }
    parameterTypes.push_back(parameterType);
  }

  analyzeParameterDefaults(
      expr.parameters(), parameterTypes, std::span<const std::size_t>{},
      DefaultArgumentOwnerKind::Function, false, "lambda parameters",
      !expr.parameters().empty() && expr.parameters().back().pack.has_value(),
      !instanceAnalysisActive);

  std::unordered_set<std::string> capturedNames;
  std::vector<LambdaCaptureInfo> captures;
  std::vector<SemanticLoanDependency> captureDependencies;
  bool mutableCaptures = false;
  std::vector<const ExprPtr *> captureInitializers;
  bool valueCaptures = false;
  const std::size_t diagnosticsBeforeCaptures = diagnostics.size();
  Scope captureScope;
  // Capture initializers run in the enclosing scope, where an enclosing
  // closure's captures are not borrowable; this body's own captures are.
  struct CaptureListScope {
    bool &flag;
    bool enclosing;
    ~CaptureListScope() { flag = enclosing; }
  } captureListScope{analyzingCaptureList, analyzingCaptureList};
  analyzingCaptureList = true;
  std::span<const LambdaCapture> initializers = expr.captures();
  if (environment) {
    initializers = {};
    // Rebind the very same environment fields, including their loan modes.
    // Never run a move, a copy constructor or an initializer a second time.
    captures = environment->captures;
    for (std::size_t i = 0; i < captures.size(); ++i) {
      auto &field = captures[i];
      const auto &syntax = expr.captures()[i];
      field.initializer = syntax.initializer.get();
      const bool mut = syntax.mutKeyword.has_value();
      mutableCaptures |= mut;
      captureScope.emplace(
          localSymbolKey(field.capture),
          Symbol{.type = field.type,
                 .sourceUnit = currentSourceUnit,
                 .assignable = mut,
                 .declaration = field.capture,
                 .lambdaCapture = true,
                 .bindingKind = SemanticBindingKind::LambdaCapture,
                 .toolingSymbol = field.bindingSymbol});
    }
  }
  for (const LambdaCapture &capture : initializers) {
    // A borrowing capture cannot name an enclosing closure's capture; a copy
    // or move of one reads or consumes that environment field.
    analyzingCaptureList = capture.borrow.has_value();
    // A procedural macro can introduce distinct captures with identical
    // display names. Use the same identity as declaration and body lookup.
    const auto captureKey = localSymbolKey(capture.name);
    if (!capturedNames.insert(captureKey).second) {
      report(capture.name,
             "Lambda capture '" + capture.name.lexeme +
                 "' is listed more than once.",
             "GTI-S2027");
      continue;
    }
    const Call *moveCall = capture.explicitInitializer()
                               ? directCall(capture.initializer)
                               : nullptr;
    const auto *moveName =
        moveCall == nullptr ? nullptr
                            : exprAs<QualifiedName>(moveCall->callee().get());
    const auto *sourceExpression =
        moveCall == nullptr || moveCall->arguments().size() != 1
            ? nullptr
            : exprAs<Variable>(moveCall->arguments().front().get());
    const bool explicitMoveSyntax =
        capture.explicitInitializer() && moveCall != nullptr &&
        moveCall->typeArguments().empty() && moveName != nullptr &&
        moveName->name().segments.size() == 2 &&
        moveName->name().segments[0].lexeme == "std" &&
        moveName->name().segments[1].lexeme == "move" &&
        sourceExpression != nullptr;
    // Any other initializer makes a value of its own in the enclosing scope,
    // as `auto name = initializer;` would.
    const bool valueCapture =
        capture.explicitInitializer() && !explicitMoveSyntax;
    const auto *copySource = capture.explicitInitializer()
                                 ? nullptr
                                 : exprAs<Variable>(capture.initializer.get());
    const Variable *sourceExpressionForCapture =
        capture.explicitInitializer() ? sourceExpression : copySource;
    const Token &sourceName = sourceExpressionForCapture == nullptr
                                  ? capture.name
                                  : sourceExpressionForCapture->name();
    const bool receiverCapture = capture.name.kind == TokenKind::THIS;
    const Symbol *source = valueCapture ? nullptr
                           : receiverCapture && lambdaDepth == 0
                               ? receiverStateSymbol()
                               : resolve(sourceName);
    if (receiverCapture &&
        (!currentClass || currentStaticMemberFunction ||
         analyzingDefaultArgument || analyzingConstructorInitializer)) {
      report(capture.name, "Receiver capture requires an instance method body.",
             "GTI-S2027");
      continue;
    }
    if (!valueCapture &&
        (source == nullptr ||
         (!receiverCapture &&
          source->bindingKind != SemanticBindingKind::LocalVariable &&
          source->bindingKind != SemanticBindingKind::Parameter &&
          source->bindingKind != SemanticBindingKind::LambdaCapture) ||
         source->type == SemanticType::Function ||
         source->type.kind == SemanticType::TypeName ||
         source->ownerClass != 0)) {
      report(capture.name,
             "Lambda captures must name a local value binding; '" +
                 sourceName.lexeme + "' is not capturable.",
             "GTI-S2027");
      continue;
    }

    const bool mutableCapture = capture.mutKeyword.has_value();
    mutableCaptures = mutableCaptures || mutableCapture;
    const std::size_t diagnosticsBeforeValue = diagnostics.size();
    const Symbol sourceBinding =
        source ? *source
               : Symbol{.type = analyzeCaptureValue(capture),
                        .sourceUnit = currentSourceUnit,
                        .declaration = capture.name};
    // An inferred local can itself be the result of a dependent call.
    // Check capture mode and ownership in the concrete body, before forming
    // any reference to the local's as yet unknown type.
    const auto *dependentSource =
        source && !instanceAnalysisActive &&
                sourceBinding.type == SemanticType::Unknown
            ? semanticModel.database().findSymbol(
                  toolingSymbolFor(sourceBinding))
            : nullptr;
    if (sourceBinding.type == SemanticType::Unknown &&
        (valueCapture ||
         (dependentSource && dependentSource->instanceDependentType))) {
      // A generic body may learn the type only in its instances.
      const SymbolId recoverySymbol = recordBindingOccurrence(
          capture.name, SemanticType::Unknown, mutableCapture,
          SemanticBindingKind::LambdaCapture, false, false,
          !instanceAnalysisActive &&
              diagnostics.size() == diagnosticsBeforeValue);
      captureScope.emplace(
          captureKey, Symbol{.type = SemanticType::Unknown,
                             .sourceUnit = currentSourceUnit,
                             .assignable = mutableCapture,
                             .declaration = capture.name,
                             .lambdaCapture = true,
                             .bindingKind = SemanticBindingKind::LambdaCapture,
                             .toolingSymbol = recoverySymbol});
      continue;
    }
    const ExpressionInfo *captureValue =
        valueCapture ? semanticModel.findExpression(*capture.initializer)
                     : nullptr;
    const LambdaCaptureMode mode =
        capture.borrow ? (capture.mutKeyword ? LambdaCaptureMode::BorrowMut
                                             : LambdaCaptureMode::BorrowRead)
        : capture.explicitInitializer() &&
                !(captureValue &&
                  captureValue->category == ValueCategory::Place)
            ? LambdaCaptureMode::Move
            : LambdaCaptureMode::Copy;
    const SemanticTypeTraits traits = typeTraits(sourceBinding.type);
    // An ordinary enum capture owns its active payload through the same
    // environment lifecycle as a captured class. Conditional borrowed payload
    // dependencies retain their separate transport boundary.
    if (!isBorrowingCapture(mode) &&
        containsOwningPayloadEnum(sourceBinding.type) &&
        (sourceBinding.type.kind != SemanticType::Enum ||
         traits.containsBorrowedState)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2067", DiagnosticPhase::Semantics, capture.name,
          "Lambda capture '" + capture.name.lexeme + "' cannot " +
              (mode == LambdaCaptureMode::Move ? "move" : "copy") +
              " owning payload-enum type '" + typeSpelling(sourceBinding.type) +
              "' in this local-value slice.");
      diagnostic.related.push_back(
          {tokenSpan(sourceBinding.declaration), "Captured source is here."});
      diagnostic.hints.emplace_back(
          "Keep the owning payload enum outside the lambda and observe it "
          "through a checked-reference function boundary.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
    if (mode == LambdaCaptureMode::Copy && !valueCapture &&
        sourceBinding.type.kind == SemanticType::Reference) {
      report(capture.name,
             "Lambda capture '" + capture.name.lexeme +
                 "' names a reference; use an explicit '&' or 'mut &' capture.",
             "GTI-S2027");
    }
    if (mode == LambdaCaptureMode::Copy && !valueCapture && !traits.copyable) {
      report(capture.name,
             "Lambda capture '" + capture.name.lexeme +
                 "' is not copyable; use '[" + capture.name.lexeme +
                 " = std::move(" + sourceName.lexeme +
                 ")]' to transfer ownership explicitly.",
             "GTI-S2027");
    }
    const std::size_t diagnosticsBeforeInitializer = diagnostics.size();
    const SemanticType initializerType =
        valueCapture ? sourceBinding.type : analyze(capture.initializer);
    if (!isBorrowingCapture(mode))
      consumeProgramTemporary(capture.initializer);
    if (!isBorrowingCapture(mode) && !valueCapture) {
      const auto sourcePlace = retainedLoanPlace(capture.initializer);
      for (const auto &previous : captureDependencies)
        if ((mode == LambdaCaptureMode::Move ||
             previous.access == AccessMode::Mutable) &&
            loanPlacesOverlap(previous.place, sourcePlace))
          report(capture.name,
                 "A capture initializer conflicts with an earlier borrowing "
                 "capture of the same storage.",
                 "GTI-S2017");
    }
    const SemanticType captureType =
        isBorrowingCapture(mode)
            ? SemanticType::referenceTo(initializerType,
                                        mode == LambdaCaptureMode::BorrowMut
                                            ? AccessMode::Mutable
                                            : AccessMode::ReadOnly)
        : initializerType == SemanticType::Unknown ? sourceBinding.type
                                                   : initializerType;
    if (isBorrowingCapture(mode))
      validateReferenceBinding(captureType, initializerType,
                               capture.initializer);
    if (mode == LambdaCaptureMode::BorrowMut)
      recordMutableBindingUse(capture.initializer);
    if (mode == LambdaCaptureMode::Move && !valueCapture &&
        diagnostics.size() == diagnosticsBeforeInitializer &&
        (moveCall == nullptr ||
         resolvedIntrinsicKind(*moveCall) != IntrinsicKind::Move)) {
      report(capture.equal ? *capture.equal : capture.name,
             "Owned lambda capture must use GTI's exact std::move "
             "intrinsic.",
             "GTI-S2027");
    }

    if (mutableCapture && !isBorrowingCapture(mode) &&
        mayCarryBorrow(captureType)) {
      // A body could otherwise store a borrow of one invocation's values in
      // the environment, which outlives that invocation.
      report(capture.name,
             "A mutable lambda capture must own its value, but type '" +
                 typeSpelling(captureType) +
                 "' holds a reference or a view of text.",
             "GTI-S2027");
    }
    const SymbolId sourceSymbol = source ? toolingSymbolFor(sourceBinding) : 0;
    const SymbolId bindingSymbol =
        recordBindingOccurrence(capture.name, captureType, mutableCapture,
                                SemanticBindingKind::LambdaCapture);
    if (!valueCapture)
      semanticModel.recordLambdaCaptureMode(bindingSymbol, mode);
    if (isBorrowingCapture(mode)) {
      const auto sourceLoan = retainedDependencySource(capture.initializer);
      SemanticLoanDependency dependency{
          .place = retainedLoanPlace(capture.initializer),
          .designatedFields = {bindingSymbol},
          .access = captureType.referenceAccess,
          .protectsStorage = true,
          .parent = sourceLoan ? sourceLoan->summary : BindingDependencyRef{}};
      for (const auto &previous : captureDependencies)
        if ((previous.access == AccessMode::Mutable ||
             dependency.access == AccessMode::Mutable) &&
            loanPlacesOverlap(previous.place, dependency.place))
          report(capture.name,
                 "Borrowing captures overlap while at least one requires "
                 "exclusive mutable access.",
                 "GTI-S2017");
      captureDependencies.push_back(std::move(dependency));
    } else if (containsBorrowedState(captureType)) {
      auto dependencies = storedBorrowDependencies(capture.initializer);
      const auto paths = storedReferencePaths(captureType);
      // Expand the legacy single-reference abbreviation before composing it
      // with the environment field. The exact source type owns that path.
      if (paths.size() == 1 && dependencies.size() == 1 &&
          dependencies.front().designatedFields.empty() &&
          dependencies.front().access ==
              paths.front().reference.referenceAccess) {
        const auto fields =
            storedFieldSymbols(captureType, paths.front().fields);
        if (fields.size() == paths.front().fields.size())
          dependencies.front().designatedFields = fields;
      }
      if (paths.empty() || dependencies.empty())
        report(capture.name,
               "Captured borrowed state requires complete checked dependency "
               "paths for its environment.",
               "GTI-S2017");
      for (auto &dependency : dependencies) {
        dependency.designatedFields.insert(dependency.designatedFields.begin(),
                                           bindingSymbol);
        captureDependencies.push_back(std::move(dependency));
      }
    }
    captures.push_back({.capture = capture.name,
                        .declaration = sourceBinding.declaration,
                        .initializer = capture.initializer.get(),
                        .type = captureType,
                        .traits = typeTraits(captureType),
                        .mode = mode,
                        .sourceSymbol = sourceSymbol,
                        .bindingSymbol = bindingSymbol,
                        // A copy or move capture holds what its source binding
                        // held when the closure was formed; a binding that
                        // holds ownerless text never holds anything else.
                        .ownerlessText = !receiverCapture && source &&
                                         source->ownerlessText &&
                                         !isBorrowingCapture(mode)});
    captureInitializers.push_back(&capture.initializer);
    valueCaptures |= valueCapture;
    captureScope.emplace(
        captureKey, Symbol{.type = captureType,
                           .sourceUnit = sourceBinding.sourceUnit,
                           .assignable = mutableCapture,
                           .declaration = capture.name,
                           .lambdaCapture = true,
                           .ownerlessText = captures.back().ownerlessText,
                           .bindingKind = SemanticBindingKind::LambdaCapture,
                           .toolingSymbol = bindingSymbol});
  }
  // Capture initializers are evaluated in order, like call arguments, and the
  // closure keeps every borrow they make.
  if (valueCaptures && diagnostics.size() == diagnosticsBeforeCaptures) {
    std::vector<SemanticType> types;
    for (const auto &capture : captures)
      types.push_back(capture.type);
    validateCallPlaceExclusivityImpl(types, captureInitializers,
                                     expr.bracket());
  }
  analyzingCaptureList = false;

  // Lambda body analysis is isolated, so transfer the enclosing stack
  // after capture initializers have executed left-to-right in that stack.
  ScopeStack enclosingScopes = std::move(scopes);
  auto enclosingRawProgramStorage = saveRawProgramStorage();

  std::unordered_map<std::string, Token> unavailableLocals;
  for (auto scope = enclosingScopes.rbegin(); scope != enclosingScopes.rend();
       ++scope) {
    for (const auto &[name, symbol] : *scope) {
      if (name == receiverStateName || capturedNames.contains(name) ||
          symbol.ownerClass != 0 || symbol.type == SemanticType::Function ||
          symbol.type.kind == SemanticType::TypeName) {
        continue;
      }
      unavailableLocals.try_emplace(name, symbol.declaration);
    }
  }

  std::vector<SemanticType> open;
  for (const auto &capture : captures)
    open.push_back(capture.type);
  for (std::size_t at = 0; at < inferredParameters.size(); ++at)
    if (inferredParameters[at])
      open.push_back(parameterTypes[at]);
  std::vector<SemanticType> classTypeArguments;
  std::vector<CompileTimeValue> classValueArguments;
  if (currentClass) {
    const SemanticType owner = openClassType(*currentClass);
    classTypeArguments = owner.arguments;
    classValueArguments = owner.valueArguments;
  }
  // Each instance of the enclosing function or constructor writes its own
  // lambda, even when the lambda's signature and captures do not differ.
  std::vector<SemanticType> functionTypeArguments;
  std::vector<CompileTimeValue> functionValueArguments;
  const auto appendEnclosing =
      [&](const std::vector<GenericParameterInfo> &parameters) {
        for (const GenericParameterInfo &parameter : parameters) {
          if (parameter.value) {
            const auto concrete = instanceValueSubstitution.find(parameter.id);
            functionValueArguments.emplace_back(
                concrete == instanceValueSubstitution.end()
                    ? CompileTimeValue::parameter(parameter.id)
                    : concrete->second);
            continue;
          }
          const auto concrete = instanceTypeSubstitution.find(parameter.id);
          functionTypeArguments.emplace_back(
              concrete == instanceTypeSubstitution.end()
                  ? SemanticType::typeParameter(parameter.id)
                  : concrete->second);
        }
      };
  if (currentFunctionDeclaration != nullptr)
    appendEnclosing(genericParametersFor(*currentFunctionDeclaration));
  if (currentConstructorDeclaration != nullptr)
    if (const ConstructorInfo *constructor =
            semanticModel.findConstructor(*currentConstructorDeclaration))
      appendEnclosing(constructor->genericParameters);
  const auto around = surroundings(SemanticType::lambdaType(
      id, SemanticType::Void, {}, {}, classTypeArguments, functionTypeArguments,
      classValueArguments, functionValueArguments));
  // A query for the argument types of another lambda looks for its call, which
  // the body of this one can have.
  auto written = requestSession.lambdaQuery ||
                         diagnostics.size() != diagnosticsBeforeCaptures
                     ? nullptr
                     : writtenLambda(expr, captures, enclosingScopes);
  auto [kept, keptResult] =
      written ? keptLambda(expr, *written, open, around, environment != nullptr,
                           sourceIdentity->second)
              : std::pair{std::shared_ptr<const CheckedLambda>(),
                          SemanticType(SemanticType::Unknown)};
  BorrowOriginKind lambdaReturnOrigin = BorrowOriginKind::None;
  std::size_t lambdaReturnParameter = 0;
  AccessMode lambdaReturnAccess = AccessMode::ReadOnly;
  bool lambdaCapturedText = false;
  bool consumesCapture = false;
  bool rawAccessFree = false;
  std::vector<const FunctionDecl *> threadCallees;
  bool keepsThreadLambda = false;
  if (kept) {
    scopes = std::move(enclosingScopes);
    restoreRawProgramStorage(std::move(enclosingRawProgramStorage));
    if (expr.infersReturnType())
      returnType = std::move(keptResult);
    lambdaReturnOrigin = kept->returnBorrowOrigin;
    lambdaReturnParameter = kept->returnBorrowParameter;
    lambdaReturnAccess = kept->returnBorrowAccess;
    lambdaCapturedText = kept->capturedText;
    consumesCapture = kept->capability == CallableInvocationCapability::Once;
    rawAccessFree = kept->rawAccessFree;
    auto &effects =
        programEffects[{.kind = ProgramEffectOwnerKind::Lambda, .id = id}];
    effects.recorded = kept->contract;
    if (kept->leavesOut)
      effects.unknown.push_back(
          {.span = tokenSpan(expr.bracket()),
           .reason = "a lambda that was not checked again"});
    requestSession.keptThreadLambdas += kept->requiresCThreadRuntime;
    if (const auto *function =
            kept->requiresCThreadRuntime && currentFunctionDeclaration
                ? semanticModel.findFunction(*currentFunctionDeclaration)
                : nullptr;
        function && !function->requiresCThreadRuntime) {
      auto updated = *function;
      updated.requiresCThreadRuntime = true;
      semanticModel.record(*currentFunctionDeclaration, std::move(updated));
    }
  } else {
    const std::size_t firstThreadUse = requestSession.cThreadCallUses.size();
    const std::size_t firstThreadLambda = requestSession.keptThreadLambdas;
    const SemanticType enclosingReturnType = currentReturnType;
    const ReceiverMutability enclosingReceiverMutability =
        currentReceiverMutability;
    LoanFlowState enclosingLoanFlow = std::move(loanFlow);
    BodyFlowState enclosingBodyFlow = std::move(bodyFlow);
    std::vector<ValueControlFlowContext> enclosingValueControlFlow =
        std::move(valueControlFlow);
    const std::size_t enclosingLoopDepth = loopDepth;
    auto enclosingRawPointerLoops = std::move(valueFlow.rawPointerLoops);
    const std::size_t enclosingSwitchDepth = switchDepth;
    const std::size_t enclosingConstructorDepth = constructorDepth;
    const std::size_t enclosingDestructorDepth = destructorDepth;
    const std::size_t enclosingUnsafeDepth = unsafeDepth;
    const bool enclosingAnalyzingCallCallee = analyzingCallCallee;
    const ProgramEffectOwner enclosingEffectOwner = currentProgramEffectOwner;
    const std::optional<SemanticType> enclosingInitializerType =
        contextualInitializerType;
    const Expr *enclosingInitializerExpression =
        contextualInitializerExpression;
    const Expr *enclosingReturnValue = contextualReturnValue;
    const std::optional<ContextualCallableResult> enclosingCallableResult =
        contextualCallableResult;
    std::optional<ResultUse> enclosingResultUse = contextualResultUse;
    for (const auto &outer : enclosingScopes)
      captureScope.usingScopes.insert(captureScope.usingScopes.end(),
                                      outer.usingScopes.begin(),
                                      outer.usingScopes.end());
    if (!captureScope.usingScopes.empty())
      captureScope.usingScopes.emplace_back();
    scopes.clear();
    scopes.push_back(std::move(captureScope));
    const AskerScope asking{requestSession, expr.bracket(), true};
    beginSourceDebugBody(SourceDebugBodyKind::Lambda, &expr,
                         tokenSpan(expr.bracket()), expr.parameters(),
                         enclosingScopes.empty()
                             ? nullptr
                             : enclosingScopes.back().sourceDebugOwner,
                         sourceExpansion);
    currentReturnType = returnType;
    currentReceiverMutability = mutableCaptures ? ReceiverMutability::Mutable
                                                : ReceiverMutability::ReadOnly;
    loanFlow = {};
    bodyFlow = {};
    valueControlFlow.clear();
    analyzingCallCallee = false;
    contextualInitializerType.reset();
    contextualInitializerExpression = nullptr;
    contextualReturnValue = nullptr;
    contextualCallableResult.reset();
    contextualResultUse.reset();
    loopDepth = 0;
    switchDepth = 0;
    constructorDepth = 0;
    destructorDepth = 0;
    unsafeDepth = 0;
    ++functionDepth;
    ++lambdaDepth;
    currentProgramEffectOwner = {.kind = ProgramEffectOwnerKind::Lambda,
                                 .id = id};
    // An analyzed empty local body is distinct from an unresolved external
    // owner, including when an instance delta reuses this source-local ID.
    programEffects.try_emplace(currentProgramEffectOwner);
    lambdaUncapturedLocals.push_back(std::move(unavailableLocals));

    const auto enclosingRawAccessObservation =
        requestSession.rawAccessObservation;
    requestSession.rawAccessObservation = 0;

    for (const auto &capture : captures) {
      auto *carrier = resolveMutable(capture.capture);
      if (carrier == nullptr)
        continue;
      if (!isBorrowingCapture(capture.mode)) {
        if (!isDirectStoredReferenceType(capture.type))
          continue;
        // The closure environment owns a by-value capture and any release
        // obligation it contains, as a caller owns a method's receiver; the
        // body never destroys it. Its entry describes the declared reference
        // fields only, so a cleanup-bound capture does not bind the body.
        recordStoredEntryDependency(*carrier, capture.bindingSymbol,
                                    capture.type, false, nullptr, true);
        continue;
      }
      const auto dependency =
          isDirectStoredReferenceType(capture.type.arguments.front())
              ? recordStoredEntryDependency(*carrier, capture.bindingSymbol,
                                            capture.type.arguments.front(),
                                            false)
              : BindingDependencyRef{};
      auto id = formBindingDependency(
          *carrier, capture.bindingSymbol, BindingDependencyKind::Reference,
          nullptr, {.root = capture.bindingSymbol}, capture.bindingSymbol,
          false, capture.type.referenceAccess, true, nullptr, true);
      if (dependency != nullptr) {
        refineBindingDependency(*carrier, id, [&](BindingDependency &loan) {
          loan.storedDependency = dependency;
        });
      }
    }

    for (const Parameter &parameter : expr.parameters()) {
      if (!parameter.name.lexeme.empty()) {
        const auto index = std::size_t(&parameter - expr.parameters().data());
        if (parameter.infersLambdaType() && !inferredParameters[index])
          continue;
        const auto &type = parameterTypes[index];
        recordProgramCleanupEffects(type, tokenSpan(parameter.name));
        declare(parameter.name, type,
                parameter.mutability == Mutability::Mutable,
                SemanticBindingKind::Parameter, nullptr, &parameter);
        recordParameterEntryDependency(parameter);
      }
    }
    // A checked reference result borrows from one parameter with sufficient
    // access. A read-only result may weaken an exclusive parameter borrow;
    // captures never supply the result's lifetime.
    const std::optional<LambdaReturnContext> enclosingLambdaReturn =
        currentLambdaReturn;
    LambdaReturnContext lambdaReturn{.declaration = &expr};
    for (const auto &parameterType : parameterTypes)
      SemanticType::appendExpandedArgument(lambdaReturn.parameterTypes,
                                           parameterType);
    if (returnType.kind == SemanticType::Reference && !expr.isAsync()) {
      const LambdaReturnBorrow borrow =
          lambdaReturnBorrow(expr, returnType, lambdaReturn.parameterTypes,
                             currentClass.value_or(0));
      // A pack or open parameter type decides the origin only once concrete;
      // the instance's reanalysis reports a missing contract then.
      const bool openParameters = std::any_of(
          lambdaReturn.parameterTypes.begin(),
          lambdaReturn.parameterTypes.end(), [&](const SemanticType &type) {
            return containsOpenTypeParameter(type);
          });
      lambdaReturn.deferred =
          openParameters || containsOpenTypeParameter(returnType);
      lambdaReturn.origin = borrow.origin;
      lambdaReturn.parameter = borrow.parameter;
      lambdaReturn.access = borrow.access;
      if (borrow.origin == BorrowOriginKind::None && !lambdaReturn.deferred)
        reportMissingLambdaReturnBorrowSummary(expr, borrow.summary);
    }
    currentLambdaReturn = std::move(lambdaReturn);
    analyze(expr.body());
    if (expr.infersReturnType()) {
      // Unselected dependent branches may still supply a result when the
      // enclosing generic is instantiated. Do not commit them to void.
      returnType = currentReturnType;
      if (returnType == SemanticType::Unknown && !bodyFlow.deferredGenericFlow)
        returnType = SemanticType::Void;
      validateResult(expr.arrow());
    }
    lambdaReturnOrigin = currentLambdaReturn->origin;
    lambdaReturnParameter = currentLambdaReturn->parameter;
    lambdaReturnAccess = currentLambdaReturn->access;
    // A return of text a capture provided, directly or through a local view
    // that is ever given it, leaves the result for local use (L-OWN-02).
    lambdaCapturedText =
        finalizeCapturedText() || currentLambdaReturn->capturedText;
    consumesCapture = currentLambdaReturn->consumesCapture;
    // Callers know a closure by its source lambda, so its instances share one
    // invocation capability, the one the symbolic analysis found.
    if (lexicalLambda != nullptr) {
      const bool declared =
          lexicalLambda->capability == CallableInvocationCapability::Once;
      if (consumesCapture && !declared) {
        report(expr.bracket(),
               "Whether this lambda moves out of a capture depends on a "
               "compile-time branch, which is not supported.",
               "GTI-S2018");
        diagnostics.back().hints.emplace_back(
            "Move the capture on every path that generic code selects, or "
            "select between two lambdas.");
      }
      consumesCapture = declared;
    }
    currentLambdaReturn = enclosingLambdaReturn;
    if (returnType != SemanticType::Void &&
        returnType != SemanticType::Unknown &&
        summarizeFlow(expr.body()).canFallThrough &&
        !bodyFlow.deferredGenericFlow) {
      report(expr.arrow(),
             "Non-void lambda can reach the end without returning a value "
             "of type '" +
                 typeSpelling(returnType) + "'.",
             "GTI-S2031");
    }
    (void)finalizeCapturedText();
    finalizeLoanFlow();

    lambdaUncapturedLocals.pop_back();
    rawAccessFree = requestSession.rawAccessObservation == 0 &&
                    !bodyFlow.deferredGenericFlow;
    requestSession.rawAccessObservation = enclosingRawAccessObservation;
    --lambdaDepth;
    --functionDepth;
    destructorDepth = enclosingDestructorDepth;
    unsafeDepth = enclosingUnsafeDepth;
    constructorDepth = enclosingConstructorDepth;
    loopDepth = enclosingLoopDepth;
    switchDepth = enclosingSwitchDepth;
    contextualInitializerType = enclosingInitializerType;
    contextualInitializerExpression = enclosingInitializerExpression;
    contextualReturnValue = enclosingReturnValue;
    contextualCallableResult = enclosingCallableResult;
    contextualResultUse = std::move(enclosingResultUse);
    analyzingCallCallee = enclosingAnalyzingCallCallee;
    loanFlow = std::move(enclosingLoanFlow);
    bodyFlow = std::move(enclosingBodyFlow);
    valueControlFlow = std::move(enclosingValueControlFlow);
    valueFlow.rawPointerLoops = std::move(enclosingRawPointerLoops);
    currentReceiverMutability = enclosingReceiverMutability;
    currentReturnType = enclosingReturnType;
    currentProgramEffectOwner = enclosingEffectOwner;
    scopes = std::move(enclosingScopes);
    restoreRawProgramStorage(std::move(enclosingRawProgramStorage));
    for (std::size_t at = firstThreadUse;
         at < requestSession.cThreadCallUses.size(); ++at)
      threadCallees.push_back(requestSession.cThreadCallUses[at].callee);
    keepsThreadLambda = requestSession.keptThreadLambdas != firstThreadLambda;
  }

  std::vector<SemanticType> captureTypes;
  captureTypes.reserve(captures.size());
  for (const LambdaCaptureInfo &capture : captures) {
    captureTypes.emplace_back(capture.type);
  }
  std::vector<SemanticType> expandedParameterTypes;
  for (const auto &parameterType : parameterTypes)
    SemanticType::appendExpandedArgument(expandedParameterTypes, parameterType);
  parameterTypes = std::move(expandedParameterTypes);
  // RFC 0015 question 12: a call starts the body and returns its task, which
  // borrows the closure at the access the body needs, as an async member's
  // task borrows its receiver, and every borrowing argument.
  const SemanticType callType =
      expr.isAsync() ? asyncTaskType(returnType) : returnType;
  const AccessMode closureAccess = mutableCaptures || consumesCapture
                                       ? AccessMode::Mutable
                                       : AccessMode::ReadOnly;
  currentType = SemanticType::lambdaType(
      id, callType, parameterTypes, captureTypes, classTypeArguments,
      functionTypeArguments, classValueArguments, functionValueArguments);
  if (kept)
    requestSession.keptClosures.insert_or_assign(kept->identity, currentType);
  semanticModel.recordCaptureBorrowDependencies(expr,
                                                std::move(captureDependencies));
  const bool capturedTextResult =
      lambdaCapturedText && (returnType.kind == SemanticType::StringView ||
                             returnType.kind == SemanticType::CString);
  std::optional<LambdaInfo::Place> place;
  if (!currentFunctionDeclaration && !currentConstructorDeclaration &&
      !currentClass &&
      std::ranges::all_of(typeParameterScopes,
                          [](const auto &scope) { return scope.empty(); }) &&
      std::ranges::all_of(valueParameterScopes,
                          [](const auto &scope) { return scope.empty(); }) &&
      std::ranges::all_of(typePackScopes,
                          [](const auto &scope) { return scope.empty(); }))
    place = {.sourceUnit = currentSourceUnit,
             .namespaceScope = currentNamespace};
  semanticModel.record(
      expr,
      LambdaInfo{
          .id = id,
          .sites = lambdaSites(expr.bracket(), sourceExpansion),
          .specialization = std::move(specialization),
          .inferredParameters = std::move(inferredParameters),
          .environmentType =
              environment ? std::optional{environment->type} : std::nullopt,
          .lexicalFunction = currentFunctionDeclaration,
          .lexicalConstructor = currentConstructorDeclaration,
          .place = std::move(place),
          .declaration = &expr,
          .type = currentType,
          .ownerClass = currentClass.value_or(0),
          .returnType = callType,
          .parameterTypes = parameterTypes,
          .captures = std::move(captures),
          .traits = lambdaTraitsForCaptures(captureTypes),
          .capability = consumesCapture ? CallableInvocationCapability::Once
                        : mutableCaptures
                            ? CallableInvocationCapability::Mutable
                            : CallableInvocationCapability::Read,
          .returnBorrowOrigin =
              expr.isAsync() ? BorrowOriginKind::Receiver : lambdaReturnOrigin,
          .returnBorrowParameter = lambdaReturnParameter,
          .returnBorrowAccess =
              expr.isAsync() ? closureAccess : lambdaReturnAccess,
          .async = expr.isAsync(),
          .returnBorrowParameters =
              expr.isAsync() ? asyncBorrowingParameters(parameterTypes)
                             : std::vector<std::size_t>{},
          .rawAccessFreeType =
              rawAccessFree && !containsOpenTypeParameter(currentType)
                  ? currentType
                  : SemanticType::Unknown,
          .capturedTextResult = capturedTextResult,
          .writesLifetimes =
              writesLifetimes(expr.returnType()) ||
              std::ranges::any_of(expr.parameters(),
                                  [](const Parameter &parameter) {
                                    return writesLifetimes(parameter.type);
                                  }),
          .written = written,
          .kept = kept,
          .asks = written && !kept ? askedBy(expr.bracket())
                                   : std::vector<BodyAsk>{},
          .threadCallees = std::move(threadCallees),
          .keepsThreadLambda = keepsThreadLambda,
          .rawAccessFree = rawAccessFree,
          .capturedText = lambdaCapturedText});
}

auto SemanticVisitor::Impl::layoutScalarKind(const SemanticType &type)
    -> std::optional<TargetScalarKind> {
  switch (type.kind) {
  case SemanticType::Bool:
    return TargetScalarKind::Bool;
  case SemanticType::Char:
    return TargetScalarKind::Char;
  case SemanticType::Int8:
    return TargetScalarKind::Int8;
  case SemanticType::Int16:
    return TargetScalarKind::Int16;
  case SemanticType::Int32:
    return TargetScalarKind::Int32;
  case SemanticType::Int64:
    return TargetScalarKind::Int64;
  case SemanticType::UInt8:
    return TargetScalarKind::UInt8;
  case SemanticType::UInt16:
    return TargetScalarKind::UInt16;
  case SemanticType::UInt32:
    return TargetScalarKind::UInt32;
  case SemanticType::UInt64:
    return TargetScalarKind::UInt64;
  case SemanticType::Float:
    return TargetScalarKind::Float32;
  case SemanticType::Double:
    return TargetScalarKind::Float64;
  case SemanticType::RawPointer:
  case SemanticType::NativeFunction:
    return TargetScalarKind::Pointer;
  default:
    return std::nullopt;
  }
}

auto SemanticVisitor::Impl::evaluateLayout(
    const SemanticType &type, std::vector<SemanticType> *completeClasses) const
    -> LayoutEvaluation {
  ObjectLayoutContext context;
  const LayoutEvaluation layout = evaluateObjectLayout(type, context);
  if (layout && completeClasses)
    for (const auto &completed : context.completed)
      if (completed.type.kind == SemanticType::Class)
        completeClasses->push_back(completed.type);
  return layout;
}

auto SemanticVisitor::Impl::validateLayoutClassAssertions(
    const std::vector<SemanticType> &completeClasses, const Token &query)
    -> bool {
  auto &work = requestSession.layoutAssertionWork;
  struct RestoreWork {
    std::shared_ptr<LayoutAssertionWork> &work;
    bool root;
    ~RestoreWork() {
      if (root)
        work.reset();
    }
  } restore{work, !work};
  const auto validate = [&]() -> bool {
    for (const SemanticType &type : completeClasses) {
      if (work && work->failure)
        return false;
      const ClassInfo *owner = classInfo(type);
      if (!owner || owner->genericParameters.empty() || !owner->declaration ||
          !declaresConcreteClassStaticAssertions(owner->declaration->members()))
        continue;
      const auto known = knownConcreteClassAssertionOutcome(
          type.classId, type.arguments, type.valueArguments);
      if (known && !*known)
        continue;
      const InstanceAnalysisKey key{
          .kind = InstanceAnalysisKind::ClassFieldInitializers,
          .declaration = type.classId,
          .classTypes = type.arguments,
          .classValues = type.valueArguments};
      const auto open = openReanalyses();
      // An assertion may query its own complete representation. Its enclosing
      // analysis owns that assertion, just as for staged constant evaluation.
      if (std::find(open->begin(), open->end(), key) != open->end())
        continue;
      if (!work)
        work = std::make_shared<LayoutAssertionWork>();
      if (open->size() >= layoutAssertionDepthLimit) {
        report(query,
               "Layout query class assertions exceeded the compiler "
               "instantiation-depth limit.",
               "GTI-S2063");
        work->failure = diagnostics.back();
        return false;
      }
      if (work->instances >= layoutAssertionInstanceLimit) {
        report(query,
               "Layout query class assertions exceeded the compiler "
               "instantiation-work limit.",
               "GTI-S2063");
        work->failure = diagnostics.back();
        return false;
      }
      ++work->instances;
      // A query must validate the classes it needs by value, even when it is
      // erased before HIR. Reuse ordinary assertion analysis in an isolated
      // context: no field initialization, lifetime event, or caller-flow edit.
      auto worker = unevaluatedExpressionWorker();
      worker->prepareInstanceAnalysis();
      worker->openReanalyses()->push_back(key);
      worker->requestSession.assertionsOwnedUpChain = false;
      if (!worker->prepareClassInstanceContext(type.classId, type.arguments,
                                               type.valueArguments)) {
        report(query, "Layout query could not validate the concrete class.",
               "GTI-S2063");
        return false;
      }
      const std::uint64_t needsBefore = bodyNeedSerial();
      worker->analyzeConcreteClassStaticAssertions(
          owner->declaration->members());
      worker->finishClassInstanceContext();
      if (worker->semanticModel.requiresNativeObjectLayout())
        semanticModel.requireNativeObjectLayout();
      const bool failed =
          work->failure.has_value() ||
          std::any_of(worker->diagnostics.begin(), worker->diagnostics.end(),
                      [](const SemanticDiagnostic &diagnostic) {
                        return diagnostic.severity == DiagnosticSeverity::Error;
                      });
      diagnostics.insert(diagnostics.end(), worker->diagnostics.begin(),
                         worker->diagnostics.end());
      recordConcreteClassAssertionOutcome(type.classId, type.arguments,
                                          type.valueArguments, failed,
                                          needsBefore);
      if (failed)
        return false;
    }
    return !work || !work->failure;
  };
  const bool valid = validate();
  // A requirement may consume an ordinary invalid-class diagnostic. Resource
  // exhaustion is different: it cannot establish that a requirement is false.
  // Preserve it at the root even if an intervening speculative probe erased it.
  if (restore.root && work && work->failure &&
      std::none_of(diagnostics.begin(), diagnostics.end(),
                   [&](const auto &diagnostic) {
                     return diagnostic.code == work->failure->code &&
                            diagnostic.message == work->failure->message;
                   }))
    diagnostics.push_back(*work->failure);
  return valid;
}

auto SemanticVisitor::Impl::evaluateObjectLayout(const SemanticType &type,
                                                 ObjectLayoutContext &context,
                                                 bool storedReference) const
    -> LayoutEvaluation {
  for (const auto &completed : context.completed)
    if (completed.type == type && completed.storedReference == storedReference)
      return completed.layout;
  const auto layout = computeObjectLayout(type, context, storedReference);
  if (layout)
    context.completed.push_back({type, storedReference, layout});
  return layout;
}

auto SemanticVisitor::Impl::computeObjectLayout(const SemanticType &type,
                                                ObjectLayoutContext &context,
                                                bool storedReference) const
    -> LayoutEvaluation {
  auto &active = context.active;
  // Pointer/owner indirection does not demand the pointee's layout. A stored
  // reference has pointer representation, but a reference is not itself a
  // source-queryable object type.
  if (type.kind == SemanticType::CString ||
      type.kind == SemanticType::NullPtr ||
      type.kind == SemanticType::UniqueOwner ||
      (storedReference && type.kind == SemanticType::Reference)) {
    auto layout = evaluateObjectLayout(
        SemanticType::rawPointerTo(SemanticType::Void), context);
    layout.nativeRepresentation = true;
    return layout;
  }
  if (const std::optional<TargetScalarKind> scalar = layoutScalarKind(type)) {
    const std::optional<TargetTypeLayout> layout =
        target.dataLayout.scalarLayout(*scalar);
    if (!layout) {
      return {.error = LayoutEvaluationError::UnsupportedType};
    }
    return {.sizeBytes = layout->sizeBytes,
            .abiAlignmentBytes = layout->abiAlignmentBytes};
  }
  if (containsOpenTypeParameter(type))
    return {.error = type.kind == SemanticType::Array &&
                             type.arrayLengthParameterId != 0
                         ? LayoutEvaluationError::SymbolicExtent
                         : LayoutEvaluationError::SymbolicType};
  // Bound expanding generic containment as well as exact by-value cycles.
  if (active.size() >= 128 ||
      std::find(active.begin(), active.end(), type) != active.end())
    return {.error = LayoutEvaluationError::UnsupportedType};
  active.push_back(type);
  struct Pop {
    std::vector<SemanticType> &types;
    ~Pop() { types.pop_back(); }
  } pop{active};
  const auto result = [](ObjectLayout layout) -> LayoutEvaluation {
    if (!layout.valid ||
        layout.alignment > std::numeric_limits<std::uint32_t>::max())
      return {.error = LayoutEvaluationError::SizeOverflow};
    return {.sizeBytes = layout.size,
            .abiAlignmentBytes = static_cast<std::uint32_t>(layout.alignment),
            .nativeRepresentation = true};
  };
  const auto record = [&](std::span<const SemanticType> fields,
                          bool nonempty) -> LayoutEvaluation {
    std::vector<ObjectLayout> layouts;
    for (const auto &field : fields) {
      const auto layout = evaluateObjectLayout(field, context, true);
      if (!layout)
        return layout;
      layouts.push_back({layout.sizeBytes, layout.abiAlignmentBytes});
    }
    if (layouts.empty() && nonempty)
      layouts.push_back({1, 1});
    return result(objectRecordLayout(layouts));
  };
  const auto pointer = SemanticType::rawPointerTo(SemanticType::Void);
  if (type.kind == SemanticType::StringView)
    return record(std::vector<SemanticType>{pointer, SemanticType::UInt64},
                  true);
  if (type.kind == SemanticType::FunctionItem)
    return {
        .sizeBytes = 1, .abiAlignmentBytes = 1, .nativeRepresentation = true};
  if (type.kind == SemanticType::Lambda)
    return record(type.lambdaCaptureTypes(), true);
  if (type.kind == SemanticType::Class) {
    const ClassInfo *owner = classInfo(type);
    if (owner == nullptr || owner->declaration == nullptr ||
        owner->declaration->isForwardDeclaration() || owner->cOpaqueHandle ||
        (!storedReference && owner->kind == ClassKind::Interface))
      return {.error = LayoutEvaluationError::UnsupportedType};
    if (owner->cAbiRecord && owner->cAbiLayout) {
      return {.sizeBytes = owner->cAbiLayout->sizeBytes,
              .abiAlignmentBytes = owner->cAbiLayout->abiAlignmentBytes};
    }
    if (owner->kind == ClassKind::Union && owner->unionLayout) {
      return {.sizeBytes = owner->unionLayout->sizeBytes,
              .abiAlignmentBytes = owner->unionLayout->abiAlignmentBytes};
    }
    // Trusted capabilities select representation by declaration identity.
    // Public library wrappers go through the ordinary field rule below.
    switch (owner->compilerCapability) {
    case CompilerCapabilityTypeKind::FunctionPointer:
    case CompilerCapabilityTypeKind::MutexLockToken:
      return record(std::vector<SemanticType>{pointer}, true);
    case CompilerCapabilityTypeKind::SharedOwner:
      return record(std::vector<SemanticType>{pointer, pointer}, true);
    case CompilerCapabilityTypeKind::ThreadHandle:
      return record(
          std::vector<SemanticType>(type.arguments.empty() ? 1 : 4, pointer),
          true);
    case CompilerCapabilityTypeKind::AtomicStorage:
      return type.arguments.size() == 1
                 ? evaluateObjectLayout(type.arguments.front(), context, true)
                 : LayoutEvaluation{.error =
                                        LayoutEvaluationError::UnsupportedType};
    case CompilerCapabilityTypeKind::MutexStorage:
      if (type.arguments.size() != 1)
        return {.error = LayoutEvaluationError::UnsupportedType};
      return record(
          std::vector<SemanticType>{
              SemanticType::arrayOf(SemanticType::UInt64, 8),
              type.arguments.front(), SemanticType::UInt8},
          true);
    case CompilerCapabilityTypeKind::PolymorphicStorage: {
      if (type.valueArguments.size() != 2 ||
          type.valueArguments[0].kind != CompileTimeValue::UInt64 ||
          type.valueArguments[1].kind != CompileTimeValue::UInt64)
        return {.error = LayoutEvaluationError::UnsupportedType};
      const auto address = evaluateObjectLayout(pointer, context);
      const auto payload = alignObjectExtent(
          {type.valueArguments[0].value, type.valueArguments[1].value});
      const std::vector<ObjectLayout> fields{
          {address.sizeBytes, address.abiAlignmentBytes},
          {address.sizeBytes, address.abiAlignmentBytes},
          payload};
      return result(objectRecordLayout(fields));
    }
    case CompilerCapabilityTypeKind::None:
    case CompilerCapabilityTypeKind::UninitializedStorage:
      break;
    default:
      return {.error = LayoutEvaluationError::UnsupportedType};
    }
    const auto *lifecycle =
        semanticModel.findClassLifecycle(*owner->declaration);
    if (!lifecycle)
      return {.error = LayoutEvaluationError::UnsupportedType};
    const auto substitution = classSubstitution(type);
    std::vector<SemanticType> fields;
    if (owner->compilerCapability ==
        CompilerCapabilityTypeKind::UninitializedStorage) {
      if (type.arguments.size() != 1)
        return {.error = LayoutEvaluationError::UnsupportedType};
      fields.push_back(type.arguments.front());
    }
    bool primaryDispatch = false;
    for (const auto &base : owner->bases) {
      const auto concrete = substituteType(base.type, substitution);
      fields.push_back(concrete);
      if (!base.interface) {
        const auto *baseOwner = classInfo(concrete);
        primaryDispatch = baseOwner != nullptr && baseOwner->polymorphic;
      }
    }
    for (std::size_t index = 0; index < owner->fields.size(); ++index) {
      const auto field = metaFieldFacts(type, index);
      if (!field)
        return {.error = LayoutEvaluationError::UnsupportedType};
      // Late-bound extents and aliases are retained on the declaration's
      // binding, just as concrete HIR field discovery consumes them.
      const auto *binding = field->declaration
                                ? semanticModel.findBinding(*field->declaration)
                                : nullptr;
      fields.push_back(binding && binding->type != SemanticType::Unknown
                           ? substituteType(binding->type, substitution)
                           : field->type);
    }
    // Consume the selected lifecycle representation. Do not infer storage
    // from the presence of a destructor: compact-owner proofs may elide it.
    if (lifecycle->requiresActiveDropState &&
        !lifecycle->inactiveDropPointerField)
      fields.push_back(SemanticType::UInt8);
    if (owner->polymorphic && !primaryDispatch)
      fields.push_back(pointer);
    return record(fields, true);
  }
  if (type.kind == SemanticType::Enum) {
    const auto enumeration = enumTypeFor(type);
    if (!enumeration) {
      return {.error = LayoutEvaluationError::UnsupportedType};
    }
    if (!enumeration->payload)
      return evaluateObjectLayout(enumeration->underlyingType, context);
    std::vector<ObjectLayout> alternatives{{1, 1}};
    for (const auto &variant : enumeration->enumerators) {
      const auto layout = record(variant.payloadTypes, false);
      if (!layout)
        return layout;
      alternatives.push_back({layout.sizeBytes, layout.abiAlignmentBytes});
    }
    const auto discriminant =
        evaluateObjectLayout(SemanticType::UInt32, context);
    const std::vector<ObjectLayout> fields{
        {discriminant.sizeBytes, discriminant.abiAlignmentBytes},
        objectUnionLayout(alternatives)};
    return result(objectRecordLayout(fields));
  }
  if (type.kind != SemanticType::Array) {
    return {.error = type.kind == SemanticType::TypeParameter
                         ? LayoutEvaluationError::SymbolicType
                         : LayoutEvaluationError::UnsupportedType};
  }
  if (type.arrayLengthParameterId != 0) {
    return {.error = LayoutEvaluationError::SymbolicExtent};
  }
  if (type.arrayLength == 0) {
    return {.error = LayoutEvaluationError::ZeroExtent};
  }
  if (type.arguments.size() != 1) {
    return {.error = LayoutEvaluationError::UnsupportedType};
  }
  const LayoutEvaluation element =
      evaluateObjectLayout(type.arguments.front(), context);
  if (!element) {
    return element;
  }
  const auto array = objectArrayLayout(
      {element.sizeBytes, element.abiAlignmentBytes}, type.arrayLength);
  if (!array.valid) {
    return {.error = LayoutEvaluationError::SizeOverflow};
  }
  return {.sizeBytes = array.size,
          .abiAlignmentBytes = element.abiAlignmentBytes,
          .nativeRepresentation = element.nativeRepresentation};
}

auto SemanticVisitor::Impl::lastArrayExtentToken(const ArrayExtentExpr &extent)
    -> const Token & {
  return extent.right ? lastArrayExtentToken(*extent.right) : extent.token;
}

auto SemanticVisitor::Impl::typeNameSpan(const TypeRef &type) -> SourceSpan {
  SourceSpan span = tokenSpan(type.name.first());
  const SourceSpan end = tokenSpan(type.name.last());
  if (span.source == end.source) {
    span.end = end.end;
  }
  return span;
}

auto SemanticVisitor::Impl::directLayoutExtentErrorToken(
    const TypeRef &type, LayoutEvaluationError error) const -> const Token * {
  for (const ArrayExtentExprPtr &extent : type.arrayExtents) {
    if (!extent) {
      continue;
    }
    const CompileTimeValue *value = semanticModel.findArrayExtent(*extent);
    if (error == LayoutEvaluationError::SymbolicExtent && value != nullptr &&
        value->kind == CompileTimeValue::Parameter) {
      return &lastArrayExtentToken(*extent);
    }
    if (error == LayoutEvaluationError::ZeroExtent && value != nullptr &&
        value->kind == CompileTimeValue::UInt64 && value->value == 0) {
      return &lastArrayExtentToken(*extent);
    }
  }

  if (error != LayoutEvaluationError::SizeOverflow) {
    return nullptr;
  }

  SemanticType element = baseTypeOf(type, currentNamespace);
  for (const auto &pointer : type.pointers) {
    element = SemanticType::rawPointerTo(
        std::move(element),
        pointer.pointeeConst ? AccessMode::ReadOnly : AccessMode::Mutable);
  }
  LayoutEvaluation accumulated = evaluateLayout(element);
  if (!accumulated) {
    return nullptr;
  }
  for (auto extent = type.arrayExtents.rbegin();
       extent != type.arrayExtents.rend(); ++extent) {
    if (!*extent) {
      continue;
    }
    const CompileTimeValue *value = semanticModel.findArrayExtent(**extent);
    if (value == nullptr || value->kind != CompileTimeValue::UInt64 ||
        value->value == 0) {
      continue;
    }
    if (accumulated.sizeBytes >
        std::numeric_limits<std::uint64_t>::max() / value->value) {
      return &lastArrayExtentToken(**extent);
    }
    accumulated.sizeBytes *= value->value;
  }
  return nullptr;
}

auto SemanticVisitor::Impl::layoutDiagnosticSpan(
    const TypeRef &type, LayoutEvaluationError error) const -> SourceSpan {
  if (const Token *extent = directLayoutExtentErrorToken(type, error)) {
    return tokenSpan(*extent);
  }
  if (error == LayoutEvaluationError::UnsupportedType && type.reference) {
    return tokenSpan(*type.reference);
  }
  return typeNameSpan(type);
}

auto SemanticVisitor::Impl::visitLayoutQueryExpr(const LayoutQuery &expr)
    -> void {
  currentType = SemanticType::UInt64;
  const std::size_t diagnosticsBefore = diagnostics.size();
  validateType(expr.type());
  const SemanticType queriedType = typeOf(expr.type());
  if (diagnostics.size() != diagnosticsBefore ||
      queriedType == SemanticType::Unknown) {
    return;
  }

  std::vector<SemanticType> completeClasses;
  const LayoutEvaluation layout = evaluateLayout(queriedType, &completeClasses);
  if (layout.nativeRepresentation)
    semanticModel.requireNativeObjectLayout();
  if (!layout) {
    if (layout.error == LayoutEvaluationError::SymbolicType ||
        layout.error == LayoutEvaluationError::SymbolicExtent) {
      return;
    }
    std::string message;
    switch (layout.error) {
    case LayoutEvaluationError::SymbolicType:
      message = "Layout query '" + expr.keyword().lexeme +
                "' requires a concrete type; a direct type parameter has "
                "no single source-level layout.";
      break;
    case LayoutEvaluationError::SymbolicExtent:
      message = "Layout query '" + expr.keyword().lexeme +
                "' requires a concrete fixed-array extent.";
      break;
    case LayoutEvaluationError::ZeroExtent:
      message = "Layout query '" + expr.keyword().lexeme +
                "' is not defined for a zero-length fixed array until its "
                "object representation is specified.";
      break;
    case LayoutEvaluationError::SizeOverflow:
      message = "The object layout queried by '" + expr.keyword().lexeme +
                "' exceeds uint64_t.";
      break;
    case LayoutEvaluationError::UnsupportedType:
    case LayoutEvaluationError::None:
      message = "Type '" + typeRefSpelling(expr.type()) +
                "' is not a complete concrete object type with a finite "
                "layout for '" +
                expr.keyword().lexeme + "'.";
      break;
    }
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2063", DiagnosticPhase::Semantics,
        layoutDiagnosticSpan(expr.type(), layout.error), std::move(message));
    diagnostic.hints.emplace_back(
        "Use a complete object type after generic substitution. Void, "
        "references, interfaces and incomplete types cannot be queried "
        "directly; fixed-array extents must be positive and the complete "
        "layout must fit uint64_t.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }

  if (!validateLayoutClassAssertions(completeClasses, expr.keyword()))
    return;

  const std::uint64_t value = expr.kind() == LayoutQueryKind::Size
                                  ? layout.sizeBytes
                                  : layout.abiAlignmentBytes;
  semanticModel.recordConstant(
      expr,
      ConstantValue{ConstantInteger{
          .magnitude = value, .domain = {.width = 64, .signedValue = false}}});
}

auto SemanticVisitor::Impl::recordMemberRequirementReceiver(
    const MemberRequirement &query, const SemanticType &type) -> void {
  if (query.isExpressionRequirement()) {
    std::unordered_map<std::string, std::pair<SymbolId, SemanticType>>
        parameters;
    for (std::size_t index = 0; index < query.parameters().size(); ++index) {
      const auto parameterType = typeOf(query.parameters()[index]);
      const auto &binding = query.bindings()[index];
      const auto symbol = recordToolingSymbol(
          binding, SymbolKind::RequirementParameter,
          qualifiedName(currentNamespace, binding.lexeme), parameterType);
      parameters.emplace(binding.lexeme, std::pair{symbol, parameterType});
      semanticModel.recordOccurrence(
          {.sourceUnit = sourceUnitFor(binding),
           .span = tokenSpan(binding),
           .kind = SemanticOccurrenceKind::Symbol,
           .symbol = symbol,
           .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
           .name = binding.lexeme,
           .type = parameterType});
    }
    std::function<void(const Expr &)> recordUses = [&](const Expr &expression) {
      if (const auto *variable = exprAs<Variable>(&expression)) {
        const auto found = parameters.find(variable->name().lexeme);
        if (found != parameters.end())
          semanticModel.recordOccurrence(
              {.sourceUnit = sourceUnitFor(variable->name()),
               .span = tokenSpan(variable->name()),
               .kind = SemanticOccurrenceKind::Symbol,
               .symbol = found->second.first,
               .roles = OccurrenceRole::Reference,
               .name = variable->name().lexeme,
               .type = found->second.second});
      } else if (const auto *binary = exprAs<Binary>(&expression)) {
        recordUses(*binary->left());
        recordUses(*binary->right());
      } else if (const auto *unary = exprAs<Unary>(&expression)) {
        recordUses(*unary->right());
      } else if (const auto *group = exprAs<Grouping>(&expression)) {
        recordUses(*group->expression());
      } else if (const auto *get = exprAs<Get>(&expression)) {
        recordUses(*get->object());
      } else if (const auto *call = exprAs<Call>(&expression)) {
        recordUses(*call->callee());
        for (const auto &argument : call->arguments())
          recordUses(*argument);
      } else if (const auto *index = exprAs<Index>(&expression)) {
        recordUses(*index->object());
        recordUses(*index->index());
      }
    };
    recordUses(*query.expression());
    if (query.borrowedFrom()) {
      const auto found = parameters.find(query.borrowedFrom()->lexeme);
      if (found != parameters.end())
        semanticModel.recordOccurrence(
            {.sourceUnit = sourceUnitFor(*query.borrowedFrom()),
             .span = tokenSpan(*query.borrowedFrom()),
             .kind = SemanticOccurrenceKind::Symbol,
             .symbol = found->second.first,
             .roles = OccurrenceRole::Reference,
             .name = query.borrowedFrom()->lexeme,
             .type = found->second.second});
    }
    return;
  }
  const auto symbol = recordToolingSymbol(
      query.binding(), SymbolKind::RequirementParameter,
      qualifiedName(currentNamespace, query.binding().lexeme), type);
  semanticModel.recordOccurrence(
      {.sourceUnit = sourceUnitFor(query.binding()),
       .span = tokenSpan(query.binding()),
       .kind = SemanticOccurrenceKind::Symbol,
       .symbol = symbol,
       .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
       .name = query.binding().lexeme,
       .type = type});
  semanticModel.recordOccurrence(
      {.sourceUnit = sourceUnitFor(query.receiverUse()),
       .span = tokenSpan(query.receiverUse()),
       .kind = SemanticOccurrenceKind::Symbol,
       .symbol = symbol,
       .roles = OccurrenceRole::Reference,
       .name = query.receiverUse().lexeme,
       .type = type});
  for (std::size_t index = 0; index < query.parameters().size(); ++index) {
    const auto parameterType = typeOf(query.parameters()[index]);
    const auto &binding = query.bindings()[index];
    const auto parameterSymbol = recordToolingSymbol(
        binding, SymbolKind::Parameter,
        qualifiedName(currentNamespace, binding.lexeme), parameterType);
    semanticModel.recordOccurrence(
        {.sourceUnit = sourceUnitFor(binding),
         .span = tokenSpan(binding),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = parameterSymbol,
         .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
         .name = binding.lexeme,
         .type = parameterType});
    const auto &use = query.arguments()[index];
    semanticModel.recordOccurrence({.sourceUnit = sourceUnitFor(use),
                                    .span = tokenSpan(use),
                                    .kind = SemanticOccurrenceKind::Symbol,
                                    .symbol = parameterSymbol,
                                    .roles = OccurrenceRole::Reference,
                                    .name = use.lexeme,
                                    .type = parameterType});
  }
}

auto SemanticVisitor::Impl::visitMemberRequirementExpr(
    const MemberRequirement &expr) -> void {
  currentType = SemanticType::Bool;
  const auto before = diagnostics.size();
  if (expr.isExpressionRequirement()) {
    std::vector<SemanticType> arguments;
    for (const auto &parameter : expr.parameters()) {
      validateType(parameter);
      recordTypeUse(parameter);
      arguments.push_back(typeOf(parameter));
    }
    const auto resultArgument = expr.resultArgumentType();
    validateType(resultArgument);
    recordTypeUse(resultArgument);
    arguments.push_back(typeOf(resultArgument));
    std::vector<const TypeRef *> extraTypes;
    collectRequirementTypeArguments(expr.expression().get(), extraTypes);
    collectIterationRequirementTypeArguments(expr, extraTypes);
    for (const auto *argument : extraTypes) {
      validateType(*argument);
      recordTypeUse(*argument);
      arguments.push_back(typeOf(*argument));
    }
    recordMemberRequirementReceiver(expr, SemanticType::Unknown);
    if (diagnostics.size() != before)
      return;
    const bool satisfied = expressionRequirementSatisfied(expr, arguments);
    // A symbolic argument does not erase a proof already available from the
    // checked declaration/constraint environment. Absence of a proof is not
    // false, however: a concrete substitution may add the missing operation.
    if (!satisfied && std::any_of(arguments.begin(), arguments.end(),
                                  containsOpenTypeParameter)) {
      if (analyzingDependentConstantCondition)
        constantConditionGenericDependency = true;
      return;
    }
    semanticModel.recordConstant(expr, ConstantValue{satisfied});
    return;
  }
  validateType(expr.receiver());
  validateType(expr.result());
  recordTypeUse(expr.receiver());
  recordTypeUse(expr.result());
  const auto receiver = typeOf(expr.receiver());
  const auto result = typeOf(expr.result());
  std::vector<SemanticType> parameters;
  for (const auto &parameter : expr.parameters()) {
    validateType(parameter);
    recordTypeUse(parameter);
    parameters.push_back(typeOf(parameter));
  }
  recordMemberRequirementReceiver(expr, receiver);
  if (diagnostics.size() != before || receiver == SemanticType::Unknown ||
      result == SemanticType::Unknown)
    return;
  if (containsOpenTypeParameter(receiver) ||
      containsOpenTypeParameter(result) ||
      std::any_of(parameters.begin(), parameters.end(),
                  containsOpenTypeParameter)) {
    if (analyzingDependentConstantCondition)
      constantConditionGenericDependency = true;
    return;
  }
  const bool satisfied =
      receiver.kind == SemanticType::Reference &&
      receiver.arguments.size() == 1 &&
      readMemberRequirementSatisfied(
          receiver.arguments.front(), expr.member().lexeme, result, nullptr,
          parameters, receiver.referenceAccess == AccessMode::Mutable,
          expr.unsafeKeyword().has_value(),
          isCompilerTrustedRequester(expr.member()));
  semanticModel.recordConstant(expr, ConstantValue{satisfied});
}

auto SemanticVisitor::Impl::visitConceptTestExpr(const ConceptTest &expr)
    -> void {
  currentType = SemanticType::Bool;
  const auto &application = expr.application();
  // Reuse the constraint resolver for visibility, arity, type validation,
  // occurrences and satisfaction. Its temporary clause never escapes: the
  // applied query is rebound to the persistent expression-owned syntax.
  RequiresClause clause{.keyword = application.name.last()};
  clause.expression.applications.push_back(application);
  clause.expression.nodes.push_back(
      {.kind = ConstraintExpressionKind::Application, .application = 0});
  clause.expression.root = 0;
  const auto before = diagnostics.size();
  auto requirements = resolveRequirements(&clause, currentNamespace);
  if (diagnostics.size() != before || requirements.size() != 1) {
    currentType = SemanticType::Unknown;
    return;
  }
  auto &requirement = requirements.front();
  requirement.syntax = &application;
  requirement.expression = nullptr;
  requirement.expressionApplication = ConstraintExpressionNode::invalidIndex;
  const bool satisfied = !firstConceptApplicationFailure(requirement);
  currentType = SemanticType::Bool;
  if (!satisfied &&
      std::any_of(requirement.arguments.begin(), requirement.arguments.end(),
                  containsOpenTypeParameter)) {
    if (analyzingDependentConstantCondition)
      constantConditionGenericDependency = true;
    return;
  }
  semanticModel.recordConstant(expr, ConstantValue{satisfied});
}

auto SemanticVisitor::Impl::conceptConditionRequirements(const Expr &expr) const
    -> std::vector<AppliedConceptRequirement> {
  if (const auto *group = exprAs<Grouping>(&expr))
    return conceptConditionRequirements(*group->expression());
  if (const auto *logical = exprAs<Logical>(&expr);
      logical && logical->oper().kind == TokenKind::AND) {
    auto facts = conceptConditionRequirements(*logical->left());
    auto right = conceptConditionRequirements(*logical->right());
    facts.insert(facts.end(), right.begin(), right.end());
    return facts;
  }
  const auto *test = exprAs<ConceptTest>(&expr);
  if (!test)
    return {};
  const auto &application = test->application();
  const auto id = resolveConceptPath(application.name, currentNamespace);
  if (!id)
    return {};
  AppliedConceptRequirement fact{.conceptId = *id, .syntax = &application};
  for (const auto &argument : application.arguments)
    fact.arguments.push_back(typeOf(argument));
  return {std::move(fact)};
}

auto SemanticVisitor::Impl::visitLiteralExpr(const LiteralExpr &expr) -> void {
  if (std::holds_alternative<std::uint64_t>(expr.value()) &&
      isIntegerSuffix(expr.token().numericSuffix)) {
    // The suffix is the literal's type; context never retypes it.
    if (signedSuffixedIntegerLiteral != &expr)
      checkSuffixedIntegerLiteralRange(expr, expr);
    currentType = integerSuffixType(expr.token().numericSuffix);
    return;
  }
  if (contextualOperatorIntegerType &&
      std::holds_alternative<std::uint64_t>(expr.value())) {
    currentType = *contextualOperatorIntegerType;
    return;
  }
  if (contextualInitializerExpression == &expr && contextualInitializerType &&
      isInteger(*contextualInitializerType) &&
      std::holds_alternative<std::uint64_t>(expr.value())) {
    const std::optional<IntegerConstant> constant = integerConstant(&expr);
    if (constant && integerFits(*contextualInitializerType, *constant)) {
      currentType = *contextualInitializerType;
      return;
    }
  }
  currentType = literalType(expr.value());
}

auto SemanticVisitor::Impl::visitLogicalExpr(const Logical &expr) -> void {
  const SemanticType leftType =
      analyzeExpectedCallableResult(expr.left(), SemanticType::Bool);
  requireBool(expr.left(), leftType, expr.oper(),
              "Logical operands must be bool.");
  const ScopeStack afterLeft = scopes;
  const LoanFlowState loanFlowAfterLeft = loanFlow;
  const BodyFlowState bodyFlowAfterLeft = bodyFlow;
  const std::size_t rightOwnershipStart = semanticModel.ownershipEventCount();
  ++loanFlow.rawConditionalExpressionDepth;
  const SemanticType rightType =
      analyzeExpectedCallableResult(expr.right(), SemanticType::Bool);
  requireBool(expr.right(), rightType, expr.oper(),
              "Logical operands must be bool.");
  --loanFlow.rawConditionalExpressionDepth;
  const ScopeStack afterRight = scopes;

  const std::optional<bool> left = constantBoolean(expr.left());
  const bool skipsRight =
      left && ((expr.oper().kind == TokenKind::AND && !*left) ||
               (expr.oper().kind == TokenKind::OR && *left));
  const bool requiresRight =
      left && ((expr.oper().kind == TokenKind::AND && *left) ||
               (expr.oper().kind == TokenKind::OR && !*left));
  if (!skipsRight) {
    validateSequencedTransientLoans(expr.left(), expr.right(), expr.oper());
  }
  ScopeStack moveScopes = afterRight;
  if (skipsRight) {
    semanticModel.markOwnershipEventsUnreachableFrom(rightOwnershipStart);
    moveScopes = afterLeft;
    loanFlow = loanFlowAfterLeft;
    bodyFlow = bodyFlowAfterLeft;
  } else if (requiresRight) {
    moveScopes = afterRight;
  } else {
    moveScopes = mergedValueStates(afterLeft, {afterLeft, afterRight});
  }
  // An enclosing assignment may hold a place rooted in the current scopes.
  restoreScopeState(skipsRight ? afterLeft : afterRight);
  applyMoveStates(moveScopes);
  currentType = SemanticType::Bool;
}

auto SemanticVisitor::Impl::visitPackFoldExpr(const PackFold &expr) -> void {
  const auto *call = exprAs<Call>(expr.pattern().get());
  if (call == nullptr) {
    report(expr.ellipsis(),
           "A pack fold requires one ordinary function-call pattern.",
           "GTI-S2023");
    currentType = SemanticType::Unknown;
    return;
  }

  bool valid = true;
  if (!call->typeArguments().empty()) {
    for (const TypeRef &argument : call->typeArguments()) {
      validateType(argument);
    }
    report(call->paren(),
           "A pack-fold target infers its one element type and does not "
           "take explicit generic arguments.",
           "GTI-S2023");
    valid = false;
  }
  if (call->arguments().empty()) {
    report(expr.ellipsis(),
           "A pack-fold call must contain one named parameter-pack "
           "argument.",
           "GTI-S2023");
    currentType = SemanticType::Unknown;
    return;
  }

  const bool enclosingCallCallee = analyzingCallCallee;
  analyzingCallCallee = true;
  const SemanticType calleeType = analyze(call->callee());
  analyzingCallCallee = enclosingCallCallee;
  const std::optional<Symbol> callee = resolveExpressionSymbol(call->callee());

  std::vector<SemanticType> argumentTypes;
  argumentTypes.reserve(call->arguments().size());
  const std::size_t packIndex = call->arguments().size() - 1;
  const Variable *packVariable = nullptr;
  const Symbol *packSymbol = nullptr;
  {
    // An empty concrete pack executes neither the target nor its fixed named
    // inputs. Keep ordinary type/availability checks, but do not invent a
    // persistent read or TLS initialization for an argument that never runs.
    // A primary's symbolic empty expansion does not establish this fact.
    const auto *namedPack = exprAs<Variable>(call->arguments().back().get());
    const auto *resolvedPack = namedPack ? resolve(namedPack->name()) : nullptr;
    const bool concreteEmpty =
        resolvedPack && resolvedPack->type.kind == SemanticType::TypePack &&
        resolvedPack->type.concretePack && resolvedPack->type.arguments.empty();
    struct RestoreEffectOwner {
      ProgramEffectOwner &slot;
      ProgramEffectOwner previous;
      ~RestoreEffectOwner() { slot = previous; }
    } restoreEffectOwner{currentProgramEffectOwner, currentProgramEffectOwner};
    if (concreteEmpty)
      currentProgramEffectOwner = {};
    for (std::size_t index = 0; index < call->arguments().size(); ++index) {
      const ExprPtr &argument = call->arguments()[index];
      const auto *variable = exprAs<Variable>(argument.get());
      if (variable == nullptr) {
        report(expressionToken(argument),
               "Pack-fold call arguments must be named local values so the "
               "fold cannot repeat expression side effects.",
               "GTI-S2023");
        argumentTypes.emplace_back(analyze(argument));
        valid = false;
        continue;
      }
      if (index == packIndex) {
        packVariable = variable;
        packSymbol = resolve(variable->name());
        const bool enclosingPackElement = analyzingPackFoldElement;
        analyzingPackFoldElement = true;
        argumentTypes.emplace_back(analyze(argument));
        analyzingPackFoldElement = enclosingPackElement;
      } else {
        argumentTypes.emplace_back(analyze(argument));
      }
    }
  }

  if (calleeType != SemanticType::Function || !callee ||
      callee->type != SemanticType::Function || callee->overloads.empty()) {
    if (calleeType != SemanticType::Unknown) {
      report(call->paren(),
             "A pack fold can call only one ordinary free function.",
             "GTI-S2023");
    }
    currentType = SemanticType::Unknown;
    return;
  }
  if (callee->overloads.size() != 1) {
    report(call->paren(),
           "A pack-fold target must name exactly one function declaration; "
           "overload selection is not deferred to individual elements.",
           "GTI-S2023");
    valid = false;
  }
  if (packVariable == nullptr || packSymbol == nullptr ||
      packSymbol->type.kind != SemanticType::TypePack) {
    report(expressionToken(call->arguments().back()),
           "The final pack-fold argument must name the current function's "
           "parameter pack.",
           "GTI-S2023");
    currentType = SemanticType::Unknown;
    return;
  }

  const CallableCandidate &candidate = callee->overloads.front();
  const bool exactGenericShape =
      candidate.record().genericParameters.size() == 1 &&
      !candidate.record().genericParameters.front().pack &&
      !candidate.record().genericParameters.front().value &&
      !candidate.record().parameterPack && candidate.ownerClass == 0 &&
      !candidate.staticMember &&
      candidate.record().intrinsic == IntrinsicKind::None &&
      candidate.returnType == SemanticType::Void &&
      candidate.parameterTypes.size() == argumentTypes.size();
  const SemanticType *elementParameter =
      exactGenericShape && !candidate.parameterTypes.empty()
          ? &candidate.parameterTypes.back()
          : nullptr;
  const bool exactElementShape =
      elementParameter != nullptr &&
      elementParameter->kind == SemanticType::Reference &&
      elementParameter->arguments.size() == 1 &&
      elementParameter->arguments.front().kind == SemanticType::TypeParameter &&
      elementParameter->arguments.front().genericParameterId ==
          candidate.record().genericParameters.front().id;
  if (!exactGenericShape || !exactElementShape) {
    report(call->paren(),
           "A pack-fold target must be one non-overloaded free generic "
           "function returning void, with one inferred type parameter and "
           "a final reference to that element type.",
           "GTI-S2023");
    valid = false;
  }
  if (candidate.compilerPrivate && !isCompilerTrustedRequester(call->paren())) {
    reportCompilerPrivateAccess(call->paren(), "pack-fold target");
    valid = false;
  }
  if (valid && !satisfiesConstraint(
                   packSymbol->type,
                   candidate.record().genericParameters.front().constraints)) {
    report(expr.ellipsis(),
           "The source parameter pack does not prove the constraints "
           "required by the pack-fold target.",
           "GTI-S2023");
    valid = false;
  }

  ResolvedPackFoldInfo fold{
      .pattern = call,
      .function = candidate.id,
      .declaration = candidate.declaration,
      .packSymbol = toolingSymbolFor(*packSymbol),
      .packParameter = packSymbol->type.genericParameterId,
      .packArgument = packIndex,
      .fixedArgumentTypes = std::vector<SemanticType>(
          argumentTypes.begin(),
          argumentTypes.begin() + static_cast<std::ptrdiff_t>(packIndex))};

  if (valid && packSymbol->type.concretePack) {
    fold.elements.reserve(packSymbol->type.arguments.size());
    for (const SemanticType &element : packSymbol->type.arguments) {
      std::vector<SemanticType> concreteArguments = argumentTypes;
      concreteArguments.back() = element;
      CallableCandidate resolved;
      std::vector<SemanticType> typeArguments;
      std::vector<CompileTimeValue> valueArguments;
      ConstraintFailure failure;
      if (!tryInstantiateFunction(candidate, {}, {}, concreteArguments,
                                  call->arguments(), resolved, typeArguments,
                                  valueArguments, &failure)) {
        if (hasConstraintFailure(failure)) {
          reportConstraintFailure(expr.ellipsis(), failure);
        } else {
          report(expr.ellipsis(),
                 "Pack element type '" + typeSpelling(element) +
                     "' cannot instantiate the pack-fold target.",
                 "GTI-S2023");
        }
        valid = false;
        continue;
      }
      bool argumentsMatch = true;
      for (std::size_t index = 0; index < concreteArguments.size(); ++index) {
        const bool matches =
            index == packIndex && element.kind == SemanticType::Reference
                ? forwardedPackArgumentMatches(resolved.parameterTypes[index],
                                               element)
                : callArgumentMatches(resolved.parameterTypes[index],
                                      concreteArguments[index],
                                      call->arguments()[index]);
        if (!matches) {
          reportCallArgumentMismatch(index, resolved.parameterTypes[index],
                                     concreteArguments[index],
                                     call->arguments()[index], "Pack fold");
          argumentsMatch = false;
        }
      }
      if (!argumentsMatch ||
          !validateSelectedFunction(
              resolved, call->callee(), call->paren(), call->arguments(),
              callReceiverMode(call->callee(), resolved)) ||
          !validateConfinedCallableArguments(
              candidate, resolved, concreteArguments, call->arguments())) {
        valid = false;
        continue;
      }
      fold.elements.push_back(
          {.elementType = element,
           .call = ResolvedCallInfo{
               .function = resolved.id,
               .declaration = resolved.declaration,
               .returnType = resolved.returnType,
               .parameterTypes = resolved.parameterTypes,
               .typeArguments = std::move(typeArguments),
               .valueArguments = std::move(valueArguments),
               .requirements = resolved.requirements,
               .neverReturns = resolved.record().neverReturns,
               .tracksCaller = resolved.record().tracksCaller,
               .borrowOrigin = resolved.returnBorrowOrigin,
               .borrowArgument = resolved.returnBorrowParameter,
               .borrowAccess = resolved.returnBorrowAccess,
               .borrowPlace = resolved.returnBorrowPlace,
               .dispatch = CallDispatch::Static,
               .dispatchOwner = resolved.dispatchOwner}});
    }
  }

  if (valid) {
    recordSelectedCallSafety(*call, candidate);
    // The fixed prefix's mutable-reference access is independent of the pack
    // element type. Preserve that source use even in primary analysis, where
    // no concrete element calls exist yet.
    for (std::size_t index = 0; index < packIndex; ++index) {
      const SemanticType &parameter = candidate.parameterTypes[index];
      if (parameter.kind == SemanticType::Reference &&
          parameter.referenceAccess == AccessMode::Mutable) {
        recordMutableBindingUse(call->arguments()[index]);
      }
    }
    semanticModel.record(expr, std::move(fold));
    ResolvedCallInfo symbolic{.function = candidate.id,
                              .declaration = candidate.declaration,
                              .returnType = candidate.returnType,
                              .parameterTypes = candidate.parameterTypes,
                              .requirements = candidate.requirements,
                              .neverReturns = candidate.record().neverReturns,
                              .tracksCaller = candidate.record().tracksCaller,
                              .borrowOrigin = candidate.returnBorrowOrigin,
                              .borrowArgument = candidate.returnBorrowParameter,
                              .borrowAccess = candidate.returnBorrowAccess,
                              .borrowPlace = candidate.returnBorrowPlace,
                              .dispatch = CallDispatch::Static,
                              .dispatchOwner = candidate.dispatchOwner};
    semanticModel.record(*call, symbolic);
    recordSelectedCallOccurrence(*call, std::move(symbolic));
  }
  currentType = valid ? SemanticType::Void : SemanticType::Unknown;
}

auto SemanticVisitor::Impl::visitPackExpansionExpr(const PackExpansion &expr)
    -> void {
  const Symbol *symbol = resolve(expr.name());
  if (symbol == nullptr) {
    report(expr.name(),
           "Undefined parameter pack '" + expr.name().lexeme + "'.",
           "GTI-S2001");
    currentType = SemanticType::Unknown;
    return;
  }
  if (!isCompilerTrustedRequester(expr.name()) && symbol->compilerPrivate) {
    reportCompilerPrivateAccess(expr.name(), expr.name().lexeme);
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->type.kind != SemanticType::TypePack) {
    report(expr.ellipsis(),
           "'" + expr.name().lexeme + "' is not a parameter pack.",
           "GTI-S2023");
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->valueState != ValueState::Available) {
    reportUnavailableValue(expr.name(), *symbol);
  } else if (packRequiresMove(symbol->type)) {
    if (Symbol *pack = resolveMutable(expr.name())) {
      pack->valueState = ValueState::Moved;
      pack->moveOrigins = {tokenSpan(expr.name())};
    }
  }
  currentType = symbol->type;
}

auto SemanticVisitor::Impl::visitPostfixExpr(const Postfix &expr) -> void {
  const SemanticType type = analyze(
      expr.expression(),
      OccurrenceRole::Reference | OccurrenceRole::Read | OccurrenceRole::Write);
  if (type.kind == SemanticType::RawPointer ||
      type.kind == SemanticType::StringView) {
    if (rejectCOpaquePointeeOperation(type, expr.oper(),
                                      "raw-pointer arithmetic")) {
      currentType = SemanticType::Unknown;
      return;
    }
    const bool validPointee = type.arguments.size() == 1 &&
                              type.arguments.front() != SemanticType::Void;
    const bool mutableTarget = isMutableTarget(expr.expression());
    if (!validPointee) {
      report(expr.oper(), "Arithmetic on void* is not supported.", "GTI-S2056");
    }
    if (validPointee && mutableTarget) {
      requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                    "Raw pointer arithmetic");
    }
  } else if (type != SemanticType::Unknown && !isNumeric(type)) {
    report(expr.oper(), "Increment and decrement require a numeric value.");
  }
  if (!isMutableTarget(expr.expression())) {
    report(expr.oper(),
           type.kind == SemanticType::RawPointer
               ? "Increment and decrement require a reseatable "
                 "'mut' raw pointer binding."
               : "Increment and decrement require an "
                 "assignable value.",
           type.kind == SemanticType::RawPointer ? "GTI-S2002" : "GTI-S2000");
  }
  currentType = type;
}

auto SemanticVisitor::Impl::visitQualifiedNameExpr(const QualifiedName &expr)
    -> void {
  if (expr.ownerType() &&
      protocolConceptOwner(*expr.ownerType(), currentNamespace)) {
    // `C<X>::operation` names a concept operation, which only a call uses.
    if (!analyzingCallCallee) {
      report(expr.name().last(), "A concept operation can only be called.",
             "GTI-S2123");
    }
    currentType =
        analyzingCallCallee ? SemanticType::Function : SemanticType::Unknown;
    return;
  }
  if (reportCompilerPrivatePath(expr.name())) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (expr.name().last().completion) {
    captureQualifiedCompletion(expr.name(),
                               expr.ownerType() ? &*expr.ownerType() : nullptr);
    currentType = SemanticType::Unknown;
    return;
  }
  const auto qualifierDiagnostics = diagnostics.size();
  recordQualifiedPathUses(expr.name());
  if (diagnostics.size() != qualifierDiagnostics) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (!validateClassPathAliases(expr.name(), expr.name().last())) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (expr.name().segments.size() > 1) {
    NamePath ownerPath(std::vector<Token>(expr.name().segments.begin(),
                                          expr.name().segments.end() - 1));
    if (const auto owner = resolveClassPath(ownerPath, currentNamespace)) {
      if (!validateNestedClassAccess(*owner, expr.name().last())) {
        currentType = SemanticType::Unknown;
        return;
      }
      // Validate the source path before instantiating its generic owner.
      // A qualified static member is not a protocol invocation; otherwise
      // unrelated diagnostics inside the instance can mask this path rule.
      const ClassInfo &ownerInfo = classInfo(*owner);
      const auto member = ownerInfo.members.find(expr.name().last().lexeme);
      if (expr.ownerType() && !ownerInfo.genericParameters.empty() &&
          member != ownerInfo.members.end() &&
          member->second.symbol.staticMember) {
        report(expr.name().last(),
               "Static members of generic classes and structs require "
               "qualified generic member paths, which are not supported "
               "yet.",
               "GTI-S2039");
        currentType = SemanticType::Unknown;
        return;
      }
    }
  }
  if (expr.ownerType()) {
    validateType(*expr.ownerType());
    recordTypeUse(*expr.ownerType());
  }
  const auto concreteEnumerator = resolveEnumerator(expr);
  const Symbol *symbol = concreteEnumerator ? &concreteEnumerator->symbol
                                            : resolveQualified(expr.name());
  if (symbol && !concreteEnumerator &&
      symbol->type.kind == SemanticType::Enum && symbol->type.enumId != 0 &&
      symbol->type.enumId <= enums.size() &&
      !enums[symbol->type.enumId - 1].genericParameters.empty()) {
    report(expr.name().last(),
           "A generic payload variant requires a concrete enum owner type.",
           "GTI-S2067");
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol == nullptr) {
    if (expr.name().segments.size() >= 2) {
      const NamePath ownerPath(std::vector<Token>(
          expr.name().segments.begin(), expr.name().segments.end() - 1));
      if (const std::optional<ClassId> classId =
              resolveClassPath(ownerPath, currentNamespace)) {
        const ClassInfo &owner = classInfo(*classId);
        const auto member = owner.members.find(expr.name().last().lexeme);
        if (member != owner.members.end() &&
            !member->second.symbol.staticMember) {
          report(expr.name().last(),
                 "Instance member '" + expr.name().last().lexeme +
                     "' requires an object.",
                 "GTI-S2039");
        } else {
          report(expr.name().last(),
                 "Unknown static member '" + expr.name().last().lexeme +
                     "' on '" + owner.name.lexeme + "'.",
                 "GTI-S2039");
        }
        currentType = SemanticType::Unknown;
        return;
      }
      if (resolveEnumPath(ownerPath, currentNamespace)) {
        report(expr.name().last(),
               "Unknown enumerator '" + expr.name().last().lexeme +
                   "' in scoped enum '" + pathSpelling(ownerPath) + "'.",
               "GTI-S2036");
        diagnostics.back().missingEnumerator = true;
        currentType = SemanticType::Unknown;
        return;
      }
    }
    if (!reportInvisibleSymbol(expr.name().last(), pathSpelling(expr.name()),
                               resolveQualifiedGlobally(expr.name()))) {
      report(expr.name().last(),
             "Undefined qualified name '" + pathSpelling(expr.name()) + "'.");
      diagnostics.back().missingIncludeName = expr.name().last().lexeme;
    }
    currentType = SemanticType::Unknown;
    return;
  }
  if (!isCompilerTrustedRequester(expr.name().last()) &&
      symbol->compilerPrivate) {
    reportCompilerPrivateAccess(expr.name().last(), pathSpelling(expr.name()));
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->ownerClass != 0 && symbol->type != SemanticType::Function &&
      !canAccessMember(symbol->access, symbol->ownerClass,
                       SemanticType::Unknown,
                       expr.ownerType() ? typeOf(*expr.ownerType())
                                        : SemanticType::Unknown)) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2007", DiagnosticPhase::Semantics, expr.name().last(),
        "Static member '" + expr.name().last().lexeme + "' of '" +
            classInfo(symbol->ownerClass).name.lexeme + "' is " +
            std::string(accessModifierSpelling(symbol->access)) + ".");
    diagnostic.related.push_back(
        {tokenSpan(symbol->declaration), "Static member declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  if (const auto &enumerator = concreteEnumerator) {
    const SemanticType &type = enumerator->symbol.type;
    if (type.enumId != 0 && type.enumId <= enums.size() &&
        !enums[type.enumId - 1].genericParameters.empty() &&
        type.arguments.empty() && type.valueArguments.empty()) {
      report(expr.name().last(),
             "A generic payload variant requires a concrete enum owner type.",
             "GTI-S2067");
      currentType = SemanticType::Unknown;
      return;
    }
    semanticModel.record(
        expr, ResolvedEnumeratorInfo{.owner = type.enumId,
                                     .type = type,
                                     .declaration = enumerator->declaration,
                                     .value = enumerator->value,
                                     .variantIndex = enumerator->variantIndex});
    if (type.enumId != 0 && type.enumId <= enums.size() &&
        enums[type.enumId - 1].payload && enumerator->payloadTypes.empty())
      semanticModel.recordBorrowDependencySet(
          expr, {.possibleAlternatives = {
                     {.conditions = {{.enumeration = type,
                                      .variant = enumerator->variantIndex}}}}});
    if (type.enumId != 0 && type.enumId <= enums.size() &&
        enums[type.enumId - 1].payload && !enumerator->payloadTypes.empty() &&
        !allowPayloadEnumeratorReference) {
      report(expr.name().last(),
             "Payload variant '" + expr.name().last().lexeme + "' requires " +
                 std::to_string(enumerator->payloadTypes.size()) +
                 " constructor argument" +
                 (enumerator->payloadTypes.size() == 1 ? "." : "s."),
             "GTI-S2067");
    }
  }
  if (symbol->type == SemanticType::Function && !analyzingCallCallee) {
    if (contextualInitializerType &&
        contextualInitializerType->kind == SemanticType::NativeFunction) {
      currentType = analyzeNativeFunctionItem(
          expr, *symbol, *contextualInitializerType, expr.name().last());
      return;
    }
    if (contextualInitializerType &&
        contextualInitializerType->kind == SemanticType::FunctionItem) {
      currentType = analyzeFunctionItem(
          expr, *symbol, *contextualInitializerType, expr.name().last());
      return;
    }
    currentType = analyzeFunctionItem(expr, *symbol, SemanticType::Unknown,
                                      expr.name().last());
    return;
  }
  currentType = symbol->type;
}

auto SemanticVisitor::Impl::visitThisExpr(const This &expr) -> void {
  if (currentProgramEffectOwner.kind == ProgramEffectOwnerKind::Initializer &&
      isThreadLocalStorage(currentProgramEffectOwner.id)) {
    report(expr.keyword(),
           "A thread-local initializer cannot depend on an automatic receiver; "
           "its initializer has independent storage duration.",
           "GTI-S2124");
    currentType = SemanticType::Unknown;
    return;
  }
  if (analyzingDefaultArgument) {
    report(expr.keyword(),
           "A default argument is declaration-scoped and cannot use "
           "'this'.",
           "GTI-S2077");
    currentType = SemanticType::Unknown;
    return;
  }
  if (analyzingConstructorInitializer) {
    report(expr.keyword(),
           "Cannot use 'this' in a constructor initializer expression.");
    currentType = SemanticType::Unknown;
    return;
  }
  if (lambdaDepth > 0) {
    const Symbol *capture = resolve(expr.keyword());
    if (capture == nullptr || !capture->lambdaCapture ||
        capture->type.kind != SemanticType::Reference) {
      report(expr.keyword(),
             "The receiver is not captured; use '[&this]' or '[mut &this]'.",
             "GTI-S2027");
      currentType = SemanticType::Unknown;
      return;
    }
    // Receiver spelling selects the checked environment binding. All place,
    // loan, access and lowering rules then follow an ordinary reference
    // capture.
    Token name = expr.keyword();
    name.kind = TokenKind::IDENTIFIER;
    auto reference = std::make_shared<Variable>(std::move(name));
    const Expr &alias = semanticModel.recordExpressionAlias(expr, reference);
    currentType = analyze(alias);
    return;
  }
  if (!currentClass || functionDepth == 0) {
    report(expr.keyword(),
           "Cannot use 'this' outside a class or struct method.");
    currentType = SemanticType::Unknown;
    return;
  }
  if (currentStaticMemberFunction) {
    report(expr.keyword(), "Static methods do not have a 'this' object.",
           "GTI-S2039");
    currentType = SemanticType::Unknown;
    return;
  }
  currentType = openClassType(*currentClass);
  if (const auto *receiver = receiverStateSymbol();
      receiver && receiver->completeBorrowSet)
    semanticModel.recordBorrowDependencySet(expr, *receiver->completeBorrowSet);
}

auto SemanticVisitor::Impl::visitSetExpr(const Set &expr) -> void {
  SemanticType objectType = analyzeProjectionBase(expr.object());
  const SemanticType receiverType = objectType;
  const bool simpleAssignment = expr.oper().kind == TokenKind::EQUAL;
  bool mutableReceiver = isMutableObject(expr.object());
  if (expr.access().kind == TokenKind::ARROW) {
    objectType = arrowTargetType(expr, expr.object(), objectType, expr.access(),
                                 !simpleAssignment);
    if (objectType == SemanticType::Unknown) {
      analyze(expr.value());
      currentType = SemanticType::Unknown;
      return;
    }
    if (const ResolvedOperatorInfo *resolved =
            simpleAssignment ? semanticModel.findOperator(expr)
                             : semanticModel.findProjectionOperator(expr)) {
      mutableReceiver =
          resolved->returnType.kind == SemanticType::Reference &&
          resolved->returnType.referenceAccess == AccessMode::Mutable;
    } else if (receiverType.kind == SemanticType::RawPointer) {
      mutableReceiver = receiverType.pointerAccess == AccessMode::Mutable;
    }
  }

  const MemberInfo *member = resolveMember(
      objectType, expr.name(),
      mutableReceiver ? std::optional{AccessMode::Mutable} : std::nullopt);
  if (member == nullptr) {
    analyze(expr.value());
    currentType = SemanticType::Unknown;
    return;
  }
  if (objectType.kind == SemanticType::Class && objectType.classId != 0 &&
      objectType.classId <= classes.size() &&
      classInfo(objectType.classId).kind == ClassKind::Union) {
    requireUnsafe(expr, UnsafeOperationKind::UnionMember, expr.name(),
                  "Union member assignment");
  }
  if (member->symbol.staticMember) {
    analyze(expr.value());
    report(expr.name(),
           "Static member '" + expr.name().lexeme +
               "' must be accessed through its class or struct name.",
           "GTI-S2039");
    currentType = SemanticType::Unknown;
    return;
  }
  const Symbol resolvedMember = substituteSymbol(member->symbol, objectType);
  const SemanticType targetType =
      resolvedMember.type.kind == SemanticType::Reference &&
              resolvedMember.type.arguments.size() == 1
          ? resolvedMember.type.arguments.front()
          : resolvedMember.type;
  SemanticPlace targetPlace = semanticPlace(expr);
  const std::optional<OverloadedOperator> mutationOperator =
      compoundOperator(expr.oper().kind);
  const bool overloadedMutation = !simpleAssignment && mutationOperator &&
                                  targetType.kind == SemanticType::Class;
  bool targetStateValid = true;
  if (!simpleAssignment) {
    if (const ProjectedValueState *state =
            unavailableProjectedState(targetPlace)) {
      reportUnavailablePlace(expr.name(), *state, &targetPlace);
      targetStateValid = false;
    }
  } else if (const ProjectedValueState *state =
                 unavailableAncestorState(targetPlace)) {
    reportUnavailablePlace(expr.name(), *state, &targetPlace);
    targetStateValid = false;
  }
  const SemanticType valueType =
      simpleAssignment
          ? analyzeInitializer(expr.value(), targetType)
          : analyzeOperatorArgument(expr.value(), targetType,
                                    compoundOperator(expr.oper().kind));
  // A carrier stored in the receiver's own field must outlive the regions
  // the field's written type gives it, as a returned carrier must.
  if (simpleAssignment && lambdaDepth == 0 &&
      (currentFunctionDeclaration != nullptr ||
       currentConstructorDeclaration != nullptr) &&
      currentClass && expr.access().kind == TokenKind::DOT &&
      exprAs<This>(expr.object().get()) != nullptr &&
      containsBorrowedState(targetType))
    if (const ClassDecl *owner = classInfo(*currentClass).declaration)
      for (const auto &member : owner->members())
        if (const auto *field = stmtAs<VariableDecl>(member.get());
            field != nullptr && field->name().lexeme == expr.name().lexeme) {
          if (currentFunctionDeclaration != nullptr)
            validateConstructedRegions(*currentFunctionDeclaration,
                                       expr.value(), field->type(), true);
          else
            validateConstructedRegions(*currentConstructorDeclaration,
                                       expr.value(), field->type(), true);
          break;
        }
  // The temporary's cleanup releases its loan, but a field written
  // through it can survive in the underlying owner. Only publish values
  // that do not need a live dependency after the guard is gone.
  if (simpleAssignment) {
    const ExprPtr *object = &expr.object();
    const ResolvedOperatorInfo *arrow = expr.access().kind == TokenKind::ARROW
                                            ? semanticModel.findOperator(expr)
                                            : nullptr;
    while (expr.access().kind != TokenKind::ARROW && arrow == nullptr) {
      const auto *field = exprAs<Get>(object->get());
      if (field == nullptr)
        break;
      if (field->access().kind == TokenKind::ARROW)
        arrow = semanticModel.findOperator(*field);
      object = &field->object();
    }
    const ExpressionInfo *temporary =
        arrow == nullptr ? nullptr : semanticModel.findExpression(**object);
    if (temporary != nullptr && temporary->traits.containsBorrowedState &&
        arrow->receiverMode == CallReceiverMode::FreshTemporaryMutable &&
        (containsBorrowedState(targetType) ||
         mayRetainText(targetType, TextStorageCheck::StoredValue)) &&
        !ownerlessTextOrigin(expr.value().get())) {
      report(expr.name(),
             "Cannot store borrowed text or references through a temporary "
             "guard. Store an owned value instead.",
             "GTI-S2045");
    }
  }

  const bool retainingReceiver = hasMirRetainingReceiver(targetPlace);
  if (simpleAssignment && !retainingReceiver &&
      targetType.kind == SemanticType::TypeParameter)
    (void)requireOwnerlessTextParameter(expr.value());
  if (simpleAssignment && (targetType.kind == SemanticType::StringView ||
                           targetType.kind == SemanticType::CString))
    noteLocalTextEscape(expr.value(), LocalTextEscapeKind::Storage,
                        "stored in a field");
  const bool directSelfMove =
      samePlace(targetPlace, movedSourcePlace(expr.value()));
  if (directSelfMove) {
    report(expr.name(), "Cannot move a place into itself.", "GTI-S2018");
  }
  if (resolvedMember.type == SemanticType::Function) {
    report(expr.name(), "Methods are not assignable.");
  } else if (!resolvedMember.assignable) {
    report(expr.name(), "Member is immutable.");
    diagnostics.back().related.push_back({tokenSpan(resolvedMember.declaration),
                                          "Immutable field declared here."});
    diagnostics.back().hints.emplace_back(
        resolvedMember.constant
            ? "A constant cannot be mutated; use separate mutable storage if a "
              "changing value is needed."
        : resolvedMember.staticMember &&
                target.executionProfile == ExecutionProfile::Concurrent
            ? "Concurrent static fields must stay immutable. Use local "
              "mutable storage or an immutable value with an approved atomic "
              "or mutex contract for synchronized mutation."
            : "Declare the field with 'mut' if it is intended to change after "
              "construction; access through its containing value must also be "
              "mutable.");
  } else if (!mutableReceiver) {
    const std::optional<ResolvedFieldUse> root = receiverRestrictedMemberRoot(
        expr.object(), expr.name(), member->symbol);
    if (!root || !reportReceiverRestrictedMutation(expr.name(), *root)) {
      report(expr.name(), "Cannot mutate through a read-only receiver.");
      appendReadOnlyPlaceContext(diagnostics.back(), expr.object());
    }
  } else if (!overloadedMutation) {
  }
  if (simpleAssignment &&
      assignsWithOperator(targetType, valueType, targetPlace)) {
    currentType = SemanticType::Unknown;
    if (resolvedMember.assignable && mutableReceiver && targetStateValid &&
        !directSelfMove)
      callAssignmentOperator(expr, expr.oper(), expr.object(), targetType,
                             valueType, expr.value(), targetPlace);
    return;
  }
  if (simpleAssignment && !isOwnershipAssignment(targetType, valueType,
                                                 expr.value(), targetPlace)) {
    report(expressionToken(expr.value()),
           "Cannot assign a value of type '" + typeSpelling(valueType) +
               "' to member '" + expr.name().lexeme + "' of type '" +
               typeSpelling(targetType) + "'.",
           "GTI-S2003");
  }
  if (overloadedMutation && resolvedMember.assignable && mutableReceiver) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, *mutationOperator, expr.object(), targetType, expr.oper(),
        std::span<const SemanticType>(&valueType, 1),
        std::span<const ExprPtr>(&expr.value(), 1), false, std::nullopt,
        OperatorReceiverState{.place = targetPlace, .mutableReceiver = true});
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }
  if (!simpleAssignment && !overloadedMutation) {
    if (targetType.kind == SemanticType::RawPointer &&
        (expr.oper().kind == TokenKind::PLUS_EQUAL ||
         expr.oper().kind == TokenKind::MINUS_EQUAL) &&
        isInteger(valueType) && targetType.arguments.size() == 1 &&
        targetType.arguments.front() != SemanticType::Void &&
        !isCOpaqueHandleType(targetType.arguments.front()) &&
        resolvedMember.assignable && mutableReceiver) {
      if (expr.access().kind != TokenKind::ARROW ||
          receiverType.kind != SemanticType::RawPointer) {
        requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                      "Raw pointer arithmetic");
      }
    }
    validateCompoundAssignment(expr.oper(), targetType, valueType,
                               expr.value().get());
  }
  if (simpleAssignment && resolvedMember.type != SemanticType::Function &&
      resolvedMember.assignable && mutableReceiver && targetStateValid &&
      !directSelfMove &&
      isOwnershipAssignment(targetType, valueType, expr.value(), targetPlace)) {
    if (targetType.kind == SemanticType::Class ||
        targetType.kind == SemanticType::Array)
      invalidateRawPointerOrigins(targetPlace);
    assignRawPointerFields(targetPlace, expr.value().get());
    if (targetPlace.root != nullptr) {
      semanticModel.recordOwnershipEvent(
          expr, {.kind = OwnershipEventKind::Reinitialize,
                 .place = placeKey(targetPlace),
                 .before = projectedValueState(*targetPlace.root,
                                               targetPlace.projections),
                 .after = ValueState::Available});
    }
    reinitializePlace(targetPlace);
  }
  currentType = targetType;
}

auto SemanticVisitor::Impl::visitUnaryExpr(const Unary &expr) -> void {
  if (expr.oper().kind == TokenKind::QUESTION) {
    const SemanticType operandType = analyze(expr.right());
    if (operandType == SemanticType::Unknown) {
      currentType = SemanticType::Unknown;
      return;
    }
    currentType = analyzeTryablePropagation(expr, operandType);
    return;
  }
  if (expr.oper().kind == TokenKind::AWAIT) {
    // `await` is allowed directly in the body of an async function or an
    // async lambda. Outside one the operand is still checked and the result
    // is Unknown, which suppresses cascades.
    const bool insideAsync = insideAsyncBody();
    const std::optional<ContextualCallableResult> enclosingResult =
        contextualCallableResult;
    if (const Call *operand = directCall(expr.right())) {
      immediateTaskCalls.insert(operand);
      // `await f();` uses no result, so a generic callable returns
      // std::task<void> here.
      if (asyncTaskClass() != 0 && (!contextualCallableResult ||
                                    contextualCallableResult->call != operand))
        contextualCallableResult =
            ContextualCallableResult{.call = operand,
                                     .type = asyncTaskType(SemanticType::Void),
                                     .awaited = true};
    }
    const SemanticType operandType = analyze(expr.right());
    contextualCallableResult = enclosingResult;
    if (!insideAsync) {
      diagnostics.push_back(
          makeDiagnostic(DiagnosticId::AwaitOutsideAsyncFunction, expr.oper()));
      currentType = SemanticType::Unknown;
      return;
    }
    currentType = analyzeAwait(expr, operandType);
    return;
  }
  if (contextualOperatorIntegerType &&
      (expr.oper().kind == TokenKind::PLUS ||
       expr.oper().kind == TokenKind::MINUS) &&
      contextualIntegerLiteral(&expr) != nullptr) {
    const SemanticType target = *contextualOperatorIntegerType;
    semanticModel.recordContextualIntegerOperand(expr);
    contextualOperatorIntegerType.reset();
    (void)analyze(expr.right());
    contextualOperatorIntegerType = target;
    currentType = target;
    return;
  }
  if (expr.oper().kind == TokenKind::PLUS ||
      expr.oper().kind == TokenKind::MINUS) {
    // A sign written on a suffixed literal is part of that literal constant
    // (`-128i8`), exactly as a contextual literal's sign is: the result has
    // the suffix type and the signed value is range-checked once.
    if (const LiteralExpr *literal =
            suffixedIntegerLiteral(expr.right().get(), false)) {
      checkSuffixedIntegerLiteralRange(expr, *literal);
      semanticModel.recordContextualIntegerOperand(expr);
      const LiteralExpr *enclosing =
          std::exchange(signedSuffixedIntegerLiteral, literal);
      (void)analyze(expr.right());
      signedSuffixedIntegerLiteral = enclosing;
      currentType = integerSuffixType(literal->token().numericSuffix);
      return;
    }
  }
  if (expr.oper().kind == TokenKind::MINUS) {
    if (const auto *literal =
            contextualIntegerLiteral(expr.right().get(), false);
        literal != nullptr) {
      const auto *magnitude = std::get_if<std::uint64_t>(&literal->value());
      if (magnitude != nullptr && *magnitude == (std::uint64_t{1} << 63U)) {
        const std::optional<SemanticType> enclosing =
            contextualOperatorIntegerType;
        contextualOperatorIntegerType = SemanticType::Int64;
        semanticModel.recordContextualIntegerOperand(expr);
        (void)analyze(expr.right());
        contextualOperatorIntegerType = enclosing;
        currentType = SemanticType::Int64;
        return;
      }
    }
  }
  if (expr.oper().kind == TokenKind::STAR && expr.rangeObject()) {
    const auto *rangeVariable = exprAs<Variable>(expr.rangeObject().get());
    const Symbol *rangeSymbol =
        rangeVariable == nullptr ? nullptr : resolve(rangeVariable->name());
    SemanticType rangeType =
        rangeSymbol == nullptr ? SemanticType::Unknown : rangeSymbol->type;
    if (rangeType.kind == SemanticType::Reference &&
        rangeType.arguments.size() == 1) {
      SemanticType referent = rangeType.arguments.front();
      rangeType = std::move(referent);
    }
    if (rangeType == SemanticType::Unknown && rangeSymbol != nullptr &&
        rangeSymbol->recoveryCause) {
      requestSession.recoveryCauses.insert_or_assign(
          &expr, rangeSymbol->recoveryCause);
      currentType = SemanticType::Unknown;
      return;
    }
    if (rangeType.kind == SemanticType::Array) {
      (void)analyzeProjectionBase(expr.rangeObject());
      const SemanticType indexType = analyze(expr.right());
      semanticModel.recordPlaceSelection(expr, nextPlaceSelectionId++);
      currentType = analyzeArrayIndexAfterOperands(rangeType, expr.right(),
                                                   indexType, expr.oper());
      return;
    }
  }
  const bool mutating = expr.oper().kind == TokenKind::PLUS_PLUS ||
                        expr.oper().kind == TokenKind::MINUS_MINUS;
  const std::size_t foreignAddressCount =
      requestSession.foreignAddressPlaces.size();
  if (expr.oper().kind == TokenKind::AMPERSAND) {
    requestSession.foreignAddressPlaces.push_back(nullptr);
    const Expr *place = expr.right().get();
    while (place != nullptr) {
      requestSession.foreignAddressPlaces.push_back(place);
      if (const auto *group = exprAs<Grouping>(place))
        place = group->expression().get();
      else if (const auto *field = exprAs<Get>(place)) {
        if (field->access().kind == TokenKind::ARROW)
          break;
        place = field->object().get();
      } else if (const auto *index = exprAs<Index>(place))
        place = index->object().get();
      else
        break;
    }
    ++programStoragePlaceUseDepth;
  }
  // A dereference passes its own use to the operand through operator*; the
  // other value operators read their operand.
  const std::optional<ResultUse> use = resultUseFor(expr);
  std::optional<ResultUseScope> operandUse;
  const std::optional<OverloadedOperator> readingOperation =
      expr.oper().kind == TokenKind::BANG
          ? std::optional(OverloadedOperator::ContextualBool)
      : expr.oper().kind == TokenKind::MINUS
          ? std::optional(OverloadedOperator::Minus)
      : expr.oper().kind == TokenKind::PLUS
          ? std::optional(OverloadedOperator::Plus)
      : expr.oper().kind == TokenKind::TILDE
          ? std::optional(OverloadedOperator::BitwiseNot)
          : std::nullopt;
  if (consultsResultUse(expr.right().get())) {
    if (expr.oper().kind == TokenKind::STAR && use)
      operandUse.emplace(
          *this, expr.right().get(),
          prependResultUseStep(
              operatorResultUseStep(OverloadedOperator::Dereference), use),
          use->top);
    else if (readingOperation)
      operandUse.emplace(*this, expr.right().get(),
                         std::vector{operatorResultUseStep(*readingOperation)},
                         ResultUseAccess::ReadOnly);
  }
  const SemanticType rightType =
      mutating ? analyze(expr.right(), OccurrenceRole::Reference |
                                           OccurrenceRole::Read |
                                           OccurrenceRole::Write)
               : (expr.oper().kind == TokenKind::STAR
                      ? analyzeProjectionBase(expr.right())
                  : expr.oper().kind == TokenKind::BANG
                      ? analyzeExpectedCallableResult(expr.right(),
                                                      SemanticType::Bool)
                      : analyze(expr.right()));
  operandUse.reset();
  if (expr.oper().kind == TokenKind::AMPERSAND) {
    requestSession.foreignAddressPlaces.resize(foreignAddressCount);
    --programStoragePlaceUseDepth;
  }

  if (expr.oper().kind == TokenKind::AMPERSAND) {
    const ExpressionInfo *info = semanticModel.findExpression(*expr.right());
    if (info == nullptr || info->category != ValueCategory::Place ||
        rightType == SemanticType::Function ||
        rightType.kind == SemanticType::TypeName) {
      report(expr.oper(),
             "Raw address-of requires an addressable place, not a "
             "temporary or function.",
             "GTI-S2056");
      currentType = SemanticType::Unknown;
      return;
    }
    if (rightType.kind == SemanticType::Array) {
      report(expr.oper(),
             "Fixed arrays do not decay to raw pointers; take the address "
             "of an element such as '&values[0]'.",
             "GTI-S2056");
      currentType = SemanticType::Unknown;
      return;
    }
    SemanticType pointee = rightType;
    if (pointee.kind == SemanticType::Reference &&
        pointee.arguments.size() == 1) {
      SemanticType referent = pointee.arguments.front();
      pointee = std::move(referent);
    }
    SemanticType addressType = SemanticType::rawPointerTo(
        std::move(pointee), info->access == AccessMode::Mutable
                                ? AccessMode::Mutable
                                : AccessMode::ReadOnly);
    if (info->access == AccessMode::Mutable) {
      recordMutableBindingUse(expr.right());
    }
    // Forming an inert address does not assert pointee validity. Operand
    // evaluation above retains its own access, bounds and unsafe checks.
    currentType = std::move(addressType);
    return;
  }

  if ((expr.oper().kind == TokenKind::PLUS_PLUS ||
       expr.oper().kind == TokenKind::MINUS_MINUS) &&
      rightType.kind == SemanticType::RawPointer) {
    if (rejectCOpaquePointeeOperation(rightType, expr.oper(),
                                      "raw-pointer arithmetic")) {
      currentType = SemanticType::Unknown;
      return;
    }
    const bool validPointee = rightType.arguments.size() == 1 &&
                              rightType.arguments.front() != SemanticType::Void;
    const bool mutableTarget = isMutableTarget(expr.right());
    if (!validPointee) {
      report(expr.oper(), "Arithmetic on void* is not supported.", "GTI-S2056");
    }
    if (!mutableTarget) {
      report(expr.oper(),
             "Increment and decrement require a reseatable 'mut' raw "
             "pointer binding.",
             "GTI-S2002");
    }
    if (validPointee && mutableTarget) {
      requireUnsafe(expr, UnsafeOperationKind::PointerArithmetic, expr.oper(),
                    "Raw pointer arithmetic");
    }
    currentType = rightType;
    return;
  }

  const std::optional<OverloadedOperator> mutationOperator =
      expr.oper().kind == TokenKind::PLUS_PLUS
          ? std::optional<OverloadedOperator>{OverloadedOperator::PreIncrement}
      : expr.oper().kind == TokenKind::MINUS_MINUS
          ? std::optional<OverloadedOperator>{OverloadedOperator::PreDecrement}
          : std::nullopt;
  if (mutationOperator &&
      (rightType.kind == SemanticType::Class ||
       (rightType.kind == SemanticType::TypeParameter &&
        hasSymbolicOperatorRequirement(*mutationOperator, rightType)))) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, *mutationOperator, expr.right(), rightType, expr.oper());
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }

  if (expr.oper().kind == TokenKind::STAR) {
    if (rightType == SemanticType::Unknown) {
      const auto cause = requestSession.recoveryCauses.find(expr.right().get());
      if (cause != requestSession.recoveryCauses.end()) {
        requestSession.recoveryCauses.insert_or_assign(&expr, cause->second);
        currentType = SemanticType::Unknown;
        return;
      }
    }
    if (rightType.kind == SemanticType::RawPointer) {
      if (rejectCOpaquePointeeOperation(rightType, expr.oper(),
                                        "raw-pointer dereference")) {
        currentType = SemanticType::Unknown;
        return;
      }
      if (rightType.arguments.size() != 1 ||
          rightType.arguments.front() == SemanticType::Void) {
        report(expr.oper(), "void* cannot be dereferenced.", "GTI-S2056");
        currentType = SemanticType::Unknown;
      } else {
        requireUnsafe(expr, UnsafeOperationKind::RawDereference, expr.oper(),
                      "Raw pointer dereference");
        validateRawPointerAccess(expr.right(), expr.oper(),
                                 AccessMode::ReadOnly);
        currentType = rightType.arguments.front();
      }
    } else if (rightType.kind == SemanticType::Class ||
               (rightType.kind == SemanticType::TypeParameter &&
                hasSymbolicOperatorRequirement(OverloadedOperator::Dereference,
                                               rightType))) {
      const std::optional<CallableCandidate> selected = resolveOperator(
          expr, OverloadedOperator::Dereference, expr.right(), rightType,
          expr.oper(), {}, {}, false, std::nullopt, std::nullopt, false,
          (preferReadOnlySubscriptReceiverDepth != 0 &&
           !(contextualInitializerType &&
             contextualInitializerType->kind == SemanticType::Reference &&
             contextualInitializerType->referenceAccess ==
                 AccessMode::Mutable)) ||
              readOnlyAccessorOperator(use, rightType,
                                       OverloadedOperator::Dereference));
      currentType = selected ? callExpressionType(selected->returnType)
                             : SemanticType::Unknown;
    } else {
      report(expr.oper(), "Dereference requires a class defining operator*.",
             "GTI-S2022");
      currentType = SemanticType::Unknown;
    }
    return;
  }

  const std::optional<OverloadedOperator> valueOperator =
      unaryValueOperator(expr.oper().kind);
  if (valueOperator &&
      (rightType.kind == SemanticType::Class ||
       (rightType.kind == SemanticType::TypeParameter &&
        hasSymbolicOperatorRequirement(*valueOperator, rightType)))) {
    const std::optional<CallableCandidate> selected = resolveOperator(
        expr, *valueOperator, expr.right(), rightType, expr.oper());
    currentType = selected ? callExpressionType(selected->returnType)
                           : SemanticType::Unknown;
    return;
  }

  if (expr.oper().kind == TokenKind::BANG) {
    requireBool(expr.right(), rightType, expr.oper(),
                "Logical negation requires bool.");
    currentType = SemanticType::Bool;
    return;
  }

  if (expr.oper().kind == TokenKind::TILDE) {
    if (rightType != SemanticType::Unknown && !isIntegral(rightType)) {
      report(expr.oper(), "Bitwise complement requires an integer operand.");
      currentType = SemanticType::Unknown;
    } else {
      currentType = promotedInteger(rightType);
    }
    return;
  }

  if (rightType != SemanticType::Unknown &&
      (expr.oper().kind == TokenKind::MINUS
           ? !isSignedNumeric(rightType) && !isUnsignedInteger(rightType)
           : !isNumeric(rightType))) {
    report(expr.oper(), expr.oper().kind == TokenKind::MINUS
                            ? "Unary '-' requires a signed numeric value."
                            : "Unary operator requires a numeric value.");
  }
  if ((expr.oper().kind == TokenKind::PLUS_PLUS ||
       expr.oper().kind == TokenKind::MINUS_MINUS) &&
      !isMutableTarget(expr.right())) {
    report(expr.oper(), "Increment and decrement require an assignable value.");
  }
  if ((expr.oper().kind == TokenKind::PLUS ||
       expr.oper().kind == TokenKind::MINUS) &&
      (rightType == SemanticType::Int8 || rightType == SemanticType::Int16 ||
       rightType == SemanticType::UInt8 || rightType == SemanticType::UInt16)) {
    currentType = SemanticType::Int32;
    return;
  }
  if (expr.oper().kind == TokenKind::MINUS && isUnsignedInteger(rightType)) {
    report(expr.oper(), "Unary '-' cannot be applied to an unsigned integer.");
    currentType = SemanticType::Unknown;
    return;
  }
  currentType = rightType;
}

auto SemanticVisitor::Impl::reportTypeUsedAsValue(const Expr &expression,
                                                  const SemanticType &type)
    -> bool {
  if (type.kind != SemanticType::TypeName)
    return false;
  const std::string spelled = typeSpelling(type);
  Diagnostic diagnostic = makeDiagnostic(
      "GTI-S2003", DiagnosticPhase::Semantics, expressionToken(expression),
      "'" + spelled + "' names a type, not a value.");
  diagnostic.hints.emplace_back(
      "Construct a value with '" + spelled + "(...)' or '" + spelled +
      "{...}'; to compare types, use a compile-time query such as "
      "std::meta::is_same<A, B>().");
  diagnostics.emplace_back(std::move(diagnostic));
  return true;
}

auto SemanticVisitor::Impl::visitVariableExpr(const Variable &expr) -> void {
  if (expr.name().kind == TokenKind::EMBED_BYTES) {
    report(expr.name(), "Call embed_bytes with a string literal path.",
           "GTI-S2129");
    currentType = SemanticType::Unknown;
    return;
  }
  if (expr.isReferencePattern()) {
    report(expr.name(),
           "A borrowed payload binding is only valid directly in a "
           "payload-enum case pattern.",
           "GTI-S2067");
    currentType = SemanticType::Unknown;
    return;
  }
  if (expr.name().completion) {
    captureUnqualifiedCompletion(expr.name());
    currentType = SemanticType::Unknown;
    return;
  }
  const Symbol *symbol = resolve(expr.name());
  if (symbol == nullptr) {
    if (analyzingDefaultArgument &&
        currentDefaultParameterNames.contains(expr.name().lexeme)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2077", DiagnosticPhase::Semantics, expr.name(),
          "A default argument cannot reference a parameter from its "
          "declaration.");
      diagnostic.hints.emplace_back(
          "Move parameter-dependent computation into the function body or "
          "supply the value explicitly at the call site.");
      diagnostics.emplace_back(std::move(diagnostic));
      currentType = SemanticType::Unknown;
      return;
    }
    if (const std::optional<CompileTimeValue> parameter =
            resolveValueParameter(expr.name())) {
      if (analyzingDependentConstantCondition &&
          parameter->kind == CompileTimeValue::Parameter) {
        constantConditionGenericDependency = true;
      }
      currentType = SemanticType::UInt64;
      return;
    }
    if (!reportMissingLambdaCapture(expr.name()) &&
        !reportInvisibleSymbol(expr.name(), expr.name().lexeme,
                               resolveGlobally(expr.name()))) {
      // A lifetime binder names a region, never a runtime value.
      bool lifetimeBinder = false;
      if (currentFunctionDeclaration != nullptr)
        for (const auto &parameter :
             currentFunctionDeclaration->lifetimeParameters())
          lifetimeBinder |= parameter.name.lexeme == expr.name().lexeme;
      // A type parameter in scope names a type, not a value (issue #322).
      bool typeParameter = false;
      for (const auto &scope : typeParameterScopes)
        typeParameter |= scope.contains(expr.name().lexeme);
      if (lifetimeBinder) {
        report(expr.name(),
               "Lifetime '" + expr.name().lexeme +
                   "' names a region, not a value.",
               "GTI-S2128");
      } else if (typeParameter) {
        Diagnostic diagnostic =
            makeDiagnostic("GTI-S2003", DiagnosticPhase::Semantics, expr.name(),
                           "Type parameter '" + expr.name().lexeme +
                               "' names a type, not a value.");
        diagnostic.hints.emplace_back(
            "Construct a value with '" + expr.name().lexeme +
            "{}', or test the type with a compile-time query such as "
            "std::meta::is_same<" +
            expr.name().lexeme + ", U>().");
        diagnostics.emplace_back(std::move(diagnostic));
      } else {
        report(expr.name(), "Undefined name '" + expr.name().lexeme + "'.",
               "GTI-S2001");
        suggestVisibleLocalName(expr.name(), diagnostics.back());
        // Import advice rewrites diagnostics with import fixes to GTI-S2089.
        // An existing lexical repair is not a missing-import diagnostic.
        if (diagnostics.back().fixes.empty())
          diagnostics.back().missingIncludeName = expr.name().lexeme;
        else
          diagnostics.back().localNameRepair = true;
      }
    }
    requestSession.recoveryCauses.insert_or_assign(
        &expr,
        std::make_shared<const SemanticRecoveryCause>(SemanticRecoveryCause{
            diagnostics.back().primary, diagnostics.back().code}));
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->type == SemanticType::Unknown && symbol->recoveryCause)
    requestSession.recoveryCauses.insert_or_assign(&expr,
                                                   symbol->recoveryCause);
  if (currentProgramEffectOwner.kind == ProgramEffectOwnerKind::Initializer &&
      isThreadLocalStorage(currentProgramEffectOwner.id) &&
      (symbol->bindingKind == SemanticBindingKind::LocalVariable ||
       symbol->bindingKind == SemanticBindingKind::Parameter ||
       symbol->bindingKind == SemanticBindingKind::Field ||
       symbol->bindingKind == SemanticBindingKind::LambdaCapture) &&
      (symbol->variableDeclaration == nullptr ||
       !symbol->variableDeclaration->isThreadLocal()) &&
      !((symbol->bindingKind == SemanticBindingKind::LocalVariable ||
         symbol->bindingKind == SemanticBindingKind::Parameter) &&
        symbol->declarationEffectOwner.valid() &&
        symbol->declarationEffectOwner == currentProgramEffectOwner)) {
    Diagnostic diagnostic =
        makeDiagnostic("GTI-S2124", DiagnosticPhase::Semantics, expr.name(),
                       "A thread-local initializer cannot depend on an "
                       "enclosing automatic binding, parameter, capture or "
                       "instance field.");
    diagnostic.related.push_back(
        {tokenSpan(symbol->declaration),
         "This automatic dependency is declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  if (!isCompilerTrustedRequester(expr.name()) && symbol->compilerPrivate) {
    reportCompilerPrivateAccess(expr.name(), expr.name().lexeme);
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->ownerClass != 0 && !symbol->staticMember &&
      currentClass != symbol->ownerClass && isWithinClass(symbol->ownerClass) &&
      !isSameOrDerivedClass(openClassType(*currentClass),
                            openClassType(symbol->ownerClass))) {
    report(expr.name(),
           "Outer instance member '" + expr.name().lexeme +
               "' requires an explicit enclosing object; a nested type "
               "does not capture its enclosing instance.",
           "GTI-S2039");
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->type == SemanticType::Function && !analyzingCallCallee) {
    if (contextualInitializerType &&
        contextualInitializerType->kind == SemanticType::NativeFunction) {
      currentType = analyzeNativeFunctionItem(
          expr, *symbol, *contextualInitializerType, expr.name());
      return;
    }
    if (contextualInitializerType &&
        contextualInitializerType->kind == SemanticType::FunctionItem) {
      currentType = analyzeFunctionItem(
          expr, *symbol, *contextualInitializerType, expr.name());
      return;
    }
    currentType =
        analyzeFunctionItem(expr, *symbol, SemanticType::Unknown, expr.name());
    return;
  }
  if (symbol->type.kind == SemanticType::TypePack &&
      !analyzingPackFoldElement) {
    report(expr.name(),
           "Parameter pack '" + expr.name().lexeme +
               "' must be expanded as the final call argument with '...'.",
           "GTI-S2023");
  }
  if (symbol->ownerClass != 0 &&
      (analyzingFieldInitializer || analyzingConstructorInitializer)) {
    report(expr.name(), analyzingConstructorInitializer
                            ? "Class and struct members cannot be referenced "
                              "from constructor initializer expressions."
                            : "Class and struct members cannot be referenced "
                              "from field initializers yet.");
  }
  if (symbol->ownerClass != 0 &&
      !canAccessMember(symbol->access, symbol->ownerClass,
                       symbol->staticMember || !currentClass
                           ? SemanticType::Unknown
                           : openClassType(*currentClass))) {
    const ClassInfo &declaringOwner = classInfo(symbol->ownerClass);
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2007", DiagnosticPhase::Semantics, expr.name(),
        "Member '" + expr.name().lexeme + "' of '" +
            declaringOwner.name.lexeme + "' is " +
            std::string(accessModifierSpelling(symbol->access)) + ".");
    diagnostic.related.push_back(
        {tokenSpan(symbol->declaration), "Member declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  if (currentStaticMemberFunction && symbol->ownerClass != 0 &&
      !symbol->staticMember) {
    report(expr.name(),
           analyzingDefaultArgument
               ? "A default argument cannot access instance member '" +
                     expr.name().lexeme + "'."
               : "Static methods cannot access instance member '" +
                     expr.name().lexeme + "' without an object.",
           analyzingDefaultArgument ? "GTI-S2077" : "GTI-S2039");
    currentType = SemanticType::Unknown;
    return;
  }
  if (symbol->valueState != ValueState::Available) {
    reportUnavailableValue(expr.name(), *symbol);
  } else if (symbol->completeBorrowSet) {
    semanticModel.recordBorrowDependencySet(expr, *symbol->completeBorrowSet);
  }
  currentType = symbol->type.kind == SemanticType::Reference &&
                        symbol->type.arguments.size() == 1
                    ? symbol->type.arguments[0]
                    : symbol->type;
}

auto SemanticVisitor::Impl::binaryOperator(TokenKind kind)
    -> std::optional<OverloadedOperator> {
  switch (kind) {
  case TokenKind::PLUS:
    return OverloadedOperator::Plus;
  case TokenKind::MINUS:
    return OverloadedOperator::Minus;
  case TokenKind::STAR:
    return OverloadedOperator::Multiply;
  case TokenKind::SLASH:
    return OverloadedOperator::Divide;
  case TokenKind::PERCENT:
    return OverloadedOperator::Remainder;
  case TokenKind::AMPERSAND:
    return OverloadedOperator::BitwiseAnd;
  case TokenKind::PIPE:
    return OverloadedOperator::BitwiseOr;
  case TokenKind::CARET:
    return OverloadedOperator::BitwiseXor;
  case TokenKind::SHIFT_LEFT:
    return OverloadedOperator::ShiftLeft;
  case TokenKind::SHIFT_RIGHT:
    return OverloadedOperator::ShiftRight;
  case TokenKind::EQUAL_EQUAL:
    return OverloadedOperator::Equal;
  case TokenKind::BANG_EQUAL:
    return OverloadedOperator::NotEqual;
  case TokenKind::LESS:
    return OverloadedOperator::Less;
  case TokenKind::LESS_EQUAL:
    return OverloadedOperator::LessEqual;
  case TokenKind::GREATER:
    return OverloadedOperator::Greater;
  case TokenKind::GREATER_EQUAL:
    return OverloadedOperator::GreaterEqual;
  default:
    return std::nullopt;
  }
}

auto SemanticVisitor::Impl::compoundOperator(TokenKind kind)
    -> std::optional<OverloadedOperator> {
  switch (kind) {
  case TokenKind::PLUS_EQUAL:
    return OverloadedOperator::AddAssign;
  case TokenKind::MINUS_EQUAL:
    return OverloadedOperator::SubtractAssign;
  case TokenKind::STAR_EQUAL:
    return OverloadedOperator::MultiplyAssign;
  case TokenKind::SLASH_EQUAL:
    return OverloadedOperator::DivideAssign;
  case TokenKind::PERCENT_EQUAL:
    return OverloadedOperator::RemainderAssign;
  case TokenKind::AMPERSAND_EQUAL:
    return OverloadedOperator::BitwiseAndAssign;
  case TokenKind::PIPE_EQUAL:
    return OverloadedOperator::BitwiseOrAssign;
  case TokenKind::CARET_EQUAL:
    return OverloadedOperator::BitwiseXorAssign;
  case TokenKind::SHIFT_LEFT_EQUAL:
    return OverloadedOperator::ShiftLeftAssign;
  case TokenKind::SHIFT_RIGHT_EQUAL:
    return OverloadedOperator::ShiftRightAssign;
  default:
    return std::nullopt;
  }
}

auto SemanticVisitor::Impl::unaryValueOperator(TokenKind kind)
    -> std::optional<OverloadedOperator> {
  switch (kind) {
  case TokenKind::PLUS:
    return OverloadedOperator::Plus;
  case TokenKind::MINUS:
    return OverloadedOperator::Minus;
  case TokenKind::TILDE:
    return OverloadedOperator::BitwiseNot;
  default:
    return std::nullopt;
  }
}

auto SemanticVisitor::Impl::isCompoundOperator(OverloadedOperator kind)
    -> bool {
  switch (kind) {
  case OverloadedOperator::AddAssign:
  case OverloadedOperator::SubtractAssign:
  case OverloadedOperator::MultiplyAssign:
  case OverloadedOperator::DivideAssign:
  case OverloadedOperator::RemainderAssign:
  case OverloadedOperator::BitwiseAndAssign:
  case OverloadedOperator::BitwiseOrAssign:
  case OverloadedOperator::BitwiseXorAssign:
  case OverloadedOperator::ShiftLeftAssign:
  case OverloadedOperator::ShiftRightAssign:
    return true;
  default:
    return false;
  }
}

auto SemanticVisitor::Impl::isArithmeticOrBitwiseValueOperator(
    OverloadedOperator kind) -> bool {
  switch (kind) {
  case OverloadedOperator::Plus:
  case OverloadedOperator::Minus:
  case OverloadedOperator::Multiply:
  case OverloadedOperator::Divide:
  case OverloadedOperator::Remainder:
  case OverloadedOperator::BitwiseNot:
  case OverloadedOperator::BitwiseAnd:
  case OverloadedOperator::BitwiseOr:
  case OverloadedOperator::BitwiseXor:
  case OverloadedOperator::ShiftLeft:
  case OverloadedOperator::ShiftRight:
    return true;
  default:
    return false;
  }
}

auto SemanticVisitor::Impl::requiredParameterCount(
    std::span<const Parameter> parameters) -> std::size_t {
  const auto firstDefault = std::find_if(
      parameters.begin(), parameters.end(),
      [](const Parameter &parameter) { return parameter.hasDefault(); });
  return static_cast<std::size_t>(
      std::distance(parameters.begin(), firstDefault));
}

auto SemanticVisitor::Impl::omittedDefaultArguments(
    std::span<const Parameter> parameters, std::size_t suppliedArguments)
    -> std::vector<const Expr *> {
  std::vector<const Expr *> result;
  if (suppliedArguments >= parameters.size()) {
    return result;
  }
  result.reserve(parameters.size() - suppliedArguments);
  for (std::size_t index = suppliedArguments; index < parameters.size();
       ++index) {
    const Parameter &parameter = parameters[index];
    if (!parameter.defaultArgument || !parameter.defaultArgument->expression) {
      return {};
    }
    result.push_back(parameter.defaultArgument->expression.get());
  }
  return result;
}

auto SemanticVisitor::Impl::allocateDefaultArgumentEffectOwners(
    std::span<const Parameter> parameters) -> std::vector<std::size_t> {
  std::vector<std::size_t> result(parameters.size(), 0);
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    if (parameters[index].hasDefault()) {
      result[index] = nextDefaultArgumentEffectOwner++;
    }
  }
  return result;
}

auto SemanticVisitor::Impl::recordDefaultArgumentDependencies(
    std::span<const Expr *const> defaults) -> void {
  if (currentDefaultArgumentRoot == nullptr) {
    return;
  }
  std::vector<const Expr *> &dependencies =
      defaultArgumentDependencies[currentDefaultArgumentRoot];
  for (const Expr *dependency : defaults) {
    if (dependency != nullptr &&
        std::find(dependencies.begin(), dependencies.end(), dependency) ==
            dependencies.end()) {
      dependencies.push_back(dependency);
    }
  }
}

auto SemanticVisitor::Impl::validateDefaultArgumentCycles(
    bool reportFieldDefaults) -> void {
  enum class VisitState { Unvisited, Active, Complete };
  std::unordered_map<const Expr *, VisitState> states;
  std::vector<const Expr *> stack;
  const auto visit = [&](const Expr *root, const auto &self) -> void {
    states[root] = VisitState::Active;
    stack.push_back(root);
    const auto dependencies = defaultArgumentDependencies.find(root);
    if (dependencies != defaultArgumentDependencies.end()) {
      for (const Expr *dependency : dependencies->second) {
        if (!defaultArgumentSyntax.contains(dependency)) {
          continue;
        }
        const VisitState state = states[dependency];
        if (state == VisitState::Unvisited) {
          self(dependency, self);
          continue;
        }
        if (state != VisitState::Active) {
          continue;
        }
        const auto first = std::find(stack.begin(), stack.end(), dependency);
        if (first == stack.end() ||
            std::any_of(first, stack.end(), [&](const Expr *node) {
              return reportedDefaultArgumentCycles.contains(node);
            })) {
          continue;
        }
        std::vector<const Expr *> cycle(first, stack.end());
        const bool fields = std::ranges::any_of(cycle, [&](const Expr *node) {
          return defaultArgumentSyntax.at(node).field;
        });
        if (fields && !reportFieldDefaults)
          continue;
        for (const Expr *node : cycle) {
          reportedDefaultArgumentCycles.insert(node);
        }
        const auto &primary = defaultArgumentSyntax.at(cycle.front());
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2077", DiagnosticPhase::Semantics, primary.location,
            fields ? "Default initializers form a recursive expansion cycle."
                   : "Default arguments form a recursive expansion cycle.");
        for (std::size_t index = 1; index < cycle.size(); ++index) {
          const auto &syntax = defaultArgumentSyntax.at(cycle[index]);
          diagnostic.related.push_back(
              {tokenSpan(syntax.location),
               syntax.field
                   ? "The default of this field participates in the cycle."
                   : "This default argument participates in the cycle."});
        }
        diagnostic.hints.emplace_back(
            fields ? "Break the cycle by initializing the field in the nested "
                     "initializer or by moving the shared computation into a "
                     "function."
                   : "Break the cycle by supplying an argument in the nested "
                     "call or by moving the shared computation into a "
                     "non-defaulted helper.");
        diagnostics.emplace_back(std::move(diagnostic));
      }
    }
    stack.pop_back();
    states[root] = VisitState::Complete;
  };
  // A cycle is reported at the default that the search meets first. Start in
  // source order, so that one program always gets the same error.
  std::vector<std::pair<SourceSpan, const Expr *>> roots;
  roots.reserve(defaultArgumentSyntax.size());
  for (const auto &[root, syntax] : defaultArgumentSyntax)
    roots.emplace_back(tokenSpan(syntax.location), root);
  std::ranges::sort(roots, {}, [](const auto &entry) {
    return std::tie(entry.first.source, entry.first.start);
  });
  for (const auto &[_, root] : roots) {
    if (states[root] == VisitState::Unvisited) {
      visit(root, visit);
    }
  }
}

auto SemanticVisitor::Impl::analyzeParameterDefaults(
    std::span<const Parameter> parameters,
    std::span<const SemanticType> parameterTypes,
    std::span<const std::size_t> effectOwners,
    DefaultArgumentOwnerKind ownerKind, bool defaultsPermitted,
    std::string_view unsupportedContext, bool hasParameterPack,
    bool validateDeclarationRules) -> void {
  const std::size_t firstDefault = requiredParameterCount(parameters);
  const Parameter *firstDefaultParameter =
      firstDefault < parameters.size() ? &parameters[firstDefault] : nullptr;
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const Parameter &parameter = parameters[index];
    if (!parameter.hasDefault()) {
      if (validateDeclarationRules && firstDefaultParameter != nullptr &&
          index > firstDefault) {
        const Token &location = parameter.name.lexeme.empty()
                                    ? parameter.type.name.last()
                                    : parameter.name;
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2077", DiagnosticPhase::Semantics, location,
            "A required parameter cannot follow a parameter with a "
            "default argument.");
        diagnostic.related.push_back(
            {tokenSpan(firstDefaultParameter->defaultArgument->equal),
             "The default-argument suffix begins here."});
        diagnostic.hints.emplace_back(
            "Move required parameters before every defaulted parameter or "
            "give this parameter a default argument.");
        diagnostics.emplace_back(std::move(diagnostic));
      }
      continue;
    }

    const ParameterDefault &syntax = *parameter.defaultArgument;
    if (validateDeclarationRules) {
      defaultArgumentSyntax.insert_or_assign(
          syntax.expression.get(),
          RequestSessionState::DefaultSyntax{.location = syntax.equal});
    }
    if (validateDeclarationRules && !defaultsPermitted) {
      Diagnostic diagnostic =
          makeDiagnostic("GTI-S2077", DiagnosticPhase::Semantics, syntax.equal,
                         "Default arguments are not supported on " +
                             std::string(unsupportedContext) + ".");
      diagnostic.hints.emplace_back(
          "Use an ordinary GTI function, non-polymorphic method, or "
          "ordinary constructor and supply any boundary arguments "
          "explicitly.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
    if (validateDeclarationRules && (hasParameterPack || parameter.pack)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2077", DiagnosticPhase::Semantics, syntax.equal,
          "Default arguments cannot be combined with a parameter pack.");
      diagnostic.hints.emplace_back(
          "Keep the variadic declaration explicit, or use a fixed trailing "
          "parameter list for defaults.");
      diagnostics.emplace_back(std::move(diagnostic));
    }

    const SemanticType parameterType = index < parameterTypes.size()
                                           ? parameterTypes[index]
                                           : SemanticType::Unknown;
    if (parameterType.kind == SemanticType::Reference ||
        parameterType.kind == SemanticType::RawPointer ||
        parameterType == SemanticType::CString ||
        (parameterType != SemanticType::Unknown &&
         parameterType.kind != SemanticType::TypeParameter &&
         containsBorrowedState(parameterType))) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2077", DiagnosticPhase::Semantics, syntax.equal,
          "A default argument must initialize an owned or plain value; "
          "reference, raw-pointer, C-string, and borrowed-state parameters "
          "remain explicit.");
      diagnostic.hints.emplace_back(
          "Pass the borrowed boundary explicitly so its origin and lifetime "
          "remain visible at the call site.");
      diagnostics.emplace_back(std::move(diagnostic));
    }

    const ProgramEffectOwner enclosingEffectOwner = currentProgramEffectOwner;
    if (validateDeclarationRules && index < effectOwners.size() &&
        effectOwners[index] != 0) {
      currentProgramEffectOwner = {
          .kind = ownerKind == DefaultArgumentOwnerKind::Function
                      ? ProgramEffectOwnerKind::FunctionDefaultArgument
                      : ProgramEffectOwnerKind::ConstructorDefaultArgument,
          .id = effectOwners[index]};
      programEffects.try_emplace(currentProgramEffectOwner);
    }
    const bool enclosingDefaultArgument = analyzingDefaultArgument;
    const Expr *enclosingDefaultArgumentRoot = currentDefaultArgumentRoot;
    std::unordered_set<std::string> enclosingDefaultParameterNames =
        std::move(currentDefaultParameterNames);
    const bool enclosingStaticMemberFunction = currentStaticMemberFunction;
    analyzingDefaultArgument = true;
    currentDefaultArgumentRoot = syntax.expression.get();
    currentDefaultParameterNames.clear();
    for (const Parameter &candidate : parameters) {
      if (!candidate.name.lexeme.empty()) {
        currentDefaultParameterNames.insert(candidate.name.lexeme);
      }
    }
    // Defaults resolve in declaration scope and never receive an implicit
    // object. Static members remain available through the class scope.
    currentStaticMemberFunction = true;
    const SemanticType actual =
        analyzeInitializer(syntax.expression, parameterType);
    currentStaticMemberFunction = enclosingStaticMemberFunction;
    currentDefaultParameterNames = std::move(enclosingDefaultParameterNames);
    currentDefaultArgumentRoot = enclosingDefaultArgumentRoot;
    analyzingDefaultArgument = enclosingDefaultArgument;
    currentProgramEffectOwner = enclosingEffectOwner;

    if (parameterType != SemanticType::Unknown &&
        parameterType.kind != SemanticType::TypeParameter &&
        parameterType.kind != SemanticType::TypePack &&
        actual != SemanticType::Unknown &&
        !callArgumentMatches(parameterType, actual, syntax.expression)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2077", DiagnosticPhase::Semantics,
          expressionToken(syntax.expression),
          "Default argument for parameter " + std::to_string(index + 1) +
              " has type '" + typeSpelling(actual) +
              "' but the parameter requires '" + typeSpelling(parameterType) +
              "'.");
      diagnostic.related.push_back({tokenSpan(parameter.type.name.last()),
                                    "The parameter type is declared here."});
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
}

auto SemanticVisitor::Impl::makeConstexprInterpreter() const
    -> ConstexprInterpreter {
  ConstexprInterpreter context;
  context.work = requestSession.constexprWork
                     ? requestSession.constexprWork
                     : std::make_shared<ConstexprWorkBudget>();
  if (!instanceTypeSubstitution.empty() || !instanceValueSubstitution.empty()) {
    context.substitutions.push_back({.types = instanceTypeSubstitution,
                                     .values = instanceValueSubstitution});
  }
  return context;
}

auto SemanticVisitor::Impl::constexprType(
    SemanticType type, const ConstexprInterpreter &context) const
    -> SemanticType {
  for (const GenericSubstitution &substitution : context.substitutions) {
    type = substituteType(type, substitution);
  }
  return type;
}

auto SemanticVisitor::Impl::constexprValue(
    CompileTimeValue value, const ConstexprInterpreter &context) const
    -> CompileTimeValue {
  if (value.kind != CompileTimeValue::Parameter) {
    return value;
  }
  for (auto substitution = context.substitutions.rbegin();
       substitution != context.substitutions.rend(); ++substitution) {
    const auto found = substitution->values.find(value.parameterId);
    if (found != substitution->values.end()) {
      value = found->second;
      if (value.kind != CompileTimeValue::Parameter) {
        break;
      }
    }
  }
  return value;
}

auto SemanticVisitor::Impl::isSupportedConstexprType(
    const SemanticType &type, bool allowDependent,
    std::vector<SemanticType> *visiting, bool transient, bool *hasAddress) const
    -> bool {
  if (allowDependent && type.kind == SemanticType::TypeParameter) {
    return true;
  }
  // An execution-local owner is not a persistable constant. Signature checks
  // admit it; the verified executor must destroy every allocation before
  // publishing the outer request's passive result.
  if (transient && type.kind == SemanticType::UniqueOwner)
    return type.arguments.size() == 1 &&
           isSupportedConstexprType(type.arguments[0], allowDependent, visiting,
                                    true);
  if (type.kind == SemanticType::Reference ||
      type.kind == SemanticType::RawPointer) {
    if (hasAddress)
      *hasAddress = true;
    return type.arguments.size() == 1 &&
           (transient ? type.kind == SemanticType::RawPointer
                      : isReadOnlyConstantAddressType(type));
  }
  if (transient && type.kind == SemanticType::TypePack)
    return (!type.concretePack && allowDependent) ||
           (type.concretePack &&
            std::all_of(type.arguments.begin(), type.arguments.end(),
                        [&](const auto &element) {
                          return isSupportedConstexprType(
                              element, allowDependent, visiting, true);
                        }));
  if (constantIntegerDomain(type).has_value() ||
      semanticFloatFormat(type).has_value() || type == SemanticType::Bool ||
      type == SemanticType::Char || type == SemanticType::StringView ||
      type == SemanticType::NullPtr) {
    return true;
  }
  if (type.kind == SemanticType::Enum) {
    const EnumTypeInfo *enumeration = semanticModel.findEnumType(type.enumId);
    if (!enumeration || !enumeration->payload)
      return enumeration != nullptr;
    std::vector<SemanticType> localVisiting;
    if (!visiting)
      visiting = &localVisiting;
    if (std::find(visiting->begin(), visiting->end(), type) != visiting->end())
      return false;
    visiting->push_back(type);
    const auto substitution = enumSubstitution(type);
    bool supported = true;
    for (const auto &variant : enumeration->enumerators)
      for (const auto &payload : variant.payloadTypes)
        supported &= isSupportedConstexprType(
            substituteType(payload, substitution), allowDependent, visiting,
            transient, hasAddress);
    visiting->pop_back();
    return supported;
  }
  if (type.kind == SemanticType::Array && type.arguments.size() == 1) {
    if (!allowDependent && type.arrayLengthParameterId != 0) {
      return false;
    }
    return isSupportedConstexprType(type.arguments.front(), allowDependent,
                                    visiting, transient, hasAddress);
  }
  if (type.kind != SemanticType::Class) {
    return false;
  }
  const ClassInfo *owner = classInfo(type);
  if (owner == nullptr || owner->kind == ClassKind::Interface ||
      owner->kind == ClassKind::Union || !owner->bases.empty() ||
      owner->compilerCapability == CompilerCapabilityTypeKind::ErasedObject ||
      owner->polymorphic || (!transient && owner->destructor)) {
    return false;
  }
  std::vector<SemanticType> localVisiting;
  if (visiting == nullptr) {
    visiting = &localVisiting;
  }
  if (std::find(visiting->begin(), visiting->end(), type) != visiting->end()) {
    return false;
  }
  visiting->push_back(type);
  const GenericSubstitution substitution = classSubstitution(type);
  for (const FieldInfo &field : owner->fields) {
    if (field.declaration == nullptr) {
      visiting->pop_back();
      return false;
    }
    const auto member = owner->members.find(field.declaration->name().lexeme);
    if (member != owner->members.end() && transient &&
        member->second.symbol.type.kind == SemanticType::Reference &&
        member->second.symbol.type.arguments.size() == 1)
      continue;
    if (member == owner->members.end() ||
        !isSupportedConstexprType(
            substituteType(member->second.symbol.type, substitution),
            allowDependent, visiting, transient, hasAddress)) {
      visiting->pop_back();
      return false;
    }
  }
  visiting->pop_back();
  return true;
}

auto SemanticVisitor::Impl::isSupportedConstexprSignatureType(
    const SemanticType &type) const -> bool {
  if (type.kind != SemanticType::Reference || type.arguments.size() != 1)
    return isSupportedConstexprType(type, true, nullptr, true);
  const auto &referent = type.arguments.front();
  if (const auto *owner = classInfo(referent);
      owner &&
      owner->compilerCapability == CompilerCapabilityTypeKind::ErasedObject)
    return type.referenceAccess == AccessMode::ReadOnly;
  return isSupportedConstexprType(referent, true, nullptr, true);
}

auto SemanticVisitor::Impl::validateConstexprFunction(
    const FunctionDecl &function, bool methodDeclaration,
    bool intrinsicDeclaration, const SemanticType &returnType, bool entryPoint)
    -> bool {
  if (!function.isConstexpr()) {
    return true;
  }

  bool valid = true;
  const auto reject = [&](const Token &location, std::string message,
                          std::string hint = {}) {
    report(location, std::move(message), "GTI-S2057");
    if (!hint.empty()) {
      diagnostics.back().hints.emplace_back(std::move(hint));
    }
    valid = false;
  };
  const auto *functionInfo = semanticModel.findFunction(function);
  const auto *definition =
      functionInfo == nullptr ? &function : functionInfo->bodyDeclaration();
  const bool staticMethod =
      functionInfo != nullptr && functionInfo->staticMember;
  if (!definition->body()) {
    reject(function.name(),
           "A constexpr function requires a body at its declaration.");
  }
  if (entryPoint) {
    reject(*function.constexprKeyword(),
           "The main entry point cannot be constexpr.");
  }
  // Concrete pack expansion is owned by ordinary semantic/HIR instantiation.
  // Constant execution sees only the resulting exact parameter sequence.
  // The symbolic declaration must describe a potentially constant-capable
  // signature. Concrete generic substitutions can still be runtime-only:
  // constexpr does not forbid using an owning T at runtime. Required constant
  // calls independently check their exact types and executed operations.
  // Syntax, receiver, linkage and ordinary ownership checks are never deferred.
  if (methodDeclaration && !staticMethod && currentClass &&
      !instanceAnalysisActive &&
      !isSupportedConstexprType(openClassType(*currentClass), true, nullptr,
                                true)) {
    reject(function.operatorName() ? function.operatorName()->keyword
                                   : function.name(),
           "A constexpr instance method requires a structural aggregate "
           "receiver with no base, polymorphism, stored reference, union "
           "state, or unsupported field.");
  }
  if (function.runtimeBinding() || intrinsicDeclaration ||
      function.hasCLinkage()) {
    reject(function.name(),
           "Runtime, intrinsic, and extern C functions cannot be declared "
           "constexpr.");
  }
  if (function.isVirtual() || function.isOverride() || function.isPure()) {
    const Token &location =
        function.isVirtual()
            ? *function.virtualKeyword()
            : (function.isOverride() ? *function.overrideKeyword()
                                     : function.pureSpecifier()->equal);
    reject(location, "Polymorphic functions cannot participate in constexpr "
                     "execution.");
  }
  if ((function.returnMutability() == Mutability::Mutable &&
       returnType.kind != SemanticType::Reference) ||
      (!instanceAnalysisActive && returnType != SemanticType::Unknown &&
       returnType != SemanticType::Void &&
       !isSupportedConstexprSignatureType(returnType))) {
    reject(function.returnType().name.last(),
           "A constexpr function must return void or a supported value: a "
           "fixed-width integer, float, double, bool, char, string_view, "
           "nullptr_t, scoped enum, fixed array, structural aggregate, or "
           "expected result with supported alternatives, or a checked "
           "reference to a "
           "supported value.");
  }
  for (const Parameter &parameter : function.parameters()) {
    const SemanticType parameterType = typeOf(parameter);
    if (!instanceAnalysisActive && parameterType != SemanticType::Unknown &&
        !isSupportedConstexprSignatureType(parameterType)) {
      reject(parameter.sourceAnchor(),
             "Constexpr function parameters must be supported "
             "values or checked references to supported values.");
    }
  }
  return valid;
}

auto SemanticVisitor::Impl::validateConstexprConstructor(
    const ConstructorDecl &constructor, const ConstructorInfo *info,
    const SemanticType &ownerType) -> bool {
  if (!constructor.isConstexpr()) {
    return true;
  }
  bool valid = true;
  const auto reject = [&](const Token &location, std::string message) {
    report(location, std::move(message), "GTI-S2057");
    valid = false;
  };
  if (info == nullptr || info->kind != ConstructorKind::Ordinary ||
      constructor.specifier() || !constructor.body()) {
    reject(constructor.name(),
           "A constexpr constructor must be an ordinary constructor with "
           "a source body.");
  }
  if (!instanceAnalysisActive &&
      !isSupportedConstexprType(ownerType, true, nullptr, true)) {
    reject(*constructor.constexprKeyword(),
           "A constexpr constructor requires a structural class or struct "
           "with supported fields and no base, polymorphism, union state, "
           "stored reference, or unsupported field.");
  }
  for (const Parameter &parameter : constructor.parameters()) {
    const SemanticType parameterType = typeOf(parameter);
    if (!instanceAnalysisActive && parameterType != SemanticType::Unknown &&
        !isSupportedConstexprSignatureType(parameterType)) {
      reject(parameter.name.lexeme.empty() ? parameter.type.name.last()
                                           : parameter.name,
             "Constexpr constructor parameters must be supported "
             "values or checked references to supported values.");
    }
  }
  return valid;
}

auto SemanticVisitor::Impl::constexprSuccess(const Expr &expression,
                                             ConstantValue value,
                                             ConstexprInterpreter &context)
    -> ConstexprEvaluation {
  // Function-body expressions can produce a different value per invocation.
  // Only cache constants belonging to the source expression being evaluated
  // outside a call frame.
  if (context.callDepth == 0 && context.recordValues) {
    semanticModel.recordConstant(expression, value);
  }
  return {.value = std::move(value), .location = expressionToken(expression)};
}

auto SemanticVisitor::Impl::constexprFailure(const Token &location,
                                             ConstantEvaluationFailure failure,
                                             std::string detail)
    -> ConstexprEvaluation {
  return {
      .failure = failure, .location = location, .detail = std::move(detail)};
}

auto SemanticVisitor::Impl::constexprStatementFailure(
    ConstexprEvaluation failure) -> ConstexprStatementEvaluation {
  return {.control = ConstexprControlFlow::Failure,
          .failure = std::move(failure)};
}

auto SemanticVisitor::Impl::findConstexprLocal(
    const ConstexprInterpreter &context, SymbolId symbol)
    -> const ConstexprLocalValue * {
  for (auto scope = context.scopes.rbegin(); scope != context.scopes.rend();
       ++scope) {
    if (const auto found = scope->find(symbol); found != scope->end()) {
      return &found->second;
    }
  }
  return nullptr;
}

auto SemanticVisitor::Impl::findMutableConstexprLocal(
    ConstexprInterpreter &context, SymbolId symbol) -> ConstexprLocalValue * {
  for (auto scope = context.scopes.rbegin(); scope != context.scopes.rend();
       ++scope) {
    if (const auto found = scope->find(symbol); found != scope->end()) {
      return &found->second;
    }
  }
  return nullptr;
}

auto SemanticVisitor::Impl::constexprCompoundOperator(TokenKind operation)
    -> std::optional<TokenKind> {
  switch (operation) {
  case TokenKind::PLUS_EQUAL:
    return TokenKind::PLUS;
  case TokenKind::MINUS_EQUAL:
    return TokenKind::MINUS;
  case TokenKind::STAR_EQUAL:
    return TokenKind::STAR;
  case TokenKind::SLASH_EQUAL:
    return TokenKind::SLASH;
  case TokenKind::PERCENT_EQUAL:
    return TokenKind::PERCENT;
  case TokenKind::AMPERSAND_EQUAL:
    return TokenKind::AMPERSAND;
  case TokenKind::PIPE_EQUAL:
    return TokenKind::PIPE;
  case TokenKind::CARET_EQUAL:
    return TokenKind::CARET;
  case TokenKind::SHIFT_LEFT_EQUAL:
    return TokenKind::SHIFT_LEFT;
  case TokenKind::SHIFT_RIGHT_EQUAL:
    return TokenKind::SHIFT_RIGHT;
  default:
    return std::nullopt;
  }
}

auto SemanticVisitor::Impl::evaluateConstexprMutation(
    const Expr &source, const ExprPtr &target, const Token &operation,
    bool postfix, ConstexprInterpreter &context) -> ConstexprEvaluation {
  const SymbolId symbol =
      target ? semanticModel.findResolvedSymbol(*target) : SymbolId{0};
  ConstexprLocalValue *local = findMutableConstexprLocal(context, symbol);
  if (local == nullptr) {
    return constexprFailure(
        operation, ConstantEvaluationFailure::NonConstantReference,
        "A constexpr function can only mutate its local bindings and "
        "parameters.");
  }
  if (!*local) {
    return constexprFailure(
        operation, ConstantEvaluationFailure::NonConstantReference,
        "The increment or decrement reads an uninitialized local binding.");
  }
  const auto *integer = std::get_if<ConstantInteger>(&**local);
  if (integer == nullptr && !std::holds_alternative<BinaryFloat>(**local)) {
    return constexprFailure(operation,
                            ConstantEvaluationFailure::InvalidOperands);
  }
  const ConstantValue previous = **local;
  const auto *floating = std::get_if<BinaryFloat>(&previous);
  const ConstantValue one = ConstantValue{makeConstantInteger(
      {.magnitude = 1},
      integer == nullptr
          ? CheckedIntegerDomain{.width = 32, .signedValue = true}
          : integer->domain)};
  const ConstantEvaluation evaluated = evaluateConstantBinary(
      operation.kind == TokenKind::PLUS_PLUS ? TokenKind::PLUS
                                             : TokenKind::MINUS,
      previous, one,
      integer == nullptr ? std::optional<CheckedIntegerDomain>{}
                         : std::optional<CheckedIntegerDomain>{integer->domain},
      floating == nullptr ? std::optional<BinaryFloatFormat>{}
                          : std::optional<BinaryFloatFormat>{floating->format});
  if (!evaluated) {
    return constexprFailure(operation, evaluated.failure);
  }
  **local = *evaluated.value;
  return constexprSuccess(source, postfix ? previous : **local, context);
}

auto SemanticVisitor::Impl::defaultConstexprValue(
    const SemanticType &type, ConstexprInterpreter &context) const
    -> ConstantEvaluation {
  if (!chargeConstexprStep(context)) {
    return {.failure = ConstantEvaluationFailure::ResourceLimit};
  }
  if (const std::optional<CheckedIntegerDomain> domain =
          constantIntegerDomain(type)) {
    return {.value = ConstantValue{makeConstantInteger({}, *domain)}};
  }
  if (const std::optional<BinaryFloatFormat> format =
          semanticFloatFormat(type)) {
    return convertConstantFloat(
        ConstantValue{makeConstantInteger(
            {}, CheckedIntegerDomain{.width = 32, .signedValue = true})},
        *format);
  }
  if (type == SemanticType::Bool) {
    return {.value = ConstantValue{false}};
  }
  if (type == SemanticType::Char) {
    return {.value = ConstantValue{CharacterLiteral{}}};
  }
  if (type == SemanticType::StringView) {
    return {.value = ConstantValue{std::string{}}};
  }
  if (type == SemanticType::NullPtr) {
    return {.value = ConstantValue{NullConstant{}}};
  }
  if (type.kind == SemanticType::Array && type.arguments.size() == 1 &&
      type.arrayLengthParameterId == 0) {
    ConstantAggregate aggregate{.kind = ConstantAggregateKind::Array,
                                .exactType =
                                    std::make_shared<const SemanticType>(type)};
    aggregate.elements.reserve(type.arrayLength);
    for (std::uint64_t index = 0; index < type.arrayLength; ++index) {
      ConstantEvaluation element =
          defaultConstexprValue(type.arguments.front(), context);
      if (!element) {
        return element;
      }
      aggregate.elements.push_back(*element.value);
    }
    return {.value =
                ConstantValue{makeConstantAggregate(std::move(aggregate))}};
  }
  return {.failure = ConstantEvaluationFailure::UnsupportedType};
}

auto SemanticVisitor::Impl::seedConstexprValueParameters(
    const std::vector<GenericParameterInfo> &parameters,
    const GenericSubstitution &substitution,
    std::unordered_map<SymbolId, ConstexprLocalValue> &scope) -> void {
  for (const GenericParameterInfo &parameter : parameters) {
    if (!parameter.value) {
      continue;
    }
    const auto found = substitution.values.find(parameter.id);
    if (found == substitution.values.end() ||
        found->second.kind != CompileTimeValue::UInt64) {
      continue;
    }
    const SymbolId symbol = symbolForDeclaration(parameter.name);
    if (symbol != 0) {
      scope.insert_or_assign(symbol,
                             ConstantValue{ConstantInteger{
                                 .magnitude = found->second.value,
                                 .domain = CheckedIntegerDomain{.width = 64}}});
    }
  }
}

auto SemanticVisitor::Impl::evaluateConstexprConstruction(
    const Expr *source, const ResolvedConstructionInfo &resolved,
    const ExprList &explicitArguments, const Token &callSite,
    ConstexprInterpreter &context, const Expr *contextualArgument)
    -> ConstexprEvaluation {
  // One nested constexpr call level (with any staged analysis it needs) per
  // entry; CompileLimits::constexprDepth bounds it, not the host stack.
  if (nativeStackNearlyExhausted())
    return onFreshNativeStack([&] {
      return evaluateConstexprConstruction(source, resolved, explicitArguments,
                                           callSite, context,
                                           contextualArgument);
    });
  if (resolved.directInitialization) {
    if (explicitArguments.size() != 1)
      return constexprFailure(callSite,
                              ConstantEvaluationFailure::InvalidOperands);
    // No execution rule is added here: the already-supported producer (which
    // may stage verified MIR) alone determines the value and consumes budget.
    return evaluateConstexprExpression(explicitArguments.front(), context);
  }
  const ConstructorDecl *declaration = resolved.declaration;
  if (resolved.generatedDefault) {
    auto concrete = resolved;
    concrete.constructedType = constexprType(resolved.constructedType, context);
    if (!explicitArguments.empty() ||
        !isSupportedConstexprType(concrete.constructedType))
      return constexprFailure(callSite,
                              ConstantEvaluationFailure::UnsupportedType);
    if (auto staged = executeStagedConstexpr(
            concrete, {}, classSubstitution(concrete.constructedType), {},
            callSite, context))
      return *staged
                 ? (source ? constexprSuccess(*source, *staged->value, context)
                           : ConstexprEvaluation{.value = *staged->value,
                                                 .location = callSite})
                 : std::move(*staged);
    return constexprFailure(callSite,
                            ConstantEvaluationFailure::UnsupportedExpression,
                            "Generated constant construction requires an "
                            "available verified MIR field schedule.");
  }
  if (!resolved.designatedArguments.empty())
    return evaluateConstexprDesignated(source, resolved, callSite, context);
  noteConstexprAvailabilityObserved();
  if (declaration == nullptr || !declaration->isConstexpr() ||
      !constexprConstructorsAnalyzed.contains(declaration)) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The selected constructor is not an available constexpr "
        "constructor.");
  }
  if (context.callDepth >= compileLimits.constexprDepth) {
    recordLimitExhaustion(context, &CompileLimits::constexprDepth);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::ResourceLimit,
        "The constexpr call depth exceeded the compiler limit of " +
            std::to_string(compileLimits.constexprDepth) + ".");
  }

  const SemanticType constructedType =
      constexprType(resolved.constructedType, context);
  if (!isSupportedConstexprType(constructedType) ||
      constructedType.kind != SemanticType::Class) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedType,
        "The selected constexpr constructor does not produce a supported "
        "structural aggregate.");
  }
  const ClassInfo *owner = classInfo(constructedType);
  const ConstructorInfo *constructor =
      semanticModel.findConstructor(*declaration);
  if (owner == nullptr || constructor == nullptr ||
      constructor->kind != ConstructorKind::Ordinary) {
    return constexprFailure(callSite,
                            ConstantEvaluationFailure::UnsupportedType);
  }

  std::vector<const Expr *> argumentExpressions;
  argumentExpressions.reserve(resolved.parameterTypes.size());
  if (contextualArgument)
    argumentExpressions.push_back(contextualArgument);
  for (const ExprPtr &argument : explicitArguments) {
    argumentExpressions.push_back(argument.get());
  }
  argumentExpressions.insert(argumentExpressions.end(),
                             resolved.defaultArguments.begin(),
                             resolved.defaultArguments.end());
  if (argumentExpressions.size() != resolved.parameterTypes.size()) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The resolved constexpr constructor has an invalid argument "
        "count.");
  }
  std::vector<ConstantValue> arguments;
  arguments.reserve(argumentExpressions.size());
  for (std::size_t index = 0; index < argumentExpressions.size(); ++index) {
    if (argumentExpressions[index] == nullptr) {
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "The resolved constexpr constructor has a missing default "
          "argument.");
    }
    ConstexprEvaluation argument =
        index < argumentExpressions.size() - resolved.defaultArguments.size()
            ? evaluateConstexprExpression(*argumentExpressions[index], context)
            : evaluateConstexprDefaultArgument(*argumentExpressions[index],
                                               callSite, context);
    if (!argument) {
      return argument;
    }
    const SemanticType parameterType =
        constexprType(resolved.parameterTypes[index], context);
    ConstantEvaluation converted = convertConstantToType(
        *argument.value, parameterType.kind == SemanticType::Reference
                             ? parameterType.arguments[0]
                             : parameterType);
    if (!converted) {
      return constexprFailure(expressionToken(*argumentExpressions[index]),
                              converted.failure);
    }
    arguments.push_back(*converted.value);
  }

  GenericSubstitution substitution = classSubstitution(constructedType);
  std::size_t typeIndex = 0;
  std::size_t valueIndex = 0;
  for (const GenericParameterInfo &parameter : constructor->genericParameters) {
    if (parameter.value) {
      if (valueIndex < resolved.valueArguments.size()) {
        substitution.values.insert_or_assign(
            parameter.id,
            constexprValue(resolved.valueArguments[valueIndex++], context));
      }
    } else if (typeIndex < resolved.typeArguments.size()) {
      substitution.types.insert_or_assign(
          parameter.id,
          constexprType(resolved.typeArguments[typeIndex++], context));
    }
  }

  ResolvedConstructionInfo concrete = resolved;
  concrete.constructedType = constructedType;
  for (auto &type : concrete.typeArguments)
    type = constexprType(type, context);
  for (auto &value : concrete.valueArguments)
    value = constexprValue(value, context);
  for (auto &type : concrete.parameterTypes)
    type = constexprType(type, context);
  const bool referenceInputs =
      std::any_of(concrete.parameterTypes.begin(),
                  concrete.parameterTypes.end(), [](const SemanticType &type) {
                    return type.kind == SemanticType::Reference;
                  });
  if (context.callDepth != 0 &&
      std::any_of(concrete.parameterTypes.begin(),
                  concrete.parameterTypes.end(), [](const SemanticType &type) {
                    return type.kind == SemanticType::Reference &&
                           type.referenceAccess == AccessMode::Mutable;
                  }))
    return constexprFailure(callSite,
                            ConstantEvaluationFailure::UnsupportedExpression,
                            "Mutable constructor arguments require their "
                            "enclosing body to execute as verified MIR.");
  if (auto staged = executeStagedConstexpr(concrete, arguments, substitution,
                                           {}, callSite, context)) {
    return *staged
               ? (source ? constexprSuccess(*source, *staged->value, context)
                         : ConstexprEvaluation{.value = *staged->value,
                                               .location = callSite})
               : std::move(*staged);
  }
  if (context.requireMir || declaration->isConsteval())
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Immediate constructor evaluation requires an available verified MIR "
        "body and a supported compile-time call closure.");
  if (referenceInputs)
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Constexpr constructor references require verified MIR execution.");
  // The rest reads what the check of the written body records.
  if (requestSession.bodyContext && leavesLifecycleBody(*declaration)) {
    requestSession.bodyContext->needConstructor(*declaration);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The body of the selected constructor is not available yet.");
  }

  const std::size_t enclosingScopeCount = context.scopes.size();
  const std::size_t enclosingSubstitutionCount = context.substitutions.size();
  const std::size_t enclosingReceiverCount = context.receivers.size();
  context.scopes.emplace_back();
  context.substitutions.push_back(substitution);
  ++context.callDepth;
  const FunctionDecl *const enclosingFunction = context.executingFunction;
  const ConstructorDecl *const enclosingConstructor =
      context.executingConstructor;
  context.executingFunction = nullptr;
  context.executingConstructor = declaration;
  const auto restore = [&]() {
    --context.callDepth;
    context.executingFunction = enclosingFunction;
    context.executingConstructor = enclosingConstructor;
    context.scopes.resize(enclosingScopeCount);
    context.substitutions.resize(enclosingSubstitutionCount);
    context.receivers.resize(enclosingReceiverCount);
  };

  seedConstexprValueParameters(owner->genericParameters, substitution,
                               context.scopes.back());
  seedConstexprValueParameters(constructor->genericParameters, substitution,
                               context.scopes.back());
  for (std::size_t index = 0; index < declaration->parameters().size();
       ++index) {
    const BindingInfo *binding =
        semanticModel.findBinding(declaration->parameters()[index]);
    if (binding == nullptr || binding->symbol == 0 ||
        index >= arguments.size()) {
      restore();
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "The constexpr evaluator could not resolve a constructor "
          "parameter.");
    }
    context.scopes.back().insert_or_assign(binding->symbol, arguments[index]);
  }

  ConstantAggregate aggregate{
      .kind = ConstantAggregateKind::Object,
      .identity = constructedType.classId,
      .exactType = std::make_shared<const SemanticType>(constructedType)};
  aggregate.fields.reserve(owner->fields.size());
  const GenericSubstitution classArguments = classSubstitution(constructedType);
  for (const FieldInfo &field : owner->fields) {
    if (field.declaration == nullptr) {
      restore();
      return constexprFailure(callSite,
                              ConstantEvaluationFailure::UnsupportedType);
    }
    const auto member = owner->members.find(field.declaration->name().lexeme);
    const BindingInfo *binding = semanticModel.findBinding(*field.declaration);
    if (member == owner->members.end() || binding == nullptr ||
        binding->symbol == 0) {
      restore();
      return constexprFailure(
          field.declaration->name(),
          ConstantEvaluationFailure::UnsupportedExpression,
          "The constexpr evaluator could not resolve a structural field.");
    }
    const SemanticType fieldType =
        substituteType(member->second.symbol.type, classArguments);
    const Expr *initializerExpression = nullptr;
    for (const ConstructorInitializer &initializer :
         declaration->initializers()) {
      const ResolvedConstructorInitializerInfo *initializerInfo =
          semanticModel.findConstructorInitializer(initializer);
      if (initializerInfo != nullptr &&
          initializerInfo->kind == ConstructorInitializerTargetKind::Field &&
          initializerInfo->field == binding->symbol &&
          initializer.arguments.size() == 1) {
        initializerExpression = initializer.arguments.front().get();
        break;
      }
    }
    if (initializerExpression == nullptr) {
      initializerExpression = field.declaration->initializer().get();
    }
    if (initializerExpression == nullptr) {
      restore();
      return constexprFailure(
          field.declaration->name(),
          ConstantEvaluationFailure::UnsupportedExpression,
          "Every field of a constexpr aggregate must be initialized.");
    }
    ConstexprEvaluation initializer =
        evaluateConstexprExpression(*initializerExpression, context);
    if (!initializer) {
      restore();
      return initializer;
    }
    ConstantEvaluation converted =
        convertConstantToType(*initializer.value, fieldType);
    if (!converted) {
      restore();
      return constexprFailure(expressionToken(*initializerExpression),
                              converted.failure);
    }
    aggregate.fields.push_back(
        {.symbol = binding->symbol, .value = *converted.value});
  }

  ConstantValue object = makeConstantAggregate(std::move(aggregate));
  context.receivers.push_back(object);
  ConstexprStatementEvaluation execution =
      executeConstexprStatements(declaration->body()->statements(), context);
  restore();
  if (execution.control == ConstexprControlFlow::Failure) {
    return std::move(execution.failure);
  }
  if (execution.control != ConstexprControlFlow::Next) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "A constexpr constructor body cannot transfer control outside the "
        "constructor.");
  }
  return source
             ? constexprSuccess(*source, std::move(object), context)
             : constexprFailure(
                   callSite, ConstantEvaluationFailure::UnsupportedExpression,
                   "A statement-owned immediate constructor requires MIR "
                   "execution.");
}

// Designated construction stores one selected input in each field. Its
// generated constructor runs no other code, so the object is built directly.
auto SemanticVisitor::Impl::evaluateConstexprDesignated(
    const Expr *source, const ResolvedConstructionInfo &resolved,
    const Token &callSite, ConstexprInterpreter &context)
    -> ConstexprEvaluation {
  const auto *initializer =
      source ? exprAs<DirectInitializer>(source) : nullptr;
  const SemanticType type = constexprType(resolved.constructedType, context);
  const ClassInfo *owner =
      type.kind == SemanticType::Class ? classInfo(type) : nullptr;
  const auto &inputs = resolved.designatedArguments;
  if (owner != nullptr && owner->storedReference) {
    // A reference field keeps its referent's identity, not a copied value.
    context.expressionNeedsMir = true;
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Binding a reference field needs verified constexpr execution.");
  }
  if (initializer == nullptr || owner == nullptr ||
      !isSupportedConstexprType(type) || inputs.size() != owner->fields.size())
    return constexprFailure(callSite,
                            ConstantEvaluationFailure::UnsupportedType,
                            "Designated construction does not produce a "
                            "supported structural aggregate.");

  ConstantAggregate aggregate{.kind = ConstantAggregateKind::Object,
                              .identity = type.classId,
                              .exactType =
                                  std::make_shared<const SemanticType>(type)};
  aggregate.fields.resize(inputs.size());
  const GenericSubstitution substitution = classSubstitution(type);
  // Written inputs run in source order; an empty order is declaration order.
  const auto order = resolved.designatedEvaluationOrder(*initializer);
  for (std::size_t step = 0; step < inputs.size(); ++step) {
    const std::size_t index = order.empty() ? step : order[step];
    const VariableDecl *field = owner->fields[index].declaration;
    const BindingInfo *binding =
        field ? semanticModel.findBinding(*field) : nullptr;
    if (inputs[index] == nullptr || binding == nullptr || binding->symbol == 0)
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "Designated construction is not available for a constant until the "
          "struct's definition is complete.");
    const bool declarationDefault = inputs[index] == field->initializer().get();
    if (declarationDefault && !owner->genericParameters.empty()) {
      // An omitted field's default is analyzed once for the open struct. Its
      // facts for these arguments exist only in the lowered instance.
      context.expressionNeedsMir = true;
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "A generic field default needs verified constexpr execution.");
    }
    // Written inputs nest only as deep as the source. A default can construct
    // its own struct again, so entering one counts as a call.
    if (declarationDefault &&
        context.callDepth >= compileLimits.constexprDepth) {
      recordLimitExhaustion(context, &CompileLimits::constexprDepth);
      return constexprFailure(
          callSite, ConstantEvaluationFailure::ResourceLimit,
          "The constexpr call depth exceeded the compiler limit of " +
              std::to_string(compileLimits.constexprDepth) + ".");
    }
    context.callDepth += declarationDefault ? 1 : 0;
    ConstexprEvaluation value =
        evaluateConstexprExpression(*inputs[index], context);
    context.callDepth -= declarationDefault ? 1 : 0;
    if (!value)
      return value;
    const auto &member = owner->members.at(field->name().lexeme);
    ConstantEvaluation converted = convertConstantToType(
        *value.value, substituteType(member.symbol.type, substitution));
    if (!converted)
      return constexprFailure(expressionToken(*inputs[index]),
                              converted.failure);
    aggregate.fields[index] = {.symbol = binding->symbol,
                               .value = *converted.value};
  }
  return constexprSuccess(
      *source, ConstantValue{makeConstantAggregate(std::move(aggregate))},
      context);
}

auto SemanticVisitor::Impl::evaluateConstexprExpression(
    const ExprPtr &expression, ConstexprInterpreter &context)
    -> ConstexprEvaluation {
  if (!expression) {
    return constexprFailure({},
                            ConstantEvaluationFailure::UnsupportedExpression);
  }
  return evaluateConstexprExpression(*expression, context);
}

auto SemanticVisitor::Impl::chargeConstexprStep(
    ConstexprInterpreter &context) const -> bool {
  if (context.work->steps++ < compileLimits.constexprSteps)
    return true;
  recordLimitExhaustion(context, &CompileLimits::constexprSteps);
  return false;
}

auto SemanticVisitor::Impl::recordLimitExhaustion(
    ConstexprInterpreter &context, std::size_t CompileLimits::*limit,
    std::string_view function) const -> void {
  std::string executing(function);
  if (executing.empty() && context.executingFunction != nullptr) {
    const FunctionInfo *info =
        semanticModel.findFunction(*context.executingFunction);
    executing = info != nullptr ? info->qualifiedName
                                : context.executingFunction->name().lexeme;
  } else if (executing.empty() && context.executingConstructor != nullptr) {
    executing = context.executingConstructor->name().lexeme;
  }
  context.work->exhaustion = ConstexprWorkBudget::Exhaustion{
      .limit = limit, .function = std::move(executing)};
}

auto SemanticVisitor::Impl::describeLimitExhaustion(
    ConstexprEvaluation &failure, const ConstexprInterpreter &context) const
    -> void {
  if (failure.failure != ConstantEvaluationFailure::ResourceLimit ||
      !context.work->exhaustion || !context.work->exhaustion->limit)
    return;
  const auto &exhaustion = *context.work->exhaustion;
  const CompileLimitInfo &limit = compileLimitInfo(exhaustion.limit);
  const std::size_t value = compileLimits.*exhaustion.limit;
  const std::string executing =
      exhaustion.function.empty()
          ? std::string()
          : " while executing '" + exhaustion.function + "'";
  if (exhaustion.limit == &CompileLimits::constexprSteps)
    failure.detail = "The request used all " + std::to_string(value) +
                     " steps of its constant-evaluation execution-step "
                     "limit" +
                     executing + ".";
  else if (exhaustion.limit == &CompileLimits::constexprDepth)
    failure.detail = "The constexpr call depth exceeded the request's limit "
                     "of " +
                     std::to_string(value) + " nested calls" + executing + ".";
  else
    failure.detail = "The request exceeded its '" + std::string(limit.key) +
                     "' limit of " + std::to_string(value) + executing + ".";
  failure.limitHint = compileLimitHint(limit, value);
}

auto SemanticVisitor::Impl::evaluateConstexprExpression(
    const Expr &source, ConstexprInterpreter &context) -> ConstexprEvaluation {
  const ConstantSiteScope site(*this, source);
  const bool outermost = context.expressionRoot == nullptr;
  if (outermost)
    context.expressionRoot = &source;
  ConstexprEvaluation result = evaluateConstexprNode(source, context);
  if (outermost) {
    context.expressionRoot = nullptr;
    const auto refused = std::exchange(context.refused, {});
    if (std::exchange(context.expressionNeedsMir, false) && !result) {
      // Intermediate borrowed carriers may exist only within one verified
      // execution. Staging the consumer together with its producer keeps
      // their loans and backing locations in the same evaluator.
      if (auto staged = executeStagedConstexpr(
              static_cast<const FunctionDecl *>(nullptr), {}, {}, {},
              expressionToken(source), context, &source))
        result = *staged ? constexprSuccess(source, std::move(*staged->value),
                                            context)
                         : std::move(*staged);
    }
    if (!result)
      for (const auto &one : refused)
        noteConstantRefusal(one);
  }
  if (result.failure == ConstantEvaluationFailure::ResourceLimit)
    describeLimitExhaustion(result, context);
  return result;
}

auto SemanticVisitor::Impl::evaluateConstexprNode(const Expr &source,
                                                  ConstexprInterpreter &context)
    -> ConstexprEvaluation {
  if (!chargeConstexprStep(context)) {
    return constexprFailure(expressionToken(source),
                            ConstantEvaluationFailure::ResourceLimit);
  }

  if (&source != context.immediateRoot)
    if (const auto *immediate = semanticModel.findImmediateInvocation(source))
      return {.value = immediate->value};

  // Generated expressions use the same constant rules as their handwritten
  // form. The procedural body has already executed through verified MIR.
  if (const auto *alias = semanticModel.findExpressionAlias(source);
      alias && !semanticModel.findExpressionAliasPrelude(source))
    return evaluateConstexprExpression(*alias, context);

  const SemanticType sourceType =
      constexprType(semanticModel.typeOf(source), context);
  if (const ResolvedOperatorInfo *operation =
          semanticModel.findOperator(source)) {
    // Selection belongs to ordinary semantics. Normalize only the source
    // operands; the same call boundary and verified MIR execute the body.
    const Expr *receiver = nullptr;
    std::vector<const Expr *> arguments;
    if (const ExprPtr *converted =
            explicitConversionReceiver(source, *operation)) {
      receiver = converted->get();
    } else if (const auto *binary = exprAs<Binary>(&source)) {
      receiver = binary->left().get();
      arguments.push_back(binary->right().get());
    } else if (const auto *unary = exprAs<Unary>(&source)) {
      receiver = unary->right().get();
    } else if (const auto *index = exprAs<Index>(&source)) {
      receiver = index->object().get();
      arguments.push_back(index->index().get());
    } else if (const auto *call = exprAs<Call>(&source)) {
      receiver = call->callee().get();
      for (const ExprPtr &argument : call->arguments()) {
        arguments.push_back(argument.get());
      }
      if (const ResolvedCallInfo *resolved = semanticModel.findCall(*call)) {
        return evaluateConstexprCall(source, *resolved, receiver, arguments,
                                     call->paren(), context);
      }
    }
    if (receiver == nullptr) {
      return constexprFailure(expressionToken(source),
                              ConstantEvaluationFailure::UnsupportedExpression,
                              "Compile-time operators require a supported "
                              "receiver call.");
    }
    // Forwarded operators receive the left operand as their first argument.
    if (operation->operandArguments) {
      arguments.insert(arguments.begin(), receiver);
      receiver = nullptr;
    }
    const ResolvedCallInfo call{.function = operation->function,
                                .declaration = operation->declaration,
                                .returnType = operation->returnType,
                                .parameterTypes = operation->parameterTypes,
                                .typeArguments = operation->typeArguments,
                                .dispatch = operation->dispatch,
                                .dispatchOwner = operation->dispatchOwner,
                                .receiverMode = operation->receiverMode};
    return evaluateConstexprCall(source, call, receiver, arguments,
                                 expressionToken(source), context);
  }
  if (semanticModel.isContextualIntegerOperand(source)) {
    // A signed literal is one contextual operand, not a negation in the
    // target domain: +128 is not an int8_t, but -128 is. Preserve the
    // declaration's checked literal meaning instead of evaluating that
    // unrepresentable positive intermediate.
    const auto value = integerConstant(&source);
    const auto domain = constantIntegerDomain(sourceType);
    if (value && domain) {
      const CheckedIntegerValue integer{.negative = value->negative,
                                        .magnitude = value->magnitude};
      if (!checkedIntegerFits(integer, *domain)) {
        return constexprFailure(expressionToken(source),
                                ConstantEvaluationFailure::IntegerOverflow);
      }
      return constexprSuccess(source, makeConstantInteger(integer, *domain),
                              context);
    }
  }
  if (exprAs<ConceptTest>(&source) != nullptr ||
      exprAs<LayoutQuery>(&source) != nullptr ||
      exprAs<MemberRequirement>(&source) != nullptr) {
    if (const std::optional<ConstantValue> value =
            semanticModel.findConstant(source)) {
      return constexprSuccess(source, *value, context);
    }
    ConstexprEvaluation failure = constexprFailure(
        expressionToken(source), ConstantEvaluationFailure::UnsupportedType);
    if (const auto *test = exprAs<ConceptTest>(&source)) {
      failure.genericDependency = std::any_of(
          test->application().arguments.begin(),
          test->application().arguments.end(), [&](const TypeRef &type) {
            return containsOpenTypeParameter(
                constexprType(typeOf(type), context));
          });
    } else if (const auto *query = exprAs<LayoutQuery>(&source)) {
      const auto layout =
          evaluateLayout(constexprType(typeOf(query->type()), context));
      failure.genericDependency =
          layout.error == LayoutEvaluationError::SymbolicType ||
          layout.error == LayoutEvaluationError::SymbolicExtent;
    } else if (const auto *requirement = exprAs<MemberRequirement>(&source)) {
      std::vector<const TypeRef *> types;
      for (const auto &parameter : requirement->parameters())
        types.push_back(&parameter);
      const auto result = requirement->resultArgumentType();
      types.push_back(&result);
      if (requirement->isExpressionRequirement()) {
        collectRequirementTypeArguments(requirement->expression().get(), types);
        collectIterationRequirementTypeArguments(*requirement, types);
      } else {
        types.push_back(&requirement->receiver());
      }
      failure.genericDependency =
          std::any_of(types.begin(), types.end(), [&](const TypeRef *type) {
            return containsOpenTypeParameter(
                constexprType(typeOf(*type), context));
          });
    }
    return failure;
  }
  if (const auto *literal = exprAs<LiteralExpr>(&source)) {
    const ConstantEvaluation evaluated = evaluateConstantLiteral(
        literal->value(), constantIntegerDomain(sourceType));
    return evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : constexprFailure(literal->token(), evaluated.failure);
  }
  if (const auto *grouping = exprAs<Grouping>(&source)) {
    ConstexprEvaluation evaluated =
        evaluateConstexprExpression(grouping->expression(), context);
    return evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : evaluated;
  }
  if (const auto *qualified = exprAs<QualifiedName>(&source)) {
    if (const ResolvedEnumeratorInfo *enumerator =
            semanticModel.findEnumerator(*qualified)) {
      if (sourceType.kind != SemanticType::Enum || sourceType.enumId == 0 ||
          sourceType.enumId != enumerator->owner) {
        return constexprFailure(
            expressionToken(source), ConstantEvaluationFailure::UnsupportedType,
            "A constexpr enumerator lost its exact scoped-enum identity.");
      }
      const EnumTypeInfo *owner = semanticModel.findEnumType(enumerator->owner);
      if (owner != nullptr && owner->payload) {
        // A payload enum's case without fields, as for a constructed case:
        // stage the whole request on verified MIR.
        context.expressionNeedsMir = true;
        return constexprFailure(
            expressionToken(source), ConstantEvaluationFailure::UnsupportedType,
            "Payload enumerators need verified constexpr execution.");
      }
      if (owner == nullptr) {
        return constexprFailure(
            expressionToken(source), ConstantEvaluationFailure::UnsupportedType,
            "A constexpr enumerator lost its enum declaration.");
      }
      const std::optional<CheckedIntegerDomain> domain =
          constantIntegerDomain(owner->underlyingType);
      if (!domain) {
        return constexprFailure(expressionToken(source),
                                ConstantEvaluationFailure::UnsupportedType);
      }
      return constexprSuccess(
          source,
          ConstantValue{ConstantEnum{
              .enumId = enumerator->owner,
              .value = ConstantInteger{.negative = enumerator->value.negative,
                                       .magnitude = enumerator->value.magnitude,
                                       .domain = *domain}}},
          context);
    }
  }
  if (exprAs<Variable>(&source) != nullptr ||
      exprAs<QualifiedName>(&source) != nullptr) {
    const SymbolId symbol = semanticModel.findResolvedSymbol(source);
    if (const ConstexprLocalValue *local =
            findConstexprLocal(context, symbol)) {
      if (*local) {
        return constexprSuccess(source, **local, context);
      }
      return constexprFailure(
          expressionToken(source),
          ConstantEvaluationFailure::NonConstantReference,
          "A constexpr function read an uninitialized local binding.");
    }
    if (const std::optional<ConstantValue> value =
            semanticModel.findConstant(source)) {
      return constexprSuccess(source, *value, context);
    }
    ConstexprEvaluation failure =
        constexprFailure(expressionToken(source),
                         ConstantEvaluationFailure::NonConstantReference);
    if (const auto *variable = exprAs<Variable>(&source);
        variable && resolve(variable->name()) == nullptr)
      if (const auto parameter = resolveValueParameter(variable->name()))
        failure.genericDependency = constexprValue(*parameter, context).kind ==
                                    CompileTimeValue::Parameter;
    return failure;
  }
  if (exprAs<This>(&source) != nullptr) {
    if (context.receivers.empty()) {
      return constexprFailure(
          expressionToken(source),
          ConstantEvaluationFailure::NonConstantReference,
          "'this' is not available outside a constexpr aggregate call.");
    }
    return constexprSuccess(source, context.receivers.back(), context);
  }
  if (const auto *member = exprAs<Get>(&source)) {
    ConstexprEvaluation object =
        evaluateConstexprExpression(member->object(), context);
    if (!object) {
      return object;
    }
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&*object.value);
    if (aggregate == nullptr || aggregate->value == nullptr ||
        aggregate->value->kind != ConstantAggregateKind::Object) {
      return constexprFailure(
          member->name(), ConstantEvaluationFailure::UnsupportedType,
          "Constexpr member access requires a structural aggregate value.");
    }
    const SymbolId field = semanticModel.findResolvedSymbol(source);
    const auto found = std::find_if(
        aggregate->value->fields.begin(), aggregate->value->fields.end(),
        [field](const ConstantAggregateField &candidate) {
          return candidate.symbol == field;
        });
    if (field == 0 || found == aggregate->value->fields.end()) {
      return constexprFailure(
          member->name(), ConstantEvaluationFailure::UnsupportedExpression,
          "The selected member is not a constexpr structural field.");
    }
    if (const auto *stored = std::get_if<ConstantAggregateValue>(&found->value);
        stored && stored->value && stored->value->staticAddress &&
        stored->value->exactType->kind == SemanticType::Reference) {
      context.expressionNeedsMir = true;
      return constexprFailure(
          member->name(), ConstantEvaluationFailure::UnsupportedExpression,
          "Reading a constexpr reference requires verified MIR execution.");
    }
    return constexprSuccess(source, found->value, context);
  }
  if (const auto *indexExpression = exprAs<Index>(&source)) {
    ConstexprEvaluation object =
        evaluateConstexprExpression(indexExpression->object(), context);
    if (!object) {
      return object;
    }
    ConstexprEvaluation index =
        evaluateConstexprExpression(indexExpression->index(), context);
    if (!index) {
      return index;
    }
    if (constexprType(semanticModel.typeOf(*indexExpression->object()),
                      context) == SemanticType::StringView) {
      const ConstantEvaluation evaluated =
          evaluateConstantTextIndex(*object.value, *index.value);
      if (evaluated) {
        return constexprSuccess(source, *evaluated.value, context);
      }
      const auto *bytes = constantText(*object.value);
      return constexprFailure(
          expressionToken(indexExpression->index()), evaluated.failure,
          bytes == nullptr
              ? "Constexpr string-view inspection requires constant text."
              : "Constexpr string-view index is outside the valid range [0, " +
                    std::to_string(bytes->size()) + ").");
    }
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&*object.value);
    const std::optional<std::uint64_t> offset =
        constantUnsignedMagnitude(*index.value);
    if (aggregate == nullptr || aggregate->value == nullptr ||
        aggregate->value->kind != ConstantAggregateKind::Array || !offset) {
      return constexprFailure(
          indexExpression->bracket(),
          ConstantEvaluationFailure::InvalidOperands,
          "Constexpr indexing requires a fixed array and a non-negative "
          "integer index.");
    }
    if (*offset >= aggregate->value->elementCount()) {
      return constexprFailure(
          indexExpression->bracket(),
          ConstantEvaluationFailure::InvalidOperands,
          "Constexpr fixed-array index " + std::to_string(*offset) +
              " is outside the bound " +
              std::to_string(aggregate->value->elementCount()) + ".");
    }
    return constexprSuccess(source, aggregate->value->elementAt(*offset),
                            context);
  }
  if (const auto *assignment = exprAs<Assign>(&source)) {
    ConstexprLocalValue *target = findMutableConstexprLocal(
        context, semanticModel.findResolvedSymbol(source));
    if (target == nullptr) {
      return constexprFailure(
          assignment->name(), ConstantEvaluationFailure::NonConstantReference,
          "A constexpr function can only assign to its local bindings and "
          "parameters.");
    }
    ConstexprEvaluation value =
        evaluateConstexprExpression(assignment->value(), context);
    if (!value) {
      return value;
    }

    ConstantEvaluation evaluated;
    if (assignment->oper().kind == TokenKind::EQUAL) {
      evaluated = convertConstantToType(*value.value, sourceType);
    } else {
      if (!*target) {
        return constexprFailure(
            assignment->oper(), ConstantEvaluationFailure::NonConstantReference,
            "A compound assignment reads an uninitialized local binding.");
      }
      const std::optional<TokenKind> operation =
          constexprCompoundOperator(assignment->oper().kind);
      evaluated =
          operation ? evaluateConstantBinary(*operation, **target, *value.value,
                                             constantIntegerDomain(sourceType),
                                             semanticFloatFormat(sourceType))
                    : ConstantEvaluation{
                          .failure =
                              ConstantEvaluationFailure::UnsupportedExpression};
      if (evaluated) {
        evaluated = convertConstantToType(*evaluated.value, sourceType);
      }
    }
    if (!evaluated) {
      return constexprFailure(assignment->oper(), evaluated.failure);
    }
    *target = *evaluated.value;
    return constexprSuccess(source, **target, context);
  }
  if (const auto *unary = exprAs<Unary>(&source)) {
    if (unary->oper().kind == TokenKind::PLUS_PLUS ||
        unary->oper().kind == TokenKind::MINUS_MINUS) {
      return evaluateConstexprMutation(source, unary->right(), unary->oper(),
                                       false, context);
    }
    ConstexprEvaluation operand =
        evaluateConstexprExpression(unary->right(), context);
    if (!operand) {
      return operand;
    }
    const ConstantEvaluation evaluated = evaluateConstantUnary(
        unary->oper().kind, *operand.value, constantIntegerDomain(sourceType));
    return evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : constexprFailure(unary->oper(), evaluated.failure);
  }
  if (const auto *postfix = exprAs<Postfix>(&source)) {
    return evaluateConstexprMutation(source, postfix->expression(),
                                     postfix->oper(), true, context);
  }
  if (const auto *binary = exprAs<Binary>(&source)) {
    ConstexprEvaluation left =
        evaluateConstexprExpression(binary->left(), context);
    if (!left) {
      return left;
    }
    ConstexprEvaluation right =
        evaluateConstexprExpression(binary->right(), context);
    if (!right) {
      return right;
    }
    const ConstantEvaluation evaluated = evaluateConstantBinary(
        binary->oper().kind, *left.value, *right.value,
        constantIntegerDomain(sourceType), semanticFloatFormat(sourceType));
    return evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : constexprFailure(binary->oper(), evaluated.failure);
  }
  if (const auto *logical = exprAs<Logical>(&source)) {
    ConstexprEvaluation left =
        evaluateConstexprExpression(logical->left(), context);
    if (!left) {
      return left;
    }
    const bool *leftBoolean = std::get_if<bool>(&*left.value);
    if (leftBoolean == nullptr) {
      return constexprFailure(logical->oper(),
                              ConstantEvaluationFailure::InvalidOperands);
    }
    if ((logical->oper().kind == TokenKind::AND && !*leftBoolean) ||
        (logical->oper().kind == TokenKind::OR && *leftBoolean)) {
      return constexprSuccess(source, ConstantValue{*leftBoolean}, context);
    }
    ConstexprEvaluation right =
        evaluateConstexprExpression(logical->right(), context);
    if (!right) {
      return right;
    }
    const ConstantEvaluation evaluated = evaluateConstantLogical(
        logical->oper().kind, *left.value, *right.value);
    return evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : constexprFailure(logical->oper(), evaluated.failure);
  }
  if (const auto *conditional = exprAs<ConditionalExpr>(&source)) {
    ConstexprEvaluation condition =
        evaluateConstexprExpression(conditional->condition(), context);
    if (!condition) {
      return condition;
    }
    const bool *selected = std::get_if<bool>(&*condition.value);
    if (selected == nullptr) {
      return constexprFailure(conditional->question(),
                              ConstantEvaluationFailure::InvalidOperands);
    }
    ConstexprEvaluation result =
        evaluateConstexprExpression(*selected ? conditional->thenExpression()
                                              : conditional->elseExpression(),
                                    context);
    return result ? constexprSuccess(source, *result.value, context) : result;
  }
  if (const auto *conversion = exprAs<Conversion>(&source)) {
    ConstexprEvaluation operand =
        evaluateConstexprExpression(conversion->value(), context);
    if (!operand) {
      return operand;
    }
    const ConstantEvaluation evaluated =
        convertConstantToType(*operand.value, sourceType);
    return evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : constexprFailure(conversion->paren(), evaluated.failure);
  }
  if (const auto *array = exprAs<ArrayInitializer>(&source)) {
    if (sourceType.kind != SemanticType::Array ||
        sourceType.arguments.size() != 1 ||
        sourceType.arrayLengthParameterId != 0) {
      return constexprFailure(
          array->brace(), ConstantEvaluationFailure::UnsupportedType,
          "Constexpr array initialization requires a concrete fixed-array "
          "type.");
    }
    ConstantAggregate aggregate{
        .kind = ConstantAggregateKind::Array,
        .exactType = std::make_shared<const SemanticType>(sourceType),
        .packedBytes = array->packedBytes()};
    if (aggregate.packedBytes) {
      if (!aggregate.packedBytesMatch(sourceType))
        return constexprFailure(array->brace(),
                                ConstantEvaluationFailure::InvalidOperands);
      return constexprSuccess(
          source, ConstantValue{makeConstantAggregate(std::move(aggregate))},
          context);
    }
    aggregate.elements.reserve(sourceType.arrayLength);
    if (array->elements().empty()) {
      for (std::uint64_t index = 0; index < sourceType.arrayLength; ++index) {
        ConstantEvaluation value =
            defaultConstexprValue(sourceType.arguments.front(), context);
        if (!value) {
          return constexprFailure(array->brace(), value.failure);
        }
        aggregate.elements.push_back(*value.value);
      }
    } else {
      if (array->elements().size() != sourceType.arrayLength) {
        return constexprFailure(
            array->brace(), ConstantEvaluationFailure::InvalidOperands,
            "The constexpr fixed-array element count differs from its "
            "declared bound.");
      }
      for (const ExprPtr &element : array->elements()) {
        ConstexprEvaluation value =
            evaluateConstexprExpression(element, context);
        if (!value) {
          return value;
        }
        ConstantEvaluation converted =
            convertConstantToType(*value.value, sourceType.arguments.front());
        if (!converted) {
          return constexprFailure(expressionToken(element), converted.failure);
        }
        aggregate.elements.push_back(*converted.value);
      }
    }
    return constexprSuccess(
        source, ConstantValue{makeConstantAggregate(std::move(aggregate))},
        context);
  }
  if (const auto *initializer = exprAs<DirectInitializer>(&source)) {
    if (const ResolvedConstructionInfo *construction =
            semanticModel.findConstruction(*initializer)) {
      return evaluateConstexprConstruction(&source, *construction,
                                           initializer->arguments(),
                                           initializer->brace(), context);
    }
    if (initializer->arguments().size() != 1) {
      return constexprFailure(initializer->brace(),
                              ConstantEvaluationFailure::UnsupportedExpression);
    }
    ConstexprEvaluation operand =
        evaluateConstexprExpression(initializer->arguments().front(), context);
    if (!operand) {
      return operand;
    }
    const ConstantEvaluation evaluated =
        convertConstantToType(*operand.value, sourceType);
    return evaluated
               ? constexprSuccess(source, *evaluated.value, context)
               : constexprFailure(initializer->brace(), evaluated.failure);
  }
  if (const auto *call = exprAs<Call>(&source)) {
    if (const ResolvedConstructionInfo *construction =
            semanticModel.findConstruction(*call)) {
      return evaluateConstexprConstruction(
          &source, *construction, call->arguments(), call->paren(), context);
    }
    const ResolvedCallInfo *resolved = semanticModel.findCall(*call);
    if (resolved == nullptr) {
      if (const EnumTypeInfo *owner =
              sourceType.kind == SemanticType::Enum
                  ? semanticModel.findEnumType(sourceType.enumId)
                  : nullptr;
          owner != nullptr && owner->payload) {
        // Payload enums execute in constant contexts only on verified MIR.
        // Stage the whole request there, so a binding or static_assert that
        // constructs one directly gets the value a constexpr function
        // returning it would.
        context.expressionNeedsMir = true;
        return constexprFailure(
            call->paren(), ConstantEvaluationFailure::UnsupportedExpression,
            "Constructing a payload enum needs verified constexpr execution.");
      }
      return constexprFailure(call->paren(),
                              ConstantEvaluationFailure::UnsupportedExpression);
    }
    if (resolved->intrinsic == IntrinsicKind::StringViewSize ||
        resolved->intrinsic == IntrinsicKind::StringViewEmpty) {
      const auto *member = exprAs<Get>(call->callee().get());
      if (member == nullptr || !call->arguments().empty() ||
          resolved->dispatchOwner != SemanticType::StringView) {
        return constexprFailure(call->paren(),
                                ConstantEvaluationFailure::InvalidOperands);
      }
      ConstexprEvaluation object =
          evaluateConstexprExpression(member->object(), context);
      if (!object) {
        return object;
      }
      const ConstantEvaluation evaluated =
          resolved->intrinsic == IntrinsicKind::StringViewSize
              ? evaluateConstantTextSize(*object.value)
              : evaluateConstantTextEmpty(*object.value);
      return evaluated ? constexprSuccess(source, *evaluated.value, context)
                       : constexprFailure(member->name(), evaluated.failure);
    }
    if ((resolved->intrinsic == IntrinsicKind::NumericAliasConversion ||
         resolved->intrinsic ==
             IntrinsicKind::NumericTypeParameterConversion) &&
        call->arguments().size() == 1) {
      ConstexprEvaluation operand =
          evaluateConstexprExpression(call->arguments().front(), context);
      if (!operand) {
        return operand;
      }
      const ConstantEvaluation evaluated = convertConstantToType(
          *operand.value, constexprType(resolved->returnType, context));
      return evaluated ? constexprSuccess(source, *evaluated.value, context)
                       : constexprFailure(call->paren(), evaluated.failure);
    }
    if (resolved->intrinsic ==
            IntrinsicKind::DefaultTypeParameterConstruction &&
        call->arguments().size() == 1) {
      ConstexprEvaluation operand =
          evaluateConstexprExpression(call->arguments().front(), context);
      if (!operand) {
        return operand;
      }
      const ConstantEvaluation evaluated = convertConstantToType(
          *operand.value, constexprType(resolved->returnType, context));
      return evaluated ? constexprSuccess(source, *evaluated.value, context)
                       : constexprFailure(call->paren(), evaluated.failure);
    }
    if (const std::optional<IntegerArithmeticIntrinsic> arithmetic =
            integerArithmeticIntrinsic(resolved->intrinsic)) {
      const bool overflowPredicate =
          arithmetic->mode == IntegerArithmeticMode::OverflowPredicate;
      const SemanticType valueType = resolved->parameterTypes.empty()
                                         ? SemanticType::Unknown
                                         : resolved->parameterTypes.front();
      const std::optional<CheckedIntegerDomain> domain =
          constantIntegerDomain(valueType);
      if (!domain || call->arguments().size() != 2 ||
          resolved->parameterTypes.size() != 2) {
        return constexprFailure(call->paren(),
                                ConstantEvaluationFailure::InvalidOperands);
      }

      std::array<CheckedIntegerValue, 2> operands;
      for (std::size_t index = 0; index < operands.size(); ++index) {
        ConstexprEvaluation argument =
            evaluateConstexprExpression(call->arguments()[index], context);
        if (!argument) {
          return argument;
        }
        const ConstantEvaluation converted = convertConstantToType(
            *argument.value, resolved->parameterTypes[index]);
        const auto *integer =
            converted ? std::get_if<ConstantInteger>(&*converted.value)
                      : nullptr;
        if (integer == nullptr || integer->domain != *domain) {
          return constexprFailure(
              expressionToken(call->arguments()[index]),
              converted ? ConstantEvaluationFailure::InvalidOperands
                        : converted.failure);
        }
        operands[index] = checkedIntegerValue(*integer);
      }

      if (overflowPredicate) {
        const std::optional<CheckedIntegerOutcome> evaluated =
            evaluateCheckedIntegerBinary(arithmetic->operation, operands[0],
                                         operands[1], *domain);
        if (!evaluated) {
          return constexprFailure(call->paren(),
                                  ConstantEvaluationFailure::InvalidOperands);
        }
        if (const auto *failure =
                std::get_if<CheckedIntegerFailure>(&*evaluated);
            failure && *failure != CheckedIntegerFailure::Overflow) {
          return constexprFailure(call->paren(),
                                  ConstantEvaluationFailure::InvalidOperands);
        }
        return constexprSuccess(
            source, std::holds_alternative<CheckedIntegerFailure>(*evaluated),
            context);
      }
      const std::optional<CheckedIntegerValue> evaluated =
          evaluateDefinedIntegerBinary(arithmetic->operation, operands[0],
                                       operands[1], *domain, arithmetic->mode);
      if (!evaluated) {
        return constexprFailure(call->paren(),
                                ConstantEvaluationFailure::InvalidOperands);
      }
      return constexprSuccess(
          source, ConstantValue{makeConstantInteger(*evaluated, *domain)},
          context);
    }

    const auto *member = exprAs<Get>(call->callee().get());
    const ResolvedCallArguments arguments(*call, resolved);
    std::vector<const Expr *> explicitArguments;
    explicitArguments.reserve(arguments.size());
    for (std::size_t index = 0; index < arguments.size(); ++index)
      explicitArguments.push_back(arguments[index].get());
    // A member call's evaluation site is its member name: that token names
    // the operation the user wrote and is where a library-internal constant
    // evaluation failure is reported.
    return evaluateConstexprCall(
        source, *resolved, member == nullptr ? nullptr : member->object().get(),
        explicitArguments, member == nullptr ? call->paren() : member->name(),
        context);
  }

  return constexprFailure(expressionToken(source),
                          ConstantEvaluationFailure::UnsupportedExpression);
}

// Written arguments nest only as deep as the source. A default can call its own
// function again before any body runs, so its nesting has a limit of its own.
auto SemanticVisitor::Impl::evaluateConstexprDefaultArgument(
    const Expr &argument, const Token &callSite, ConstexprInterpreter &context)
    -> ConstexprEvaluation {
  if (context.callDepth + context.defaultDepth >=
      compileLimits.constexprDepth) {
    recordLimitExhaustion(context, &CompileLimits::constexprDepth);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::ResourceLimit,
        "The constexpr call depth exceeded the compiler limit of " +
            std::to_string(compileLimits.constexprDepth) + ".");
  }
  ++context.defaultDepth;
  ConstexprEvaluation result = evaluateConstexprExpression(argument, context);
  --context.defaultDepth;
  return result;
}

auto SemanticVisitor::Impl::evaluateConstexprCall(
    const Expr &source, const ResolvedCallInfo &call,
    const Expr *receiverExpression,
    const std::vector<const Expr *> &explicitArguments, const Token &callSite,
    ConstexprInterpreter &context) -> ConstexprEvaluation {
  const ResolvedCallInfo *resolved = &call;
  if (const std::optional<ConstantValue> reflected =
          metaIntrinsicConstant(*resolved, context)) {
    return constexprSuccess(source, *reflected, context);
  }
  if ((resolved->intrinsic == IntrinsicKind::DefaultTypeParameterConstruction ||
       resolved->intrinsic == IntrinsicKind::ExactTypeParameterConstruction) &&
      explicitArguments.empty()) {
    // `T()` for a scalar: the zero value of the substituted type.
    const SemanticType type = constexprType(resolved->returnType, context);
    std::optional<ConstantValue> zero;
    switch (type.kind) {
    case SemanticType::Int8:
    case SemanticType::Int16:
    case SemanticType::Int32:
    case SemanticType::Int64:
    case SemanticType::UInt8:
    case SemanticType::UInt16:
    case SemanticType::UInt32:
    case SemanticType::UInt64: {
      const bool signedValue =
          type.kind == SemanticType::Int8 || type.kind == SemanticType::Int16 ||
          type.kind == SemanticType::Int32 || type.kind == SemanticType::Int64;
      const std::uint8_t width =
          type.kind == SemanticType::Int8 || type.kind == SemanticType::UInt8
              ? 8
          : type.kind == SemanticType::Int16 ||
                  type.kind == SemanticType::UInt16
              ? 16
          : type.kind == SemanticType::Int32 ||
                  type.kind == SemanticType::UInt32
              ? 32
              : 64;
      zero = ConstantValue{
          ConstantInteger{.magnitude = 0,
                          .domain = CheckedIntegerDomain{
                              .width = width, .signedValue = signedValue}}};
      break;
    }
    case SemanticType::Float:
      zero = ConstantValue{
          BinaryFloat{.bits = 0, .format = BinaryFloatFormat::Binary32}};
      break;
    case SemanticType::Double:
      zero = ConstantValue{
          BinaryFloat{.bits = 0, .format = BinaryFloatFormat::Binary64}};
      break;
    case SemanticType::Bool:
      zero = ConstantValue{false};
      break;
    case SemanticType::Char:
      zero = ConstantValue{CharacterLiteral{}};
      break;
    default:
      break;
    }
    if (zero) {
      return constexprSuccess(source, *zero, context);
    }
  }
  const FunctionInfo *functionInfo =
      semanticModel.findFunction(resolved->function);
  const FunctionDecl *declaration = functionInfo != nullptr
                                        ? functionInfo->bodyDeclaration()
                                        : resolved->declaration;
  if (declaration == nullptr || !declaration->isConstexpr()) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        declaration == nullptr
            ? "The argument contains a call without a constant-evaluable "
              "target."
            : "Call to non-constexpr function '" + declaration->name().lexeme +
                  "' cannot be evaluated during compilation.");
  }
  (void)requireBody(declaration);
  noteConstexprAvailabilityObserved();
  if (!constexprDefinitionsAnalyzed.contains(declaration) ||
      !declaredBeforeCurrent(declaration)) {
    noteOutOfOrder(declaration);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The constexpr definition of '" + declaration->name().lexeme +
            "' must be available before this constant-evaluated call.");
  }
  if (functionInfo == nullptr) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The constexpr call lost its canonical function identity.");
  }

  const SemanticType result = constexprType(resolved->returnType, context);
  if (context.expressionRoot && &source != context.expressionRoot &&
      !context.executingFunction && !context.executingConstructor &&
      result.kind == SemanticType::Class && containsBorrowedState(result) &&
      isSupportedConstexprType(constexprType(
          semanticModel.typeOf(*context.expressionRoot), context))) {
    context.expressionNeedsMir = true;
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedType,
        "A borrowed intermediate needs one verified constexpr execution.");
  }

  GenericSubstitution substitution;
  std::optional<ConstantValue> receiver;
  if (functionInfo->ownerClass != 0 && !functionInfo->staticMember) {
    if (receiverExpression == nullptr ||
        resolved->dispatch != CallDispatch::Static) {
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "Polymorphic constexpr dispatch is not supported.");
    }
    ConstexprEvaluation object =
        evaluateConstexprExpression(*receiverExpression, context);
    if (!object) {
      return object;
    }
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&*object.value);
    if (aggregate == nullptr || aggregate->value == nullptr ||
        aggregate->value->kind != ConstantAggregateKind::Object) {
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedType,
          "A constexpr instance call requires a structural aggregate "
          "receiver.");
    }
    receiver = *object.value;
    const SemanticType dispatchOwner =
        constexprType(resolved->dispatchOwner, context);
    substitution = classSubstitution(dispatchOwner);
  } else if (functionInfo->ownerClass != 0) {
    substitution =
        classSubstitution(constexprType(resolved->dispatchOwner, context));
  }

  std::size_t typeArgument = 0;
  std::size_t valueArgument = 0;
  for (const GenericParameterInfo &parameter :
       functionInfo->genericParameters) {
    if (parameter.pack) {
      std::vector<SemanticType> elements;
      while (typeArgument < resolved->typeArguments.size())
        SemanticType::appendExpandedArgument(
            elements,
            constexprType(resolved->typeArguments[typeArgument++], context));
      substitution.types.insert_or_assign(
          parameter.id,
          SemanticType::concreteTypePack(parameter.id, std::move(elements)));
    } else if (parameter.value) {
      if (valueArgument >= resolved->valueArguments.size()) {
        return constexprFailure(
            callSite, ConstantEvaluationFailure::UnsupportedExpression,
            "The constexpr call is missing a concrete generic value "
            "argument.");
      }
      substitution.values.insert_or_assign(
          parameter.id,
          constexprValue(resolved->valueArguments[valueArgument++], context));
    } else {
      if (typeArgument >= resolved->typeArguments.size()) {
        return constexprFailure(
            callSite, ConstantEvaluationFailure::UnsupportedExpression,
            "The constexpr call is missing a concrete generic type "
            "argument.");
      }
      substitution.types.insert_or_assign(
          parameter.id,
          constexprType(resolved->typeArguments[typeArgument++], context));
    }
  }
  if (explicitArguments.size() + resolved->defaultArguments.size() !=
      resolved->parameterTypes.size()) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The resolved constexpr call has an invalid argument count.");
  }

  std::vector<const Expr *> argumentExpressions;
  argumentExpressions.reserve(resolved->parameterTypes.size());
  argumentExpressions.insert(argumentExpressions.end(),
                             explicitArguments.begin(),
                             explicitArguments.end());
  argumentExpressions.insert(argumentExpressions.end(),
                             resolved->defaultArguments.begin(),
                             resolved->defaultArguments.end());
  std::vector<ConstantValue> arguments;
  arguments.reserve(argumentExpressions.size());
  for (std::size_t index = 0; index < argumentExpressions.size(); ++index) {
    if (argumentExpressions[index] == nullptr) {
      return constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "The resolved constexpr call has a missing default argument.");
    }
    ConstexprEvaluation argument =
        index < explicitArguments.size()
            ? evaluateConstexprExpression(*argumentExpressions[index], context)
            : evaluateConstexprDefaultArgument(*argumentExpressions[index],
                                               callSite, context);
    if (!argument) {
      if (declaration->isConsteval() && !argument.genericDependency) {
        argument.detail =
            "Argument " + std::to_string(index + 1) +
            " to immediate function '" + declaration->name().lexeme +
            "' is not a constant expression." +
            (argument.detail.empty() ? std::string{} : " " + argument.detail);
      }
      return argument;
    }
    SemanticType parameterType =
        constexprType(resolved->parameterTypes[index], context);
    if (parameterType.kind == SemanticType::Reference &&
        parameterType.arguments.size() == 1) {
      const SemanticType referent = parameterType.arguments.front();
      parameterType = referent;
    }
    const ConstantEvaluation converted =
        convertConstantToType(*argument.value, parameterType);
    if (!converted) {
      return constexprFailure(expressionToken(*argumentExpressions[index]),
                              converted.failure);
    }
    arguments.push_back(*converted.value);
  }

  ConstexprEvaluation evaluated = executeConstexprFunction(
      *declaration, constexprType(resolved->returnType, context), arguments,
      substitution, receiver, callSite, context);
  return evaluated.voidCompletion ? evaluated
         : evaluated ? constexprSuccess(source, *evaluated.value, context)
                     : evaluated;
}

auto SemanticVisitor::Impl::executeConstexprStatements(
    const StmtList &statements, ConstexprInterpreter &context)
    -> ConstexprStatementEvaluation {
  for (const StmtPtr &statement : statements) {
    ConstexprStatementEvaluation evaluated =
        executeConstexprStatement(statement.get(), context);
    if (evaluated.control != ConstexprControlFlow::Next) {
      return evaluated;
    }
  }
  return {};
}

auto SemanticVisitor::Impl::executeConstexprStatement(
    const Stmt *statement, ConstexprInterpreter &context)
    -> ConstexprStatementEvaluation {
  if (statement == nullptr) {
    return {};
  }
  if (!chargeConstexprStep(context)) {
    return constexprStatementFailure(
        constexprFailure({}, ConstantEvaluationFailure::ResourceLimit));
  }
  // A header init statement runs exactly like the first statement of a block
  // enclosing the whole statement.
  const bool headerInitialized =
      std::exchange(context.initializedHeader, nullptr) == statement;
  if (const StmtPtr *initializer = headerInitializer(statement);
      initializer != nullptr && !headerInitialized) {
    context.scopes.emplace_back();
    ConstexprStatementEvaluation evaluated =
        executeConstexprStatement(initializer->get(), context);
    if (evaluated.control == ConstexprControlFlow::Next) {
      context.initializedHeader = statement;
      evaluated = executeConstexprStatement(statement, context);
    }
    context.scopes.pop_back();
    return evaluated;
  }
  if (const auto *block = stmtAs<BlockStmt>(statement)) {
    context.scopes.emplace_back();
    ConstexprStatementEvaluation evaluated =
        executeConstexprStatements(block->statements(), context);
    context.scopes.pop_back();
    return evaluated;
  }
  if (const auto *conditional = stmtAs<ConditionalStmt>(statement)) {
    const StmtList *branch = conditional->activeBranch(target);
    return branch == nullptr ? ConstexprStatementEvaluation{}
                             : executeConstexprStatements(*branch, context);
  }
  if (stmtAs<EmptyStmt>(statement) != nullptr ||
      stmtAs<UsingDecl>(statement) != nullptr) {
    return {};
  }
  if (stmtAs<StaticAssertDecl>(statement) != nullptr) {
    return {};
  }
  if (const auto *declaration = stmtAs<VariableDecl>(statement)) {
    const BindingInfo *binding = semanticModel.findBinding(*declaration);
    if (binding == nullptr || binding->symbol == 0) {
      return constexprStatementFailure(constexprFailure(
          declaration->name(), ConstantEvaluationFailure::UnsupportedExpression,
          "The constexpr evaluator could not resolve a local binding."));
    }
    const SemanticType bindingType = constexprType(binding->type, context);
    if (declaration->isStatic() || declaration->isThreadLocal() ||
        !isSupportedConstexprType(bindingType)) {
      return constexprStatementFailure(constexprFailure(
          declaration->name(), ConstantEvaluationFailure::UnsupportedType,
          "Executed constexpr function locals must be automatic supported "
          "value bindings."));
    }

    ConstexprLocalValue value;
    if (binding->constant) {
      value = *binding->constant;
    } else if (declaration->initializer()) {
      ConstexprEvaluation initializer =
          evaluateConstexprExpression(declaration->initializer(), context);
      if (!initializer) {
        return constexprStatementFailure(std::move(initializer));
      }
      const ConstantEvaluation converted =
          convertConstantToType(*initializer.value, bindingType);
      if (!converted) {
        return constexprStatementFailure(constexprFailure(
            expressionToken(declaration->initializer()), converted.failure));
      }
      value = *converted.value;
    }
    if (context.scopes.empty()) {
      return constexprStatementFailure(
          constexprFailure(declaration->name(),
                           ConstantEvaluationFailure::UnsupportedExpression));
    }
    context.scopes.back().insert_or_assign(binding->symbol, std::move(value));
    return {};
  }
  if (const auto *expression = stmtAs<ExpressionStmt>(statement)) {
    ConstexprEvaluation evaluated =
        evaluateConstexprExpression(expression->expression(), context);
    return evaluated ? ConstexprStatementEvaluation{}
                     : constexprStatementFailure(std::move(evaluated));
  }
  if (const auto *returnStatement = stmtAs<ReturnStmt>(statement)) {
    if (!returnStatement->value()) {
      return constexprStatementFailure(
          constexprFailure(returnStatement->keyword(),
                           ConstantEvaluationFailure::UnsupportedExpression,
                           "A scalar constexpr function must return a value."));
    }
    ConstexprEvaluation value =
        evaluateConstexprExpression(returnStatement->value(), context);
    if (!value) {
      return constexprStatementFailure(std::move(value));
    }
    return {.control = ConstexprControlFlow::Return,
            .value = std::move(value.value)};
  }
  if (const auto *ifStatement = stmtAs<IfStmt>(statement)) {
    const StmtPtr *selectedBranch = nullptr;
    if (ifStatement->isConstexpr()) {
      const std::optional<bool> selected =
          semanticModel.findConstexprBranch(*ifStatement);
      if (!selected) {
        return constexprStatementFailure(constexprFailure(
            *ifStatement->constexprKeyword(),
            ConstantEvaluationFailure::UnsupportedExpression,
            "The if constexpr branch was not resolved by semantic "
            "analysis."));
      }
      selectedBranch =
          *selected ? &ifStatement->thenBranch() : &ifStatement->elseBranch();
    } else {
      ConstexprEvaluation condition =
          evaluateConstexprExpression(ifStatement->condition(), context);
      if (!condition) {
        return constexprStatementFailure(std::move(condition));
      }
      const bool *selected = std::get_if<bool>(&*condition.value);
      if (selected == nullptr) {
        return constexprStatementFailure(
            constexprFailure(expressionToken(ifStatement->condition()),
                             ConstantEvaluationFailure::InvalidOperands));
      }
      selectedBranch =
          *selected ? &ifStatement->thenBranch() : &ifStatement->elseBranch();
    }
    return selectedBranch == nullptr || !*selectedBranch
               ? ConstexprStatementEvaluation{}
               : executeConstexprStatement(selectedBranch->get(), context);
  }
  if (const auto *loopControl = stmtAs<LoopControlStmt>(statement)) {
    return {.control = loopControl->keyword().kind == TokenKind::BREAK
                           ? ConstexprControlFlow::Break
                           : ConstexprControlFlow::Continue};
  }
  if (const auto *whileStatement = stmtAs<WhileStmt>(statement)) {
    while (true) {
      ConstexprEvaluation condition =
          evaluateConstexprExpression(whileStatement->condition(), context);
      if (!condition) {
        return constexprStatementFailure(std::move(condition));
      }
      const bool *continueLoop = std::get_if<bool>(&*condition.value);
      if (continueLoop == nullptr) {
        return constexprStatementFailure(
            constexprFailure(expressionToken(whileStatement->condition()),
                             ConstantEvaluationFailure::InvalidOperands));
      }
      if (!*continueLoop) {
        return {};
      }
      ConstexprStatementEvaluation body =
          executeConstexprStatement(whileStatement->body().get(), context);
      if (body.control == ConstexprControlFlow::Break) {
        return {};
      }
      if (body.control != ConstexprControlFlow::Next &&
          body.control != ConstexprControlFlow::Continue) {
        return body;
      }
    }
  }
  if (const auto *doWhile = stmtAs<DoWhileStmt>(statement)) {
    while (true) {
      ConstexprStatementEvaluation body =
          executeConstexprStatement(doWhile->body().get(), context);
      if (body.control == ConstexprControlFlow::Break) {
        return {};
      }
      if (body.control != ConstexprControlFlow::Next &&
          body.control != ConstexprControlFlow::Continue) {
        return body;
      }
      ConstexprEvaluation condition =
          evaluateConstexprExpression(doWhile->condition(), context);
      if (!condition) {
        return constexprStatementFailure(std::move(condition));
      }
      const bool *continueLoop = std::get_if<bool>(&*condition.value);
      if (continueLoop == nullptr) {
        return constexprStatementFailure(
            constexprFailure(expressionToken(doWhile->condition()),
                             ConstantEvaluationFailure::InvalidOperands));
      }
      if (!*continueLoop) {
        return {};
      }
    }
  }
  if (const auto *forStatement = stmtAs<ForStmt>(statement)) {
    context.scopes.emplace_back();
    ConstexprStatementEvaluation result =
        executeConstexprStatement(forStatement->initializer().get(), context);
    while (result.control == ConstexprControlFlow::Next) {
      if (forStatement->condition()) {
        ConstexprEvaluation condition =
            evaluateConstexprExpression(forStatement->condition(), context);
        if (!condition) {
          result = constexprStatementFailure(std::move(condition));
          break;
        }
        const bool *continueLoop = std::get_if<bool>(&*condition.value);
        if (continueLoop == nullptr) {
          result = constexprStatementFailure(
              constexprFailure(expressionToken(forStatement->condition()),
                               ConstantEvaluationFailure::InvalidOperands));
          break;
        }
        if (!*continueLoop) {
          break;
        }
      }
      ConstexprStatementEvaluation body =
          executeConstexprStatement(forStatement->body().get(), context);
      if (body.control == ConstexprControlFlow::Break) {
        break;
      }
      if (body.control != ConstexprControlFlow::Next &&
          body.control != ConstexprControlFlow::Continue) {
        result = std::move(body);
        break;
      }
      if (forStatement->increment()) {
        ConstexprEvaluation increment =
            evaluateConstexprExpression(forStatement->increment(), context);
        if (!increment) {
          result = constexprStatementFailure(std::move(increment));
          break;
        }
      }
    }
    context.scopes.pop_back();
    return result;
  }
  if (const auto *switchStatement = stmtAs<SwitchStmt>(statement)) {
    ConstexprEvaluation subject =
        evaluateConstexprExpression(switchStatement->expression(), context);
    if (!subject) {
      return constexprStatementFailure(std::move(subject));
    }
    const SwitchArm *selected = nullptr;
    const SwitchArm *defaultArm = nullptr;
    for (const SwitchArm &arm : switchStatement->arms()) {
      for (const SwitchLabel &label : arm.labels) {
        if (label.isDefault()) {
          defaultArm = &arm;
          continue;
        }
        ConstexprEvaluation labelValue =
            evaluateConstexprExpression(label.value, context);
        if (!labelValue) {
          return constexprStatementFailure(std::move(labelValue));
        }
        const ConstantEvaluation equal = evaluateConstantComparison(
            TokenKind::EQUAL_EQUAL, *subject.value, *labelValue.value);
        if (!equal) {
          return constexprStatementFailure(
              constexprFailure(label.keyword, equal.failure));
        }
        if (std::get<bool>(*equal.value)) {
          selected = &arm;
          break;
        }
      }
      if (selected != nullptr) {
        break;
      }
    }
    selected = selected == nullptr ? defaultArm : selected;
    if (selected == nullptr) {
      return {};
    }
    context.scopes.emplace_back();
    ConstexprStatementEvaluation result =
        executeConstexprStatements(selected->statements, context);
    context.scopes.pop_back();
    return !switchStatement->isIfCase() &&
                   result.control == ConstexprControlFlow::Break
               ? ConstexprStatementEvaluation{}
               : result;
  }

  return constexprStatementFailure(constexprFailure(
      {}, ConstantEvaluationFailure::UnsupportedExpression,
      "The executed constexpr path contains a statement that is not "
      "supported by the bounded evaluator."));
}

auto SemanticVisitor::Impl::executeConstexprFunction(
    const FunctionDecl &function, const SemanticType &returnType,
    const std::vector<ConstantValue> &arguments,
    const GenericSubstitution &substitution,
    const std::optional<ConstantValue> &receiver, const Token &callSite,
    ConstexprInterpreter &context) -> ConstexprEvaluation {
  if (nativeStackNearlyExhausted())
    return onFreshNativeStack([&] {
      return executeConstexprFunction(function, returnType, arguments,
                                      substitution, receiver, callSite,
                                      context);
    });
  if (const auto *info = semanticModel.findFunction(function);
      info != nullptr && info->bodyDeclaration() != &function) {
    return executeConstexprFunction(*info->bodyDeclaration(), returnType,
                                    arguments, substitution, receiver, callSite,
                                    context);
  }
  if (context.callDepth >= compileLimits.constexprDepth) {
    recordLimitExhaustion(context, &CompileLimits::constexprDepth);
    return constexprFailure(
        callSite, ConstantEvaluationFailure::ResourceLimit,
        "The constexpr call depth exceeded the compiler limit of " +
            std::to_string(compileLimits.constexprDepth) + ".");
  }
  const bool hasPack = std::any_of(
      function.parameters().begin(), function.parameters().end(),
      [](const auto &parameter) { return parameter.pack.has_value(); });
  if (!function.body() ||
      (!hasPack && function.parameters().size() != arguments.size())) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "The constexpr function definition is unavailable or has an "
        "invalid parameter list.");
  }

  // An AST compatibility frame owns value snapshots, not MIR constant-cell
  // origins. Staging only its mutable callee would lose writes to that caller.
  // Execute the whole enclosing body as MIR or reject; a successful isolated
  // callee evaluation is not permission to copy-interpret a checked mutation.
  const bool mutableOrigin =
      function.receiverMutability() == ReceiverMutability::Mutable ||
      std::any_of(function.parameters().begin(), function.parameters().end(),
                  [&](const Parameter &parameter) {
                    const auto type = typeOf(parameter);
                    return type.kind == SemanticType::Reference &&
                           type.referenceAccess == AccessMode::Mutable;
                  });
  if (context.callDepth != 0 && mutableOrigin) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Mutable constexpr calls require their enclosing body to execute as "
        "verified MIR, not an AST compatibility frame.");
  }

  if (auto staged = executeStagedConstexpr(&function, arguments, substitution,
                                           receiver, callSite, context)) {
    return std::move(*staged);
  }

  if (context.requireMir || function.isConsteval()) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Immediate function evaluation requires an available verified MIR "
        "body and a supported compile-time call closure.");
  }
  if (function.operatorName() || hasPack) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Compile-time operator and parameter-pack calls require an available "
        "verified MIR body.");
  }

  if (returnType.kind == SemanticType::Reference ||
      returnType == SemanticType::Void ||
      function.receiverMutability() == ReceiverMutability::Mutable ||
      std::any_of(function.parameters().begin(), function.parameters().end(),
                  [](const Parameter &parameter) {
                    return parameter.type.reference.has_value();
                  })) {
    return constexprFailure(
        callSite, ConstantEvaluationFailure::UnsupportedExpression,
        "Compile-time reference calls require an available verified MIR body "
        "with checked loans to supported values.");
  }

  const std::size_t enclosingScopeCount = context.scopes.size();
  const std::size_t enclosingSubstitutionCount = context.substitutions.size();
  const std::size_t enclosingReceiverCount = context.receivers.size();
  context.scopes.emplace_back();
  context.substitutions.push_back(substitution);
  if (receiver) {
    context.receivers.push_back(*receiver);
  }
  ++context.callDepth;
  const FunctionDecl *const enclosingFunction = context.executingFunction;
  const ConstructorDecl *const enclosingConstructor =
      context.executingConstructor;
  context.executingFunction = &function;
  context.executingConstructor = nullptr;
  ConstexprEvaluation setupFailure;
  if (const FunctionInfo *info = semanticModel.findFunction(function)) {
    if (info->ownerClass != 0) {
      seedConstexprValueParameters(
          classInfo(info->ownerClass).genericParameters, substitution,
          context.scopes.back());
    }
    seedConstexprValueParameters(info->genericParameters, substitution,
                                 context.scopes.back());
  }
  for (std::size_t index = 0; index < function.parameters().size(); ++index) {
    const BindingInfo *binding =
        semanticModel.findBinding(function.parameters()[index]);
    if (binding == nullptr || binding->symbol == 0) {
      setupFailure = constexprFailure(
          callSite, ConstantEvaluationFailure::UnsupportedExpression,
          "The constexpr evaluator could not resolve a function "
          "parameter.");
      break;
    }
    context.scopes.back().insert_or_assign(binding->symbol, arguments[index]);
  }

  ConstexprStatementEvaluation execution;
  if (setupFailure.failure == ConstantEvaluationFailure::None) {
    execution =
        executeConstexprStatements(function.body()->statements(), context);
  }
  --context.callDepth;
  context.executingFunction = enclosingFunction;
  context.executingConstructor = enclosingConstructor;
  context.scopes.resize(enclosingScopeCount);
  context.substitutions.resize(enclosingSubstitutionCount);
  context.receivers.resize(enclosingReceiverCount);

  if (setupFailure.failure != ConstantEvaluationFailure::None) {
    return setupFailure;
  }
  if (execution.control == ConstexprControlFlow::Failure) {
    return std::move(execution.failure);
  }
  if (execution.control != ConstexprControlFlow::Return || !execution.value) {
    return constexprFailure(callSite,
                            ConstantEvaluationFailure::UnsupportedExpression,
                            "Constexpr function '" + function.name().lexeme +
                                "' completed without returning a value.");
  }
  const ConstantEvaluation converted =
      convertConstantToType(*execution.value, returnType);
  return converted ? ConstexprEvaluation{.value = *converted.value,
                                         .location = callSite}
                   : constexprFailure(callSite, converted.failure);
}

auto SemanticVisitor::Impl::staticAssertConditionSpan(
    const StaticAssertDecl &declaration) -> SourceSpan {
  const Token &start = declaration.conditionStart();
  const Token &delimiter =
      declaration.comma() ? *declaration.comma() : declaration.rightParen();
  return {.source = start.source.text(),
          .start = start.position,
          .end = std::max(start.position, delimiter.position),
          .line = start.line};
}

auto SemanticVisitor::Impl::appendStaticAssertSubstitutions(
    Diagnostic &diagnostic) const -> void {
  struct Substitution {
    GenericParameterId id = 0;
    std::string value;
  };
  std::vector<Substitution> substitutions;
  substitutions.reserve(instanceTypeSubstitution.size() +
                        instanceValueSubstitution.size());
  for (const auto &[id, type] : instanceTypeSubstitution) {
    if (type.kind != SemanticType::TypeParameter) {
      substitutions.push_back({id, typeSpelling(type)});
    }
  }
  for (const auto &[id, value] : instanceValueSubstitution) {
    if (value.kind == CompileTimeValue::UInt64) {
      substitutions.push_back({id, std::to_string(value.value)});
    }
  }
  std::sort(substitutions.begin(), substitutions.end(),
            [](const Substitution &left, const Substitution &right) {
              return left.id < right.id;
            });
  for (const Substitution &substitution : substitutions) {
    const GenericParameterInfo *parameter =
        genericParameterInfo(substitution.id);
    if (parameter == nullptr) {
      continue;
    }
    diagnostic.related.push_back(
        {tokenSpan(parameter->name), "Concrete substitution: '" +
                                         parameter->name.lexeme + "' = '" +
                                         substitution.value + "'."});
  }
}

auto SemanticVisitor::Impl::reportConstexprFailure(
    const VariableDecl &declaration, const SemanticType &type,
    const ConstexprEvaluation &evaluation) -> void {
  reporter.reportConstexprFailure(declaration, type, evaluation.failure,
                                  evaluation.detail, evaluation.location,
                                  evaluation.libraryLocation);
  if (!evaluation.limitHint.empty())
    diagnostics.back().hints.push_back(evaluation.limitHint);
  evaluation.trace.appendTo(diagnostics.back());
}

auto SemanticVisitor::Impl::reportConstexprConditionFailure(
    const IfStmt &statement, const ConstexprEvaluation &evaluation) -> void {
  reporter.reportConstexprConditionFailure(
      statement, evaluation.failure, evaluation.detail, evaluation.location);
  if (!evaluation.limitHint.empty())
    diagnostics.back().hints.push_back(evaluation.limitHint);
  evaluation.trace.appendTo(diagnostics.back());
}

auto SemanticVisitor::Impl::constexprBindingValue(
    const VariableDecl &declaration, const SemanticType &type,
    bool initializerSemanticallyValid) -> std::optional<ConstantValue> {
  const bool localStatic = functionDepth > 0 && declaration.isStatic() &&
                           !declaration.isThreadLocal();
  if (!declaration.isConstexpr() && !localStatic)
    return std::nullopt;
  if (localStatic && !initializerSemanticallyValid)
    return std::nullopt;

  bool valid = initializerSemanticallyValid;
  const Token &specifier = declaration.isConstexpr()
                               ? *declaration.constexprKeyword()
                               : *declaration.staticKeyword();
  if (declaration.isConstexpr() && declaration.isMutable()) {
    report(specifier,
           "A constexpr binding is immutable and cannot be declared mut.",
           "GTI-S2057");
    valid = false;
  }
  if (currentClass && functionDepth == 0 && !declaration.isStatic()) {
    report(*declaration.constexprKeyword(),
           "A constexpr class or struct field must be static.", "GTI-S2057");
    diagnostics.back().hints.emplace_back(
        "Declare the member 'static constexpr' or use an ordinary instance "
        "field.");
    valid = false;
  }
  if (!declaration.initializer()) {
    report(declaration.name(),
           declaration.isConstexpr()
               ? "A constexpr binding requires an initializer."
               : "A function-local static requires a constant initializer.",
           "GTI-S2057");
    valid = false;
  }
  bool hasAddress = false;
  if (type.kind == SemanticType::Reference ||
      !isSupportedConstexprType(type, false, nullptr, false, &hasAddress)) {
    report(
        specifier,
        "The bounded constexpr evaluator supports fixed-width integers, "
        "float, double, bool, char, string_view, and nullptr_t values, "
        "plus scoped enums, concrete fixed arrays, structural "
        "aggregates, and expected results with supported alternatives. "
        "Published borrows must be read-only and refer to immutable constexpr "
        "program storage. Type '" +
            typeSpelling(type) + "' is not supported yet.",
        "GTI-S2057");
    valid = false;
  }
  if (!valid) {
    return std::nullopt;
  }

  ConstexprInterpreter context = makeConstexprInterpreter();
  ConstexprEvaluation evaluated;
  if (hasAddress) {
    const auto &source = *declaration.initializer();
    // Stage the complete initializer so checked references bind to the
    // original places, including static storage passed into constructors.
    auto staged = executeStagedConstexpr(
        static_cast<const FunctionDecl *>(nullptr), {}, {}, {},
        expressionToken(source), context, &source);
    evaluated = staged ? std::move(*staged)
                       : constexprFailure(
                             expressionToken(source),
                             ConstantEvaluationFailure::UnsupportedExpression,
                             "This initializer requires verified constexpr MIR "
                             "execution to publish its addresses.");
  } else {
    evaluated = evaluateConstexprExpression(declaration.initializer(), context);
  }
  if (!evaluated) {
    reportConstexprFailure(declaration, type, evaluated);
    return std::nullopt;
  }
  const ConstantEvaluation converted =
      convertConstantToType(*evaluated.value, type);
  if (!converted) {
    evaluated.failure = converted.failure;
    evaluated.location = expressionToken(declaration.initializer());
    reportConstexprFailure(declaration, type, evaluated);
    return std::nullopt;
  }
  if (currentProgramEffectOwner.kind == ProgramEffectOwnerKind::Initializer &&
      currentProgramEffectOwner.id ==
          symbolForDeclaration(declaration.name())) {
    programEffects.erase(currentProgramEffectOwner);
  }
  return converted.value;
}

auto SemanticVisitor::Impl::constantBoolean(const ExprPtr &expression) const
    -> std::optional<bool> {
  // Reuse already-proved semantic constants; this does not execute source
  // or make ordinary if branches into unchecked constexpr branches. Both
  // arms are still checked, while only a feasible arm contributes moves.
  if (expression)
    if (const auto constant = semanticModel.findConstant(*expression))
      if (const auto *value = std::get_if<bool>(&*constant))
        return *value;
  if (const auto *literal = exprAs<LiteralExpr>(expression.get())) {
    if (const bool *value = std::get_if<bool>(&literal->value())) {
      return *value;
    }
    return std::nullopt;
  }
  if (const auto *grouping = exprAs<Grouping>(expression.get())) {
    return constantBoolean(grouping->expression());
  }
  if (const auto *unary = exprAs<Unary>(expression.get());
      unary && unary->oper().kind == TokenKind::BANG &&
      semanticModel.findOperator(*unary) == nullptr) {
    if (const auto value = constantBoolean(unary->right()))
      return !*value;
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::expressionNeverReturns(const Expr *expression) const
    -> bool {
  // Only evaluated subexpressions contribute. In particular, a lambda body,
  // type query, or an unselected short-circuit operand cannot terminate its
  // enclosing expression. A resolved declaration or an exact semantic
  // excluded-normal-result proof, never a spelling, owns terminality.
  const auto anyTerminal = [&](const ExprList &values) {
    return std::any_of(values.begin(), values.end(), [&](const ExprPtr &value) {
      return expressionNeverReturns(value.get());
    });
  };
  if (const auto *group = exprAs<Grouping>(expression)) {
    return expressionNeverReturns(group->expression().get());
  }
  if (const auto *call = exprAs<Call>(expression)) {
    const auto *resolved = semanticModel.findCall(*call);
    return (resolved != nullptr && resolved->neverReturns) ||
           expressionNeverReturns(call->callee().get()) ||
           anyTerminal(call->arguments());
  }
  if (const auto *binary = exprAs<Binary>(expression)) {
    if (expressionNeverReturns(binary->left().get())) {
      return true;
    }
    if (binary->oper().kind == TokenKind::AND ||
        binary->oper().kind == TokenKind::OR) {
      const auto left = constantBoolean(binary->left());
      const bool evaluatesRight =
          (binary->oper().kind == TokenKind::AND && left == true) ||
          (binary->oper().kind == TokenKind::OR && left == false);
      return evaluatesRight && expressionNeverReturns(binary->right().get());
    }
    return expressionNeverReturns(binary->right().get());
  }
  if (const auto *conditional = exprAs<ConditionalExpr>(expression)) {
    if (expressionNeverReturns(conditional->condition().get())) {
      return true;
    }
    if (const auto selected = constantBoolean(conditional->condition())) {
      return expressionNeverReturns(*selected
                                        ? conditional->thenExpression().get()
                                        : conditional->elseExpression().get());
    }
    return expressionNeverReturns(conditional->thenExpression().get()) &&
           expressionNeverReturns(conditional->elseExpression().get());
  }
  if (const auto *unary = exprAs<Unary>(expression)) {
    return expressionNeverReturns(unary->right().get());
  }
  if (const auto *conversion = exprAs<Conversion>(expression)) {
    return expressionNeverReturns(conversion->value().get());
  }
  if (const auto *assignment = exprAs<Assign>(expression)) {
    return expressionNeverReturns(assignment->value().get());
  }
  if (const auto *member = exprAs<Get>(expression)) {
    return expressionNeverReturns(member->object().get());
  }
  if (const auto *member = exprAs<Set>(expression)) {
    return expressionNeverReturns(member->object().get()) ||
           expressionNeverReturns(member->value().get());
  }
  if (const auto *index = exprAs<Index>(expression)) {
    return expressionNeverReturns(index->object().get()) ||
           expressionNeverReturns(index->index().get());
  }
  if (const auto *index = exprAs<IndexSet>(expression)) {
    return expressionNeverReturns(index->object().get()) ||
           expressionNeverReturns(index->index().get()) ||
           expressionNeverReturns(index->value().get());
  }
  if (const auto *assignment = exprAs<DereferenceSet>(expression)) {
    return expressionNeverReturns(assignment->object().get()) ||
           expressionNeverReturns(assignment->value().get());
  }
  if (const auto *assignment = exprAs<PlaceSet>(expression)) {
    return expressionNeverReturns(assignment->target().get()) ||
           expressionNeverReturns(assignment->value().get());
  }
  if (const auto *initializer = exprAs<DirectInitializer>(expression)) {
    return anyTerminal(initializer->arguments());
  }
  if (const auto *initializer = exprAs<ArrayInitializer>(expression)) {
    return anyTerminal(initializer->elements());
  }
  return false;
}

auto SemanticVisitor::Impl::summarizeFlow(
    const StmtList &statements, std::vector<const ReturnStmt *> *normalReturns,
    bool structural) const -> FlowSummary {
  FlowSummary result;
  for (const StmtPtr &statement : statements) {
    if (!result.canFallThrough) {
      break;
    }
    const FlowSummary next =
        summarizeFlow(statement.get(), normalReturns, structural);
    result.canFallThrough = next.canFallThrough;
    result.breaksEnclosingControl =
        result.breaksEnclosingControl || next.breaksEnclosingControl;
    result.continuesEnclosingLoop =
        result.continuesEnclosingLoop || next.continuesEnclosingLoop;
    if (result.normalReturn == nullptr) {
      result.normalReturn = next.normalReturn;
    }
  }
  return result;
}

auto SemanticVisitor::Impl::summarizeFlow(
    const Stmt *statement, std::vector<const ReturnStmt *> *normalReturns,
    bool structural) const -> FlowSummary {
  if (statement == nullptr) {
    return {};
  }
  if (const StmtPtr *initializer = headerInitializer(statement)) {
    const FlowSummary flow =
        summarizeFlow(initializer->get(), normalReturns, structural);
    if (!flow.canFallThrough)
      return flow;
  }
  if (const auto *returned = stmtAs<ReturnStmt>(statement)) {
    const bool returns = !expressionNeverReturns(returned->value().get());
    if (returns && normalReturns)
      normalReturns->push_back(returned);
    return {.canFallThrough = false,
            .normalReturn = returns ? returned : nullptr};
  }
  if (const auto *expression = stmtAs<ExpressionStmt>(statement)) {
    if (const Stmt *expanded = semanticModel.findMacroExpansion(*expression)) {
      const auto flow = summarizeFlow(expanded, nullptr, structural);
      // A macro-local return resumes this statement's caller; it is never
      // evidence of a return from the surrounding function or loop.
      return {.canFallThrough = flow.canFallThrough || flow.normalReturn};
    }
    return {.canFallThrough =
                !expressionNeverReturns(expression->expression().get())};
  }
  if (const auto *declaration = stmtAs<VariableDecl>(statement)) {
    // A function-local static is constant-initialized during compilation, so
    // its declaration never evaluates the initializer at run time.
    return {.canFallThrough =
                (declaration->isStatic() && !declaration->isThreadLocal()) ||
                !expressionNeverReturns(declaration->initializer().get())};
  }
  if (const auto *control = stmtAs<LoopControlStmt>(statement)) {
    return {.canFallThrough = false,
            .breaksEnclosingControl =
                control->keyword().kind == TokenKind::BREAK,
            .continuesEnclosingLoop =
                control->keyword().kind == TokenKind::CONTINUE};
  }
  if (const auto *block = stmtAs<BlockStmt>(statement)) {
    return summarizeFlow(block->statements(), normalReturns, structural);
  }
  if (const auto *conditional = stmtAs<ConditionalStmt>(statement)) {
    const StmtList *branch = conditional->activeBranch(target);
    return branch == nullptr
               ? FlowSummary{}
               : summarizeFlow(*branch, normalReturns, structural);
  }
  if (const auto *ifStatement = stmtAs<IfStmt>(statement)) {
    if (expressionNeverReturns(ifStatement->condition().get())) {
      return {.canFallThrough = false};
    }
    if (ifStatement->isConstexpr()) {
      if (const std::optional<bool> selected =
              semanticModel.findConstexprBranch(*ifStatement)) {
        return *selected ? summarizeFlow(ifStatement->thenBranch().get(),
                                         normalReturns, structural)
                         : summarizeFlow(ifStatement->elseBranch().get(),
                                         normalReturns, structural);
      }
      return {};
    }
    if (const std::optional<bool> condition =
            constantBoolean(ifStatement->condition());
        condition && !structural) {
      return *condition ? summarizeFlow(ifStatement->thenBranch().get(),
                                        normalReturns, structural)
                        : summarizeFlow(ifStatement->elseBranch().get(),
                                        normalReturns, structural);
    }
    const FlowSummary thenFlow = summarizeFlow(ifStatement->thenBranch().get(),
                                               normalReturns, structural);
    const FlowSummary elseFlow = summarizeFlow(ifStatement->elseBranch().get(),
                                               normalReturns, structural);
    return {.canFallThrough =
                thenFlow.canFallThrough || elseFlow.canFallThrough,
            .breaksEnclosingControl = thenFlow.breaksEnclosingControl ||
                                      elseFlow.breaksEnclosingControl,
            .continuesEnclosingLoop = thenFlow.continuesEnclosingLoop ||
                                      elseFlow.continuesEnclosingLoop,
            .normalReturn = thenFlow.normalReturn != nullptr
                                ? thenFlow.normalReturn
                                : elseFlow.normalReturn};
  }
  if (const auto *switchStatement = stmtAs<SwitchStmt>(statement)) {
    if (expressionNeverReturns(switchStatement->expression().get())) {
      return {.canFallThrough = false};
    }
    bool coversEveryValue =
        semanticModel.isExhaustiveSwitch(*switchStatement) ||
        requestSession.recoveredExhaustiveSwitches.contains(switchStatement);
    bool reachesAfterSwitch = false;
    bool breaksOuter = false;
    bool continuesEnclosingLoop = false;
    const ReturnStmt *normalReturn = nullptr;
    for (const SwitchArm &arm : switchStatement->arms()) {
      for (const SwitchLabel &label : arm.labels) {
        coversEveryValue = coversEveryValue || label.isDefault();
      }
      const FlowSummary armFlow =
          summarizeFlow(arm.statements, normalReturns, structural);
      if (normalReturn == nullptr) {
        normalReturn = armFlow.normalReturn;
      }
      reachesAfterSwitch =
          reachesAfterSwitch || armFlow.canFallThrough ||
          (!switchStatement->isIfCase() && armFlow.breaksEnclosingControl);
      breaksOuter |=
          switchStatement->isIfCase() && armFlow.breaksEnclosingControl;
      continuesEnclosingLoop =
          continuesEnclosingLoop || armFlow.continuesEnclosingLoop;
    }
    return {.canFallThrough = !coversEveryValue || reachesAfterSwitch,
            .breaksEnclosingControl = breaksOuter,
            .continuesEnclosingLoop = continuesEnclosingLoop,
            .normalReturn = normalReturn};
  }
  if (const auto *forStatement = stmtAs<ForStmt>(statement)) {
    const FlowSummary initializer = summarizeFlow(
        forStatement->initializer().get(), normalReturns, structural);
    if (!initializer.canFallThrough) {
      return initializer;
    }
    if (expressionNeverReturns(forStatement->condition().get())) {
      return {.canFallThrough = false};
    }
    const bool skipsBody =
        !structural && constantBoolean(forStatement->condition()) == false;
    const FlowSummary body =
        summarizeFlow(forStatement->body().get(),
                      skipsBody ? nullptr : normalReturns, structural);
    const bool repeatsForever =
        !forStatement->condition() ||
        (!structural && constantBoolean(forStatement->condition()) == true);
    return {.canFallThrough = !repeatsForever || body.breaksEnclosingControl,
            .normalReturn = skipsBody ? nullptr : body.normalReturn};
  }
  if (const auto *rangeFor = stmtAs<RangeForStmt>(statement)) {
    return summarizeFlow(rangeFor->lowered().get(), normalReturns, structural);
  }
  if (const auto *loop = stmtAs<ConstexprForStmt>(statement)) {
    const ConstexprForExpansion *expansion =
        semanticModel.findConstexprForExpansion(*loop);
    if (expansion == nullptr) {
      // Deferred to concrete instances; the symbolic primary is not a flow
      // proof, like a deferred `if constexpr`.
      return {};
    }
    StmtList blocks;
    blocks.reserve(expansion->iterations.size());
    for (const ConstexprForIteration &iteration : expansion->iterations) {
      blocks.push_back(iteration.block);
    }
    return summarizeFlow(blocks, normalReturns, structural);
  }
  if (const auto *doWhile = stmtAs<DoWhileStmt>(statement)) {
    const FlowSummary body =
        summarizeFlow(doWhile->body().get(), normalReturns, structural);
    const bool reachesCondition =
        body.canFallThrough || body.continuesEnclosingLoop;
    return {.canFallThrough =
                body.breaksEnclosingControl ||
                (reachesCondition &&
                 !expressionNeverReturns(doWhile->condition().get()) &&
                 (structural || constantBoolean(doWhile->condition()) != true)),
            .normalReturn = body.normalReturn};
  }
  if (const auto *whileStatement = stmtAs<WhileStmt>(statement)) {
    if (expressionNeverReturns(whileStatement->condition().get())) {
      return {.canFallThrough = false};
    }
    const bool skipsBody =
        !structural && constantBoolean(whileStatement->condition()) == false;
    const FlowSummary body =
        summarizeFlow(whileStatement->body().get(),
                      skipsBody ? nullptr : normalReturns, structural);
    return {.canFallThrough =
                structural ||
                constantBoolean(whileStatement->condition()) != true ||
                body.breaksEnclosingControl,
            .normalReturn = skipsBody ? nullptr : body.normalReturn};
  }
  return {};
}

auto SemanticVisitor::Impl::summarizeLoanFlow(const StmtList &statements) const
    -> FlowSummary {
  FlowSummary result;
  for (const StmtPtr &statement : statements) {
    if (!result.canFallThrough) {
      break;
    }
    const FlowSummary next = summarizeLoanFlow(statement.get());
    result.canFallThrough = next.canFallThrough;
    result.breaksEnclosingControl =
        result.breaksEnclosingControl || next.breaksEnclosingControl;
    result.continuesEnclosingLoop =
        result.continuesEnclosingLoop || next.continuesEnclosingLoop;
  }
  return result;
}

auto SemanticVisitor::Impl::summarizeLoanFlow(const Stmt *statement) const
    -> FlowSummary {
  if (statement == nullptr) {
    return {};
  }
  if (const StmtPtr *initializer = headerInitializer(statement)) {
    const FlowSummary flow = summarizeLoanFlow(initializer->get());
    if (!flow.canFallThrough)
      return flow;
  }
  if (const auto *block = stmtAs<BlockStmt>(statement)) {
    return summarizeLoanFlow(block->statements());
  }
  if (const auto *conditional = stmtAs<ConditionalStmt>(statement)) {
    const StmtList *branch = conditional->activeBranch(target);
    return branch == nullptr ? FlowSummary{} : summarizeLoanFlow(*branch);
  }
  if (const auto *ifStatement = stmtAs<IfStmt>(statement)) {
    if (ifStatement->isConstexpr()) {
      if (const std::optional<bool> selected =
              semanticModel.findConstexprBranch(*ifStatement)) {
        return *selected ? summarizeLoanFlow(ifStatement->thenBranch().get())
                         : summarizeLoanFlow(ifStatement->elseBranch().get());
      }
      return {};
    }
    const FlowSummary thenFlow =
        summarizeLoanFlow(ifStatement->thenBranch().get());
    const FlowSummary elseFlow =
        summarizeLoanFlow(ifStatement->elseBranch().get());
    return {.canFallThrough =
                thenFlow.canFallThrough || elseFlow.canFallThrough,
            .breaksEnclosingControl = thenFlow.breaksEnclosingControl ||
                                      elseFlow.breaksEnclosingControl,
            .continuesEnclosingLoop = thenFlow.continuesEnclosingLoop ||
                                      elseFlow.continuesEnclosingLoop};
  }
  return summarizeFlow(statement);
}

auto SemanticVisitor::Impl::cursorRegionDereference(
    const ResolvedOperatorInfo *dereference, const SemanticType &value) const
    -> bool {
  if (dereference == nullptr || dereference->declaration == nullptr ||
      dereference->kind != OverloadedOperator::Dereference ||
      dereference->receiverMutability != ReceiverMutability::ReadOnly ||
      value.kind == SemanticType::Reference ||
      value.kind == SemanticType::StringView ||
      value.kind == SemanticType::CString)
    return false;
  const SemanticTypeTraits traits = typeTraits(value);
  if (!traits.copyable || !traits.containsBorrowedState)
    return false;
  const FunctionInfo *function =
      semanticModel.findFunction(dereference->function);
  // The declaration's own scope proved the full contract (no elided
  // position); a use site re-reads only its written regions.
  return function != nullptr &&
         resultBorrowsOnlyStoredRegions(*dereference->declaration,
                                        function->ownerClass, false);
}

auto SemanticVisitor::Impl::analyzeInferredVariable(
    const VariableDecl &declaration) -> void {
  const std::size_t declarationDiagnosticStart = diagnostics.size();
  const TypeRef &type = declaration.type();
  const bool local = functionDepth > 0;
  const bool ordinaryReference = type.reference &&
                                 !declaration.isRangeBinding() &&
                                 !type.name.last().generated;
  if (!local) {
    report(type.name.last(), "'auto' inference is limited to local bindings.",
           "GTI-S2028");
  }
  if (!type.arguments.empty() || !type.arrayExtents.empty()) {
    report(type.name.last(),
           "'auto' cannot have generic arguments or array extents.",
           "GTI-S2028");
  }
  if (type.reference && type.reference->kind == TokenKind::AND) {
    report(*type.reference,
           "'&&' is currently confined to a class or struct's exact "
           "move constructor policy.",
           "GTI-S2020");
  }
  if (!declaration.initializer()) {
    report(declaration.name(), "An 'auto' binding requires an initializer.",
           "GTI-S2028");
  }

  // A written reference establishes a loan, just like an explicit T& local.
  // Do not treat its initializer as an independent value read before ordinary
  // reference/reborrow validation records the actual access and dependency.
  if (ordinaryReference && declaration.initializer()) {
    ++suppressLoanPlaceAccessDepth;
    ++programStoragePlaceUseDepth;
  }
  const Expr *inferredExpression = declaration.initializer().get();
  while (const auto *grouping = exprAs<Grouping>(inferredExpression)) {
    inferredExpression = grouping->expression().get();
  }
  // A reference binding, including a range's owner, needs the access it
  // declares; a value binding copies its initializer. The loop's other
  // hidden bindings keep the range protocol's own selections.
  std::optional<ResultUseScope> initializerUse;
  if (declaration.initializer() && !declaration.isRangeBinding() &&
      !declaration.isRangeIterator() && !declaration.isRangeElementOwner())
    initializerUse.emplace(*this, declaration.initializer().get(),
                           std::vector<ResultUseStep>{},
                           (type.reference || declaration.isRangeOwner()) &&
                                   declaration.isMutable()
                               ? ResultUseAccess::Mutable
                               : ResultUseAccess::ReadOnly);
  // Only a conditional value join needs an unknown initializer context.
  // In particular, auto x{...} must retain its missing-constructed-type error;
  // Unknown there means recovery from an already-invalid explicit type.
  const SemanticType initializerType =
      !declaration.initializer() ? SemanticType::Unknown
      : exprAs<ConditionalExpr>(inferredExpression)
          ? analyzeInitializer(declaration.initializer(), SemanticType::Unknown)
          : analyzeExpectedCallableResult(declaration.initializer(),
                                          SemanticType::Unknown);
  initializerUse.reset();
  if (ordinaryReference && declaration.initializer()) {
    if (declaration.isMutable())
      recordMutableBindingUse(declaration.initializer());
    --suppressLoanPlaceAccessDepth;
    --programStoragePlaceUseDepth;
  }
  SemanticType inferredType = initializerType;
  const ExpressionInfo *initializerInfo =
      declaration.initializer()
          ? semanticModel.findExpression(*declaration.initializer())
          : nullptr;
  const bool rangeOwnerReference =
      (declaration.isRangeOwner() || declaration.isRangeElementOwner()) &&
      initializerInfo != nullptr &&
      initializerInfo->category == ValueCategory::Place &&
      initializerType != SemanticType::Unknown;
  // A yield whose borrowed state the selected operator* writes only in its
  // cursor's own lifetime parameters borrows the cursor's referents, not the
  // cursor, so the hidden owner may hold it across the iteration.
  const auto storedRegionYield = [&] {
    return declaration.initializer() &&
           cursorRegionDereference(
               semanticModel.findOperator(*declaration.initializer()),
               initializerType);
  };
  if (declaration.isRangeElementOwner() && initializerInfo != nullptr &&
      initializerInfo->category == ValueCategory::Value &&
      initializerType != SemanticType::Unknown &&
      initializerType.kind != SemanticType::TypeParameter &&
      (!readableIteratorValue(initializerType) ||
       initializerInfo->traits.containsBorrowedState) &&
      !storedRegionYield()) {
    report(expressionToken(declaration.initializer()),
           "A value-yielding range requires an independent copyable element "
           "with no borrowed state, or one whose borrowed state the "
           "iterator's operator* writes only in its own lifetime parameters.",
           "GTI-S2083");
  }
  const bool ownerDependentText =
      (initializerType.kind == SemanticType::StringView ||
       initializerType.kind == SemanticType::CString) &&
      initializerInfo != nullptr &&
      initializerInfo->traits.containsBorrowedState;
  const bool ownerDependentValue = !type.reference && !rangeOwnerReference &&
                                   initializerInfo != nullptr &&
                                   isTextDependentValue(*initializerInfo);
  if (ownerDependentValue) {
    // Inference must retain the same value-level borrowing facts as an
    // explicitly typed declaration. It does not grant extraction of a
    // dependent subobject or a reference alias of that subobject.
    const Expr *source = declaration.initializer().get();
    while (source != nullptr) {
      if (const auto *group = exprAs<Grouping>(source))
        source = group->expression().get();
      else if (const auto *call = exprAs<Call>(source);
               call != nullptr && call->arguments().size() == 1 &&
               resolvedIntrinsicKind(*call) == IntrinsicKind::Move)
        source = call->arguments().front().get();
      else
        break;
    }
    const auto *variable = exprAs<Variable>(source);
    const Symbol *symbol = variable ? resolve(variable->name()) : nullptr;
    const bool alias =
        symbol && symbol->type.kind == SemanticType::Reference &&
        symbol->variableDeclaration &&
        dependentReferenceAliases.contains(symbol->variableDeclaration);
    consumeTextDependentValue(declaration.initializer());
    if (exprAs<Get>(source) != nullptr || alias ||
        (!variable && initializerInfo->category == ValueCategory::Place))
      report(expressionToken(declaration.initializer()),
             "This field holds dynamic text from a local owner; a switch on "
             "the field can observe it, but it cannot yet be copied or moved "
             "out of its value.",
             "GTI-S2045");
  }
  if (rangeOwnerReference) {
    inferredType = SemanticType::referenceTo(
        initializerType,
        declaration.isMutable() ? AccessMode::Mutable : AccessMode::ReadOnly);
  }
  if (initializerType.kind == SemanticType::TypeName &&
      declaration.initializer()) {
    (void)reportTypeUsedAsValue(*declaration.initializer(), initializerType);
    inferredType = SemanticType::Unknown;
  } else if (initializerType == SemanticType::Void ||
             initializerType == SemanticType::Function ||
             initializerType.kind == SemanticType::TypeName) {
    report(declaration.name(),
           "'auto' requires an initializer with a complete value type.",
           "GTI-S2028");
    inferredType = SemanticType::Unknown;
  }
  if (!type.reference && !declaration.isRangeOwner() &&
      !declaration.isRangeElementOwner() &&
      inferredType.kind == SemanticType::Reference) {
    report(declaration.name(),
           "'auto' does not infer references; declare the reference type "
           "explicitly.",
           "GTI-S2028");
    inferredType = SemanticType::Unknown;
  }
  if (type.reference && inferredType != SemanticType::Unknown) {
    inferredType = SemanticType::referenceTo(
        initializerType,
        declaration.isMutable() ? AccessMode::Mutable : AccessMode::ReadOnly);
    if (ordinaryReference)
      validateReferenceReferent(inferredType, *type.reference);
    if (declaration.initializer()) {
      validateReferenceBinding(inferredType, initializerType,
                               declaration.initializer());
    }
  }
  if (rangeOwnerReference && declaration.initializer()) {
    validateReferenceBinding(inferredType, initializerType,
                             declaration.initializer());
  }
  const auto *inferredLambda =
      inferredType.kind == SemanticType::Lambda
          ? semanticModel.findLambda(inferredType.lambdaId)
          : nullptr;
  if (inferredLambda != nullptr && declaration.isMutable() &&
      inferredLambda->capability == CallableInvocationCapability::Read) {
    report(declaration.name(),
           "Lambda bindings are immutable; captured snapshots cannot be "
           "made mutable with 'mut auto'.",
           "GTI-S2027");
  }
  const bool initializerAssignable =
      type.reference || rangeOwnerReference || !declaration.initializer() ||
      inferredType == SemanticType::Unknown ||
      initializerType == SemanticType::Unknown ||
      isOwnershipAssignable(inferredType, initializerType,
                            declaration.initializer());
  if (!initializerAssignable) {
    report(expressionToken(declaration.initializer()),
           "Cannot initialize inferred binding '" + declaration.name().lexeme +
               "' by copying move-only type '" + typeSpelling(inferredType) +
               "'.",
           "GTI-S2003");
    Diagnostic &diagnostic = diagnostics.back();
    if (initializerInfo != nullptr &&
        initializerInfo->category == ValueCategory::Place &&
        hasStableBorrowStorage(declaration.initializer())) {
      diagnostic.hints.emplace_back(
          "Plain 'auto' creates a value, not a reference. To retain a checked "
          "borrow instead, write 'auto& " +
          declaration.name().lexeme + " = ...;' and keep its owner alive.");
    }
    // Moving a borrowed result (for example a checked accessor's result) is
    // not a repair for an attempted copy. Offer movement only for an available
    // whole local/parameter owner for which the ordinary move checks permit it.
    const SemanticPlace source = semanticPlace(declaration.initializer());
    if (movedVariable(declaration.initializer()) != nullptr &&
        source.root != nullptr && !source.receiver &&
        source.projections.empty() &&
        (source.root->bindingKind == SemanticBindingKind::LocalVariable ||
         source.root->bindingKind == SemanticBindingKind::Parameter) &&
        source.root->type.kind != SemanticType::Reference &&
        source.root->valueState == ValueState::Available &&
        typeTraits(source.root->type).movable &&
        (source.root->variableDeclaration == nullptr ||
         !structuredBindingElements.contains(
             source.root->variableDeclaration)) &&
        unavailableProjectedState(source, true) == nullptr) {
      diagnostic.hints.emplace_back(
          "Transfer ownership explicitly with std::move(owner) if the "
          "original binding is no longer needed.");
    }
    diagnostic.hints.emplace_back(
        "For an independent value, use an explicit clone operation if the "
        "type provides one.");
  }
  const auto dependentValueTraits = retainDependentTextInitializer(
      declaration, inferredType, declaration.initializer(),
      !local || declaration.isThreadLocal(), false);
  if (!type.reference && !rangeOwnerReference && declaration.initializer() &&
      (containsBorrowedState(inferredType) || ownerDependentText ||
       ownerDependentValue || dependentValueTraits.has_value())) {
    validateStoredBorrowInitialization(inferredType, declaration.initializer());
  }

  const AccessMode access =
      declaration.isMutable() ? AccessMode::Mutable : AccessMode::ReadOnly;
  // A nongeneric member of a generic class can also acquire the type of
  // an inferred local only when the concrete owner is instantiated.
  const bool instanceDependentType =
      local && !instanceAnalysisActive && declaration.initializer() &&
      inferredType == SemanticType::Unknown &&
      diagnostics.size() == declarationDiagnosticStart &&
      ((currentFunctionDeclaration &&
        !genericParametersFor(*currentFunctionDeclaration).empty()) ||
       (currentClass && !classInfo(*currentClass).genericParameters.empty()));
  const SymbolId symbol = recordBindingOccurrence(
      declaration.name(), inferredType, declaration.isMutable(),
      local ? SemanticBindingKind::LocalVariable
            : SemanticBindingKind::GlobalVariable,
      false, false, instanceDependentType);
  // A trusted preamble holds this body's diagnostics until the body is
  // requested. A local recovered after a real error belongs to that same
  // exact declaration; it is still available for editor queries.
  if (buildingPreamble && local && !instanceAnalysisActive &&
      currentFunctionDeclaration && inferredType == SemanticType::Unknown &&
      !instanceDependentType &&
      hasErrorDiagnostics(
          std::span(diagnostics).subspan(declarationDiagnosticStart)) &&
      reachableDeferrable(*currentFunctionDeclaration))
    semanticModel.recordPreambleRecoveryLocal(symbol,
                                              *currentFunctionDeclaration);
  attachDeclarationDocumentation(symbol, declaration);
  const std::optional<ConstantValue> constant =
      constexprBindingValue(declaration, inferredType,
                            diagnostics.size() == declarationDiagnosticStart &&
                                initializerAssignable);
  BindingInfo info = bindingInfo(inferredType, access);
  if (ownerDependentText || ownerDependentValue) {
    info.traits = initializerInfo->traits;
  } else if (dependentValueTraits) {
    info.traits = *dependentValueTraits;
  }
  info.symbol = symbol;
  info.constant = constant;
  semanticModel.record(declaration, std::move(info));
  if (!type.name.last().generated) {
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(type.name.last()),
         .kind = SemanticOccurrenceKind::InferredType,
         .symbol = symbol,
         .name = type.name.last().lexeme,
         .type = inferredType,
         .traits =
             ownerDependentText || ownerDependentValue
                 ? initializerInfo->traits
                 : dependentValueTraits.value_or(typeTraits(inferredType)),
         .access = access,
         .mutableBinding = declaration.isMutable()});
  }
  const auto rawOrigins = inferredType.kind == SemanticType::RawPointer
                              ? rawPointerOrigins(declaration.initializer())
                              : std::vector<RawPointerOrigin>{};
  const auto rawFields = inferredType.kind != SemanticType::RawPointer
                             ? rawPointerFields(declaration.initializer().get())
                             : std::vector<ProjectedRawPointerOrigins>{};
  if (!predeclaredVariables.contains(&declaration)) {
    if (local) {
      declare(declaration.name(), inferredType, declaration.isMutable(),
              SemanticBindingKind::LocalVariable, &declaration, nullptr,
              constant);
    } else {
      declareNamespaceSymbol(currentNamespace, declaration.name(), inferredType,
                             declaration.isMutable(), false, 0, &declaration,
                             constant);
    }
  }
  if (auto *target = resolveMutable(declaration.name())) {
    target->recoveryCause.reset();
    if (inferredType == SemanticType::Unknown && declaration.initializer()) {
      const auto cause =
          requestSession.recoveryCauses.find(declaration.initializer().get());
      if (cause != requestSession.recoveryCauses.end())
        target->recoveryCause = cause->second;
    }
    target->rawPointerOrigins = rawOrigins;
    target->rawPointerFields = rawFields;
    if (local && target->type.kind != SemanticType::Reference &&
        inferredType == initializerType) {
      const auto complete = retainedValueBorrowDependencySet(
          inferredType, declaration.initializer());
      if (complete)
        target->completeBorrowSet = complete;
    }
  }
  const bool retainedReference = (type.reference || rangeOwnerReference) &&
                                 !isDirectOwnerType(initializerType);
  const bool retainedStoredValue =
      !type.reference && !rangeOwnerReference &&
      (containsBorrowedState(inferredType) || ownerDependentText ||
       ownerDependentValue || dependentValueTraits.has_value());
  const auto *rangeIteratorCall =
      declaration.isRangeIterator() && declaration.initializer()
          ? exprAs<Call>(declaration.initializer().get())
          : nullptr;
  const ResolvedCallInfo *rangeIteratorResolution =
      rangeIteratorCall == nullptr ? nullptr
                                   : semanticModel.findCall(*rangeIteratorCall);
  const bool retainedSymbolicRangeIterator =
      inferredType.kind == SemanticType::TypeParameter &&
      rangeIteratorResolution != nullptr &&
      rangeIteratorResolution->borrowOrigin != BorrowOriginKind::None;
  if (local && declaration.initializer() &&
      (retainedReference || retainedStoredValue ||
       retainedSymbolicRangeIterator)) {
    recordRetainedBorrow(declaration, declaration.initializer());
  }
  if (local &&
      (ownerDependentText || viewsOwnerText(declaration.initializer().get())))
    if (Symbol *declared = resolveMutable(declaration.name());
        declared != nullptr && localTextView(*declared))
      declared->viewsOwnerText = !declared->retainsDependency;
  if (local && !declaration.isThreadLocal())
    recordCapturedTextCarriers(declaration);
}

} // namespace lang
