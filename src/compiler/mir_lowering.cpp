#include "gti/mir_lowering.h"
#include "gti/mir_editor.h"
#include "gti/mir_effects.h"
#include "gti/mir_verifier.h"
#include "mir_carrier_flow.h"
#include "mir_lowering_rounds.h"
#include "mir_source_debug.h"
#include "mir_verification_session.h"
#include "mir_verification_support.h"

#include <llvm/Support/thread.h>

#include <atomic>
#include <exception>
#include <utility>

namespace lang {

SourceDebugRecord<MirSourceDebugTables>
mir_detail::describeHirSourceDebug(const HirBody &body) {
  SourceDebugRecord<MirSourceDebugTables> result;
  result.collection = body.sourceDebug.collection;
  if (!body.sourceDebug.tables)
    return result;
  result.tables = std::make_unique<MirSourceDebugTables>();
  auto &tables = *result.tables;
  const auto &input = *body.sourceDebug.tables;
  tables.domain = input.domain;
  const auto append = [&](const auto &region) {
    const auto scopeOffset = tables.scopes.size();
    const auto localOffset = tables.locals.size();
    for (auto scope : region.sourceFacts().scopes) {
      scope.id += scopeOffset;
      if (scope.parent)
        scope.parent += scopeOffset;
      tables.scopes.push_back(std::move(scope));
    }
    for (auto local : region.locals) {
      local.id += localOffset;
      local.scope += scopeOffset;
      tables.locals.push_back({.declaration = std::move(local)});
    }
    for (auto statement : region.statements) {
      statement.scope += scopeOffset;
      tables.statements.push_back(std::move(statement));
    }
    for (auto value : region.values) {
      value.scope += scopeOffset;
      tables.values.push_back(std::move(value));
    }
  };
  append(input);
  for (const auto &region : input.initializers)
    append(region);
  return result;
}

bool mir_detail::sourceDebugMatchesHir(const HirBody &source,
                                       const MirBody &body) {
  if (!isValidSourceDebugRecord(source.sourceDebug) ||
      !isValidSourceDebugRecord(body.sourceDebug) ||
      source.placeDomain != body.placeDomain)
    return false;
  const auto expected = describeHirSourceDebug(source);
  if (expected.collection != body.sourceDebug.collection ||
      static_cast<bool>(expected.tables) !=
          static_cast<bool>(body.sourceDebug.tables))
    return false;
  if (!expected.tables)
    return true;
  const auto &wanted = *expected.tables;
  const auto &actual = *body.sourceDebug.tables;
  if (actual.domain != wanted.domain || actual.scopes != wanted.scopes ||
      actual.statements != wanted.statements ||
      actual.values != wanted.values ||
      actual.locals.size() != wanted.locals.size())
    return false;
  if (actual.valueEvents != deriveMirSourceValueEvents(body))
    return false;
  for (std::size_t i = 0; i < wanted.locals.size(); ++i)
    if (actual.locals[i].declaration != wanted.locals[i].declaration)
      return false;
  return true;
}

namespace {

[[nodiscard]] std::optional<MirCAbiRecordLayout>
lowerCAbiRecordLayout(const HirClassInstance &instance) {
  if (!instance.cAbiLayout) {
    return std::nullopt;
  }
  MirCAbiRecordLayout result{.sizeBytes = instance.cAbiLayout->sizeBytes,
                             .abiAlignmentBytes =
                                 instance.cAbiLayout->abiAlignmentBytes};
  result.fields.reserve(instance.cAbiLayout->fields.size());
  for (const CAbiRecordFieldLayout &field : instance.cAbiLayout->fields) {
    const auto source =
        std::find_if(instance.fields.begin(), instance.fields.end(),
                     [&](const HirClassField &candidate) {
                       return candidate.declaration == field.declaration;
                     });
    result.fields.push_back(
        {.field = source == instance.fields.end() ? 0 : source->info.symbol,
         .type = field.type,
         .offsetBytes = field.offsetBytes,
         .sizeBytes = field.sizeBytes,
         .abiAlignmentBytes = field.abiAlignmentBytes});
  }
  return result;
}

[[nodiscard]] std::optional<MirUnionLayout>
lowerUnionLayout(const HirClassInstance &instance) {
  if (!instance.unionLayout) {
    return std::nullopt;
  }
  MirUnionLayout result{.sizeBytes = instance.unionLayout->sizeBytes,
                        .abiAlignmentBytes =
                            instance.unionLayout->abiAlignmentBytes};
  result.fields.reserve(instance.unionLayout->fields.size());
  for (const UnionFieldLayout &field : instance.unionLayout->fields) {
    const auto source =
        std::find_if(instance.fields.begin(), instance.fields.end(),
                     [&](const HirClassField &candidate) {
                       return candidate.declaration == field.declaration;
                     });
    result.fields.push_back(
        {.field = source == instance.fields.end() ? 0 : source->info.symbol,
         .type = field.type,
         .sizeBytes = field.sizeBytes,
         .abiAlignmentBytes = field.abiAlignmentBytes});
  }
  return result;
}

[[nodiscard]] bool compilerTrustedSourceUnit(const HirProgram &program,
                                             SourceUnitId sourceUnit) {
  const auto &units = program.analysisSeal().sourceGraph.units;
  const auto found =
      std::find_if(units.begin(), units.end(),
                   [&](const auto &unit) { return unit.id == sourceUnit; });
  return found != units.end() && found->role != SourceUnitRole::Application;
}

[[nodiscard]] bool compilerTrustedSourcePath(const HirProgram &program,
                                             std::string_view sourcePath) {
  const auto &units = program.analysisSeal().sourceGraph.units;
  const auto found =
      std::find_if(units.begin(), units.end(),
                   [&](const auto &unit) { return unit.path == sourcePath; });
  return found != units.end() && found->role != SourceUnitRole::Application;
}

bool exactDefinedFailureSummaries(const MirDefinedFailureEffects &effects,
                                  const MirProgram &program) {
  const auto matches = [](const auto &flags, const auto &rows) {
    return std::ranges::equal(
        flags, rows, {}, std::identity{},
        [](const auto &row) { return row.mayRaiseDefinedFailure; });
  };
  return matches(effects.functions, program.functionInstances()) &&
         matches(effects.constructors, program.constructorInstances()) &&
         matches(effects.destructors, program.destructorInstances());
}

// A site's compact identity depends on all the sites included in an artifact.
// Resolve each retained instruction's original descriptor in the new table.
bool rebindFailureSites(MirProgram &program, const FailureMetadata &metadata) {
  for (const auto address : enumerateMirBodyAddresses(program)) {
    auto *body = findMirBody(program, address);
    if (!body)
      return false;
    for (auto &block : body->blocks) {
      for (auto &instruction : block.instructions) {
        const auto &origins = instruction.definedFailure.localOrigins;
        if (origins.size() != instruction.localFailureSites.size())
          return false;
        for (std::size_t i = 0; i < origins.size(); ++i) {
          const auto site = metadata.siteFor(origins[i]);
          if (!site)
            return false;
          instruction.localFailureSites[i] = *site;
        }
        if (instruction.callerLocation) {
          const auto site = metadata.callerSiteFor(*instruction.callerLocation);
          if (!site)
            return false;
          instruction.callerLocationSite = *site;
        }
      }
    }
  }
  return true;
}

} // namespace

thread_local bool MirLowerer::shareExitCleanup_ = true;
thread_local MirCleanupSharingStatistics MirLowerer::cleanupSharingStatistics_;

void MirLowerer::setShareExitCleanup(bool enabled) {
  shareExitCleanup_ = enabled;
}

bool MirLowerer::shareExitCleanup() { return shareExitCleanup_; }

const MirCleanupSharingStatistics &MirLowerer::cleanupSharingStatistics() {
  return cleanupSharingStatistics_;
}

void MirLowerer::resetCleanupSharingStatistics() {
  cleanupSharingStatistics_ = {};
}

std::optional<MirProgram>
MirLowerer::takeReachablePrefix(MirProgram &&program,
                                const HirProgram &reachable,
                                const FailureMetadata &metadata) const {
  if (!program.valid() || !reachable.valid() ||
      program.semanticSnapshot() != reachable.analysisSeal().programSnapshot)
    return std::nullopt;
  // HIR captures executable roots before adding unreachable application
  // instances. Every retained body and concrete instance has its original ID.
  const auto trim = [](auto &rows, std::size_t count) {
    if (count > rows.size())
      return false;
    rows.resize(count);
    return true;
  };
  const auto payloads =
      std::ranges::count_if(reachable.enumDeclarations(),
                            [](const HirEnum &row) { return row.payload; });
  if (!trim(program.integralEnums_,
            reachable.enumDeclarations().size() - payloads) ||
      !trim(program.payloadEnums_, payloads) ||
      !trim(program.classes, reachable.classInstances().size()) ||
      !trim(program.functions, reachable.functionInstances().size()) ||
      !trim(program.nativeCallbacks,
            reachable.nativeCallbackAdapters().size()) ||
      !trim(program.threadTasks, reachable.threadTaskAdapters().size()) ||
      !trim(program.constructors, reachable.constructorInstances().size()) ||
      !trim(program.destructors, reachable.destructorInstances().size()) ||
      !trim(program.lambdas, reachable.lambdaInstances().size()))
    return std::nullopt;
  std::erase_if(program.noAmbientStorageImports_,
                [&](auto id) { return id > program.functions.size(); });

  // The hosted wrapper's domain and native-thread startup depend on the final
  // set of bodies. Reconstruct it against that exact domain and metadata.
  program.hostedStartupBody.reset();
  program.hostedStartupPlan_.reset();
  if (program.failureMetadata_ != metadata) {
    if (!rebindFailureSites(program, metadata))
      return std::nullopt;
    program.failureMetadata_ = metadata;
  }
  if (!lowerHostedStartup(reachable, metadata, program))
    return std::nullopt;

  // Recompute the failure fixed point and reverify all borrow, storage,
  // cleanup and whole-program contracts in the final closed world. A
  // changed proof input can always fall back to ordinary reachable lowering.
  mir_detail::discardRecentMirVerifications();
  {
    MirCarrierAnalysis analysis(program);
    const MirCarrierAnalysisScope scope(analysis);
    if (!exactDefinedFailureSummaries(deriveMirDefinedFailureEffects(program),
                                      program) ||
        !verifyMirProgram(program, requiredMirVerificationComponents,
                          verification)
             .valid())
      return std::nullopt;
  }
  return std::move(program);
}

MirLoweringResult
MirLowerer::lower(const HirProgram &source,
                  const FailureMetadata &failureMetadata) const {
  return lower(source, failureMetadata, ProofRetention::Remember);
}

MirLoweringResult
MirLowerer::lowerForDiagnostics(const HirProgram &source,
                                const FailureMetadata &failureMetadata) const {
  return lower(source, failureMetadata, ProofRetention::Discard);
}

MirLoweringResult MirLowerer::lower(const HirProgram &source,
                                    const FailureMetadata &failureMetadata,
                                    ProofRetention retention) const {
  mir_detail::discardRecentMirVerifications();
  MirLoweringResult result = lowerVerified(source, failureMetadata, retention);
  if (result.valid()) {
    return result;
  }
  // Program verification also reads each body's lowered cleanup. Should a
  // shared schedule ever fail it, lower the program again in its established
  // forms: first with every normal exit destroying its own owners, then with
  // one cleanup chain per failure edge as well.
  struct Unshared {
    bool &flag;
    const bool previous;
    explicit Unshared(bool &flag) : flag(flag), previous(flag) { flag = false; }
    ~Unshared() { flag = previous; }
    Unshared(const Unshared &) = delete;
    Unshared &operator=(const Unshared &) = delete;
  };
  if (shareExitCleanup_) {
    ++cleanupSharingStatistics_.exitSharingProgramFallbacks;
    const Unshared unsharedExits(shareExitCleanup_);
    result = lowerVerified(source, failureMetadata, retention);
    if (result.valid() || !shareFailureCleanup_) {
      return result;
    }
    const Unshared unsharedFailureCleanup(shareFailureCleanup_);
    return lowerVerified(source, failureMetadata, retention);
  }
  if (!shareFailureCleanup_) {
    return result;
  }
  const Unshared unsharedFailureCleanup(shareFailureCleanup_);
  return lowerVerified(source, failureMetadata, retention);
}

MirVerificationResult mir_detail::LoweringRounds::verifyProvisional(
    const MirProgram &program, VerificationSession *session) const {
  // Workers checked each completed body against the immutable seed. Only
  // whole-program equality permits borrowing those proofs for this snapshot.
  const VerificationSession::LoweringProofs proofs{program, checkedFunctions};
  const VerificationSession::ProofScope proofScope(previous ? session : nullptr,
                                                   proofs);
  // This construction snapshot never reaches the optimizer. Run all program
  // checks without retaining another copy in the whole-program cache.
  return verifyMirProgramWithVerifiedBodies(program, nullptr, session);
}

MirLoweringResult
MirLowerer::lowerVerified(const HirProgram &source,
                          const FailureMetadata &failureMetadata,
                          ProofRetention retention) const {
  mir_detail::LoweringRounds rounds;
  auto *reuse = verification ? &rounds : nullptr;
  if (reuse)
    for (const auto &instance : source.functionInstances())
      rounds.dependencies.try_emplace(mir_detail::LoweringRounds::Address{
          MirBodyKind::Function, instance.id});
  MirLoweringResult seed = lowerProgram(
      source, failureMetadata, MirDefinedFailureEffects{}, false, nullptr);
  // Borrow publication in the seed may be incomplete: callees have not yet
  // supplied retaining effects, so a copied container element can still name
  // its physical accessor instead of its external contents. Such a seed is
  // never executable. Let the rebuild consume its conservative transfer
  // shapes, then require both body and whole-program verification below.
  // Source and failure metadata errors cannot be repaired by this rebuild.
  if (!source.valid() || !verifyFailureMetadata(failureMetadata).valid())
    return seed;
  // The initial bodies supply storage-transfer shapes, not executable borrow
  // authority. Rebuild their caller scopes before checking the whole program:
  // the initial pass cannot retain a call's inputs before its callee exists.
  // Verification below reconstructs effects from the rebuilt program and
  // checks every lifetime; an unchecked seed never becomes executable MIR.
  MirLoweringResult provisional;
  std::unique_ptr<MirCarrierAnalysis> provisionalAnalysis;
  {
    // Hosted entry metadata is published with the startup plan in the final
    // rounds. The provisional snapshot can therefore be verified in place.
    MirCarrierAnalysis seedAnalysis(seed.program);
    if (reuse)
      rounds.checkedFunctions.resize(source.functionInstances().size());
    provisional =
        lowerProgram(source, failureMetadata, MirDefinedFailureEffects{}, false,
                     reuse, &seed.program, &seedAnalysis);
    if (!provisional.valid())
      return provisional;
    provisionalAnalysis =
        MirCarrierAnalysis::reusingUnchanged(provisional.program, seedAnalysis);
  }
  if (reuse && seed.program == provisional.program)
    rounds.previous = &seed.program;
  else
    seed = {};

  const auto provisionalProof = [&] {
    const MirCarrierAnalysisScope scope(*provisionalAnalysis);
    return rounds.verifyProvisional(provisional.program, verification);
  }();
  rounds.checkedFunctions.clear();
  if (!provisionalProof.valid()) {
    for (const auto &error : provisionalProof.errors)
      provisional.errors.push_back({.body = {error.bodyKind, error.owner},
                                    .block = error.block,
                                    .instruction = error.instruction,
                                    .message = error.message,
                                    .borrow = error.borrow});
    provisional.program.valid_ = false;
    return provisional;
  }
  // A function-level proof reads the lowered shape, and lowering with a
  // proved-false callee or destructor removes the failure edges that hid the
  // next proof. Re-lower until the derived result is its own fixed point.
  // Effects only ever move from conservative true toward proved false, so this
  // terminates; the bound keeps a non-converging program fail-closed below.
  constexpr int maximumEffectRounds = 8;
  // Retaining transfers come from independently verified source MIR, never
  // from unchecked declaration hints. Reuse that conservative shape while
  // failure cleanup is refined; source function identities remain fixed.
  MirDefinedFailureEffects effects = [&] {
    const MirCarrierAnalysisScope scope(*provisionalAnalysis);
    return deriveMirDefinedFailureEffects(provisional.program);
  }();
  MirLoweringResult result =
      lowerProgram(source, failureMetadata, effects, true, reuse,
                   &provisional.program, provisionalAnalysis.get());
  if (rounds.previous) {
    rounds.previous = nullptr;
    seed = {};
  }
  // The final program's effects and its verification share one analysis
  // session. A session never outlives the program contents it read.
  // Functions whose bodies and reached bodies the rounds left unchanged keep
  // the provisional program's converged call summaries.
  struct ScopedAnalysis {
    std::unique_ptr<MirCarrierAnalysis> analysis;
    MirCarrierAnalysisScope scope;
    ScopedAnalysis(const MirProgram &program, const MirCarrierAnalysis &donor)
        : analysis(MirCarrierAnalysis::reusingUnchanged(program, donor)),
          scope(*analysis) {}
  };
  auto resultAnalysis =
      std::make_unique<ScopedAnalysis>(result.program, *provisionalAnalysis);
  MirDefinedFailureEffects finalEffects =
      deriveMirDefinedFailureEffects(result.program);
  for (int round = 0; round < maximumEffectRounds && effects != finalEffects;
       ++round) {
    effects = finalEffects;
    resultAnalysis.reset();
    if (reuse)
      rounds.previous = &result.program;
    else
      result = {};
    result = lowerProgram(source, failureMetadata, effects, true, reuse,
                          &provisional.program, provisionalAnalysis.get());
    resultAnalysis =
        std::make_unique<ScopedAnalysis>(result.program, *provisionalAnalysis);
    finalEffects = deriveMirDefinedFailureEffects(result.program);
  }
  provisionalAnalysis.reset();
  provisional = {};
  const bool exactSummaries =
      effects == finalEffects &&
      exactDefinedFailureSummaries(effects, result.program);
  const auto verifyResult = [&] {
    if (retention == ProofRetention::Discard)
      return mir_detail::verifyMirProgramWithVerifiedBodies(
          result.program, nullptr, verification);
    return verifyMirProgram(result.program, requiredMirVerificationComponents,
                            verification);
  };
  result.program.valid_ =
      result.program.valid_ && exactSummaries && verifyResult().valid();
  resultAnalysis.reset();
  return result;
}

MirLoweringResult MirLowerer::lowerProgram(
    const HirProgram &source, const FailureMetadata &failureMetadata,
    const MirDefinedFailureEffects &definedFailureEffects,
    bool includeHostedStartup, mir_detail::LoweringRounds *rounds,
    const MirProgram *retainingProgram,
    MirCarrierAnalysis *sharedRetainingAnalysis) const {
  // Calls are interpreted against the previous, immutable MIR snapshot, never
  // the output program being assembled by this lowering pass. Rounds over
  // one snapshot share its analysis and call summaries.
  std::unique_ptr<MirCarrierAnalysis> ownRetainingAnalysis;
  if (retainingProgram &&
      (!sharedRetainingAnalysis ||
       &sharedRetainingAnalysis->program() != retainingProgram))
    ownRetainingAnalysis =
        std::make_unique<MirCarrierAnalysis>(*retainingProgram);
  MirCarrierAnalysis *const retainingAnalysis =
      ownRetainingAnalysis ? ownRetainingAnalysis.get()
      : retainingProgram   ? sharedRetainingAnalysis
                           : nullptr;
  MirLoweringResult result;
  if (!source.valid()) {
    result.program.valid_ = false;
    return result;
  }

  bool valid = verifyFailureMetadata(failureMetadata).valid();
  result.program.sourceDebugProfile_ = source.sourceDebugProfile();
  result.program.executionProfile_ = source.executionProfile();
  result.program.programKind_ = source.programKind();
  result.program.foreignStorage_ = source.foreignStorageDeclarations();
  result.program.target_ = source.analysisSeal().target;
  result.program.semanticSnapshot_ = source.analysisSeal().programSnapshot;
  result.program.nativeObjectLayout_ = source.requiresNativeObjectLayout();
  result.program.failureMetadata_ = failureMetadata;
  for (const HirEnum &enumeration : source.enumDeclarations()) {
    if (!enumeration.payload) {
      result.program.integralEnums_.push_back(
          {.declaration = enumeration.declaration,
           .type = enumeration.type,
           .sourceUnit = enumeration.sourceUnit,
           .underlyingType = enumeration.underlyingType});
      continue;
    }
    MirPayloadEnum lowered{.declaration = enumeration.declaration,
                           .sourceUnit = enumeration.sourceUnit,
                           .type = enumeration.type,
                           .traits = enumeration.traits,
                           .requiresActiveCleanup =
                               enumeration.requiresActiveCleanup};
    lowered.variants.reserve(enumeration.enumerators.size());
    for (const HirEnumerator &variant : enumeration.enumerators) {
      lowered.variants.push_back({.variantIndex = variant.variantIndex,
                                  .payloadTypes = variant.payloadTypes,
                                  .payloadSymbols = variant.payloadSymbols,
                                  .payloadRequiresActiveCleanup =
                                      variant.payloadRequiresActiveCleanup});
    }
    result.program.payloadEnums_.push_back(std::move(lowered));
  }
  // Failure-effect bootstrapping still verifies exact storage identities and
  // initializer effects. Retain the real module in every round: an empty
  // provisional module would turn owning global receivers into unproved
  // dynamic calls, even when their declaration fixes the complete type.
  // Only the hosted entry wrapper waits for the derived failure contracts.
  result.program.moduleBody = lowerBody(
      rounds, source, failureMetadata, source.module(), MirBodyKind::Module,
      SemanticType::Void, {}, definedFailureEffects, retainingProgram,
      retainingAnalysis, valid, result.errors, 0, false, nullptr, nullptr,
      nullptr, nullptr, &source.programInitializationPlan(),
      &result.program.programInitialization);

  result.program.classes.reserve(source.classInstances().size());
  for (const HirClassInstance &instance : source.classInstances()) {
    MirClassInstance lowered{
        .id = instance.id,
        .sourceUnit = instance.sourceUnit,
        .declaration = instance.declaration,
        .type = instance.type,
        .traits = instance.traits,
        .transferPolicy = instance.transferPolicy,
        .sharePolicy = instance.sharePolicy,
        .transferCondition = instance.transferCondition,
        .shareCondition = instance.shareCondition,
        .compilerCapability = instance.compilerCapability,
        .syntaxKind = instance.syntaxKind,
        .lifecycleBoundBorrowCarrier = instance.lifecycleBoundBorrowCarrier,
        .mutexGuardBorrowCarrier = instance.mutexGuardBorrowCarrier,
        .kind = instance.kind,
        .bases = instance.bases,
        .structuralBases = instance.bases,
        .virtualDispatch = instance.virtualDispatch,
        .abstract = instance.abstract,
        .polymorphic = instance.polymorphic,
        .cAbiRecord = instance.cAbiRecord,
        .cOpaqueHandle = instance.cOpaqueHandle,
        .cAbiLayout = lowerCAbiRecordLayout(instance),
        .unionLayout = lowerUnionLayout(instance),
        .defaultConstructor = instance.defaultConstructor,
        .generatedDefaultRequiresSchedule =
            instance.generatedDefaultRequiresSchedule,
        .copyConstructor = instance.copyConstructor,
        .moveConstructor = instance.moveConstructor,
        .copyAssignment = instance.copyAssignment,
        .moveAssignment = instance.moveAssignment,
        .destructorStatus = instance.destructorStatus,
        .destructor = instance.destructor,
        .requiresActiveDropState = instance.requiresActiveDropState,
        .inactiveDropPointerField = instance.inactiveDropPointerField,
        .requiresActiveCleanup = instance.requiresActiveCleanup};
    lowered.fields.reserve(instance.fields.size());
    for (const HirClassTypeAlias &alias : instance.typeAliases)
      lowered.typeAliases.push_back(
          {.declaration = alias.declaration, .type = alias.type});
    for (const HirClassField &field : instance.fields) {
      lowered.declaredFields.push_back(
          {.field = field.binding,
           .symbol = field.info.symbol,
           .type = field.info.type,
           .access = field.info.access,
           .dropKind = field.info.traits.drop,
           .requiresActiveCleanup = field.requiresActiveCleanup});
      if (field.info.traits.drop != DropKind::Lexical) {
        continue;
      }
      lowered.fields.push_back(
          {.field = field.binding,
           .symbol = field.info.symbol,
           .type = field.info.type,
           .dropKind = field.info.traits.drop,
           .requiresActiveCleanup = field.requiresActiveCleanup});
    }
    lowered.fieldInitializers =
        lowerBody(rounds, source, failureMetadata, instance.fieldInitializers,
                  MirBodyKind::FieldInitializers, SemanticType::Void, {},
                  definedFailureEffects, retainingProgram, retainingAnalysis,
                  valid, result.errors, instance.id, false, nullptr, nullptr,
                  nullptr, nullptr, nullptr, nullptr,
                  compilerTrustedSourceUnit(source, instance.sourceUnit));
    lowered.staticFieldInitializers = lowerBody(
        rounds, source, failureMetadata, instance.staticFieldInitializers,
        MirBodyKind::StaticFieldInitializers, SemanticType::Void, {},
        definedFailureEffects, retainingProgram, retainingAnalysis, valid,
        result.errors, instance.id, false, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr,
        compilerTrustedSourceUnit(source, instance.sourceUnit));
    for (auto field = instance.fields.rbegin(); field != instance.fields.rend();
         ++field) {
      if (field->info.traits.drop == DropKind::Lexical) {
        lowered.fieldDropOrder.push_back(
            {.field = field->binding,
             .symbol = field->info.symbol,
             .type = field->info.type,
             .requiresActiveCleanup = field->requiresActiveCleanup});
      }
    }
    result.program.classes.push_back(std::move(lowered));
  }

  const auto &functions = source.functionInstances();
  const auto lowerFunction = [&](std::size_t index,
                                 MirCarrierAnalysis *analysis, bool &bodyValid,
                                 std::vector<MirLoweringError> &errors) {
    const auto &instance = functions[index];
    // An instance whose body HIR omitted (see `HirFunctionInstance::
    // bodyOmitted`) lowers as a signature-only declaration: its MIR body is
    // the canonical bodyless skeleton over its parameter bindings, and its
    // callers are checked against the signature contract recorded on the
    // instance. The body lowerer recognises a bodyless definition by its
    // missing source, so it lowers a copy without one. Body-derived program
    // summaries (defined-failure effects, persistent-storage access) treat
    // such a declaration conservatively, as every declaration.
    std::optional<HirFunctionInstance> signatureOnly;
    if (instance.bodyOmitted) {
      signatureOnly = instance;
      signatureOnly->source = nullptr;
    }
    const bool implicitZeroReturn = !instance.owner &&
                                    instance.source != nullptr &&
                                    instance.source->name().lexeme == "main";
    result.program.functions[index].body = lowerBody(
        rounds, source, failureMetadata, instance.body, MirBodyKind::Function,
        instance.returnType, {}, definedFailureEffects, retainingProgram,
        analysis, bodyValid, errors, instance.id, implicitZeroReturn, nullptr,
        signatureOnly ? &*signatureOnly : &instance, nullptr, nullptr, nullptr,
        nullptr, compilerTrustedSourceUnit(source, instance.sourceUnit));
  };
  // Class metadata, signatures and imports are published in HIR order. Only
  // dense owner IDs give each worker exclusive access to a previous-round
  // body and to its own callee-effect dependency list.
  unsigned workers =
      functions.size() < 64 ? 1u : std::clamp(functionJobs, 1u, 4u);
  result.program.functions.reserve(functions.size());
  for (const HirFunctionInstance &instance : functions) {
    if (instance.id != result.program.functions.size() + 1)
      workers = 1;
    if (instance.source && !instance.source->body() && !instance.bodyOmitted &&
        instance.linkage == LanguageLinkage::Gti) {
      const auto &units = source.analysisSeal().sourceGraph.units;
      const auto unit = std::ranges::find(units, instance.sourceUnit,
                                          &SemanticSourceUnitSeal::id);
      if (unit != units.end() && unit->compiledScalarInterface &&
          std::ranges::binary_search(unit->noAmbientStorageDeclarations,
                                     instance.source->name().position))
        result.program.noAmbientStorageImports_.insert(instance.id);
    }
    std::vector<MirCallableParameter> callableParameters;
    callableParameters.reserve(instance.callableParameters.size());
    for (const HirCallableParameter &parameter : instance.callableParameters) {
      MirCallableParameter lowered{.parameterIndex = parameter.parameterIndex,
                                   .callableType = parameter.callableType,
                                   .access = parameter.access,
                                   .boundary = parameter.boundary,
                                   .ownedTransport = parameter.ownedTransport};
      lowered.signatures.reserve(parameter.signatures.size());
      for (const HirCallableSignature &signature : parameter.signatures) {
        lowered.signatures.push_back(
            {.returnType = signature.returnType,
             .parameterTypes = signature.parameterTypes,
             .requiredCapability = signature.requiredCapability,
             .selectedCapability = signature.selectedCapability,
             .functionTarget = signature.functionTarget,
             .lambdaTarget = signature.lambdaTarget,
             .nativeCalleeType = signature.nativeCalleeType});
      }
      lowered.forwardings.reserve(parameter.forwardings.size());
      for (const HirCallableForwarding &forwarding : parameter.forwardings) {
        lowered.forwardings.push_back(
            {.parameterIndex = forwarding.parameterIndex,
             .functionTarget = forwarding.functionTarget});
      }
      callableParameters.emplace_back(std::move(lowered));
    }
    // Publish the entry and its argument adapter together with hosted startup.
    // Preserve an orphan adapter on a non-entry for the verifier to reject.
    const bool deferEntry =
        !includeHostedStartup && instance.entryKind != ProgramEntryKind::None;
    result.program.functions.push_back(
        {.id = instance.id,
         .declaration = instance.declaration,
         .typeArguments = instance.typeArguments,
         .valueArguments = instance.valueArguments,
         .owner = instance.owner,
         .returnType = instance.returnType,
         .parameterTypes = instance.parameterTypes,
         .ownerlessTextParameters = instance.ownerlessTextParameters,
         .ownerlessTextFields = instance.ownerlessTextFields,
         .publishedTextFields = instance.publishedTextFields,
         .dependentTextReturn = instance.dependentTextReturn,
         .parameterBindings = instance.parameterBindings,
         .entryKind = deferEntry ? ProgramEntryKind::None : instance.entryKind,
         .entryArgumentAppendTarget =
             deferEntry ? std::nullopt : instance.entryArgumentAppendTarget,
         .staticMember = instance.staticMember,
         .receiverMutability = instance.source == nullptr
                                   ? ReceiverMutability::ReadOnly
                                   : instance.source->receiverMutability(),
         .overloadedOperator =
             instance.source == nullptr || !instance.source->operatorName()
                 ? std::nullopt
                 : std::optional{instance.source->operatorName()->kind},
         .constexprFunction = instance.constexprFunction,
         .proceduralFunction = instance.proceduralFunction,
         .requiresUnsafe = instance.requiresUnsafe,
         .neverReturns = instance.neverReturns,
         .tracksCaller = instance.tracksCaller,
         .codegenAttributes = instance.codegenAttributes,
         .cThreadOperation = instance.cThreadOperation,
         .threadConfinedCallback = instance.threadConfinedCallback,
         .processMemoryOperation = instance.processMemoryOperation,
         .returnBorrowOrigin = instance.returnBorrowOrigin,
         .explicitReturnBorrowOrigin = instance.explicitReturnBorrowOrigin,
         .returnBorrowParameter = instance.returnBorrowParameter,
         .returnBorrowAccess = instance.returnBorrowAccess,
         .returnBorrowParameters = instance.returnBorrowParameters,
         .returnBorrowFields = instance.returnBorrowFields,
         .completeReturnBorrow = instance.completeReturnBorrow,
         .returnBorrowPlace = instance.returnBorrowPlace,
         .restoresReferenceResult = instance.restoresReferenceResult,
         .restoredBorrowFields = instance.restoredBorrowFields,
         .ownedPointeeProjection = instance.ownedPointeeProjection,
         .linkage = instance.linkage,
         .externalSymbol = instance.externalSymbol,
         .cArrayCountParameter = instance.cArrayCountParameter,
         .virtualMethod = instance.virtualMethod,
         .pureVirtual = instance.pureVirtual,
         .overrideMethod = instance.overrideMethod,
         .virtualRoots = instance.virtualRoots,
         .callableParameters = std::move(callableParameters),
         .definitionKind =
             instance.source == nullptr || instance.bodyOmitted
                 ? MirFunctionInstance::DefinitionKind::Declaration
             : instance.source->runtimeBinding()
                 ? MirFunctionInstance::DefinitionKind::RuntimeBinding
             : instance.source->body() != nullptr
                 ? MirFunctionInstance::DefinitionKind::Source
                 : MirFunctionInstance::DefinitionKind::Declaration,
         .mayRaiseDefinedFailure =
             definedFailureEffects.functions.empty() || instance.id == 0 ||
             instance.id > definedFailureEffects.functions.size() ||
             definedFailureEffects.functions[instance.id - 1]});
  }
  if (peakFunctionWorkers)
    *peakFunctionWorkers = std::max<std::size_t>(*peakFunctionWorkers, workers);
  if (workers == 1) {
    for (std::size_t index = 0; index < functions.size(); ++index)
      lowerFunction(index, retainingAnalysis, valid, result.errors);
  } else {
    struct Completion {
      bool valid = true;
      std::vector<MirLoweringError> errors;
      MirCleanupSharingStatistics sharing;
      std::exception_ptr failure;
    };
    std::vector<Completion> completed(functions.size());
    // Carrier analyses own mutable flow caches and solver stacks. Copy only
    // converged summaries from the previous immutable snapshot, before
    // handing the original analysis to worker zero.
    std::vector<std::unique_ptr<MirCarrierAnalysis>> analyses(workers);
    if (retainingAnalysis)
      for (unsigned i = 1; i < workers; ++i)
        analyses[i] = std::make_unique<MirCarrierAnalysis>(
            retainingAnalysis->program(), *retainingAnalysis);
    const bool shareExits = shareExitCleanup_;
    const bool shareFailures = shareFailureCleanup_;
    std::atomic<std::size_t> next = 0;
    const auto run = [&](unsigned worker) {
      shareExitCleanup_ = shareExits;
      shareFailureCleanup_ = shareFailures;
      auto *analysis = worker ? analyses[worker].get() : retainingAnalysis;
      for (;;) {
        const auto index = next.fetch_add(1, std::memory_order_relaxed);
        if (index >= functions.size())
          break;
        auto &slot = completed[index];
        try {
          lowerFunction(index, analysis, slot.valid, slot.errors);
          slot.sharing = std::exchange(cleanupSharingStatistics_, {});
        } catch (...) {
          slot.failure = std::current_exception();
          break;
        }
      }
    };
    std::vector<llvm::thread> threads;
    threads.reserve(workers);
    const auto join = [&] {
      for (auto &thread : threads)
        thread.join();
    };
    try {
      for (unsigned i = 0; i < workers; ++i)
        threads.emplace_back(std::optional<unsigned>{8u << 20}, run, i);
    } catch (...) {
      join();
      throw;
    }
    join();
    // Lowering failures, diagnostics and fallback statistics follow the
    // exact serial order even when other workers finished first.
    for (auto &slot : completed) {
      if (slot.failure)
        std::rethrow_exception(slot.failure);
      valid = valid && slot.valid;
      for (auto &error : slot.errors)
        result.errors.push_back(std::move(error));
      auto &stats = cleanupSharingStatistics_;
      stats.exitSharingBodies += slot.sharing.exitSharingBodies;
      stats.exitSharingBodyFallbacks += slot.sharing.exitSharingBodyFallbacks;
      if (slot.sharing.exitSharingBodyFallbacks)
        stats.lastExitSharingBodyFallback =
            std::move(slot.sharing.lastExitSharingBodyFallback);
    }
  }

  if (const std::optional<HirEmbeddingPlan> &sourcePlan =
          source.embeddingPlan()) {
    MirEmbeddingPlan plan{.abiVersion = sourcePlan->abiVersion};
    plan.exports.reserve(sourcePlan->exports.size());
    for (const HirEmbeddingExport &selected : sourcePlan->exports) {
      const MirFunctionInstance *function =
          result.program.findFunctionInstance(selected.function);
      if (function == nullptr ||
          function->declaration != selected.semanticFunction ||
          function->returnType != selected.returnType ||
          function->parameterTypes != selected.parameterTypes) {
        valid = false;
        continue;
      }
      plan.exports.push_back({.declaration = selected.semanticFunction,
                              .function = selected.function,
                              .qualifiedName = selected.qualifiedName,
                              .symbol = selected.symbol,
                              .returnType = selected.returnType,
                              .parameterTypes = selected.parameterTypes,
                              .requestSource = selected.requestSource});
    }
    if (plan.exports.size() != sourcePlan->exports.size()) {
      valid = false;
    }
    result.program.embeddingPlan_ = std::move(plan);
  }

  result.program.nativeCallbacks.reserve(
      source.nativeCallbackAdapters().size());
  for (const HirNativeCallbackAdapter &adapter :
       source.nativeCallbackAdapters()) {
    const MirFunctionInstance *target =
        result.program.findFunctionInstance(adapter.target);
    if (target == nullptr) {
      valid = false;
      continue;
    }
    result.program.nativeCallbacks.push_back(
        {.id = adapter.id,
         .target = adapter.target,
         .type = adapter.type,
         .cThreadCallback = adapter.cThreadCallback,
         .targetMayRaiseDefinedFailure = target->mayRaiseDefinedFailure,
         .failurePolicy = MirNativeCallbackFailurePolicy::TerminateInvocation,
         .catchesNativeExceptions = true});
  }

  result.program.constructors.reserve(source.constructorInstances().size());
  for (const HirConstructorInstance &instance : source.constructorInstances()) {
    const MirClassInstance *constructorOwner =
        result.program.findClassInstance(instance.owner);
    // An omitted constructor body lowers as a declaration, as above.
    std::optional<HirConstructorInstance> signatureOnly;
    if (instance.bodyOmitted) {
      signatureOnly = instance;
      signatureOnly->source = nullptr;
    }
    std::vector<MirConstructorInitializer> initializers;
    initializers.reserve(instance.initializers.size());
    for (const HirConstructorInitializer &initializer : instance.initializers) {
      initializers.push_back(
          {.kind = initializer.kind,
           .targetType = initializer.targetType,
           .field = initializer.field,
           .base = initializer.base,
           .constructorTarget = initializer.constructorTarget,
           .arguments = initializer.arguments,
           .explicitArgumentCount = initializer.explicitArgumentCount,
           .storesReference = initializer.storesReference,
           .borrowAccess = initializer.borrowAccess,
           .generatedDefault = initializer.generatedDefault,
           .ownedParameter = initializer.ownedParameter});
    }
    result.program.constructors.push_back(
        {.codegenAttributes = instance.codegenAttributes,
         .id = instance.id,
         .owner = instance.owner,
         .constexprConstructor = instance.constexprConstructor,
         .requiresUnsafe = instance.requiresUnsafe,
         .generatedDefault = instance.generatedDefault,
         .typeArguments = instance.typeArguments,
         .valueArguments = instance.valueArguments,
         .parameterTypes = instance.parameterTypes,
         .parameterBindings = instance.parameterBindings,
         .borrowOrigin = instance.borrowOrigin,
         .borrowParameter = instance.borrowParameter,
         .borrowAccess = instance.borrowAccess,
         .borrowParameters = instance.borrowParameters,
         .completeBorrow = instance.completeBorrow,
         .definitionKind =
             !instance.bodyOmitted && (instance.generatedDefault ||
                                       (instance.source != nullptr &&
                                        instance.source->body() != nullptr))
                 ? MirDefinitionKind::Source
                 : MirDefinitionKind::Declaration,
         .mayRaiseDefinedFailure =
             definedFailureEffects.constructors.empty() || instance.id == 0 ||
             instance.id > definedFailureEffects.constructors.size() ||
             definedFailureEffects.constructors[instance.id - 1],
         .initializers = std::move(initializers),
         .body = lowerBody(
             rounds, source, failureMetadata, instance.body,
             MirBodyKind::Constructor, SemanticType::Void,
             instance.initializerValues, definedFailureEffects,
             retainingProgram, retainingAnalysis, valid, result.errors,
             instance.id, false, &instance.initializers, nullptr,
             signatureOnly ? &*signatureOnly : &instance, nullptr, nullptr,
             nullptr, compilerTrustedSourceUnit(source, instance.sourceUnit),
             constructorOwner)});
    auto &lowered = result.program.constructors.back();
    if (constructorOwner && constructorOwner->polymorphic &&
        lowered.definitionKind == MirDefinitionKind::Source) {
      const auto stateBase = std::find_if(
          constructorOwner->bases.begin(), constructorOwner->bases.end(),
          [](const auto &base) { return !base.interface; });
      if (stateBase == constructorOwner->bases.end()) {
        lowered.dispatchState =
            MirConstructorDispatchState{.activeClass = constructorOwner->id};
      } else {
        for (const auto &block : lowered.body.blocks)
          for (const auto &instruction : block.instructions) {
            const auto *place =
                instruction.destination
                    ? lowered.body.findPlace(*instruction.destination)
                    : nullptr;
            if (instruction.kind == MirInstructionKind::InitializeBase &&
                place && place->root == MirPlaceRootKind::This &&
                place->projections.size() == 1 &&
                place->projections.front().kind == MirProjectionKind::Base &&
                place->projections.front().selection == stateBase->instance)
              lowered.dispatchState = MirConstructorDispatchState{
                  .activeClass = constructorOwner->id,
                  .afterBaseInitialization = instruction.id};
          }
      }
    }
  }

  result.program.destructors.reserve(source.destructorInstances().size());
  for (const HirDestructorInstance &instance : source.destructorInstances()) {
    // An omitted destructor body is empty, which already lowers to the
    // bodyless skeleton; only its definition kind changes.
    result.program.destructors.push_back(
        {.codegenAttributes = instance.codegenAttributes,
         .id = instance.id,
         .owner = instance.owner,
         .definitionKind = !instance.bodyOmitted &&
                                   instance.source != nullptr &&
                                   instance.source->body() != nullptr
                               ? MirDefinitionKind::Source
                               : MirDefinitionKind::Declaration,
         .mayRaiseDefinedFailure =
             definedFailureEffects.destructors.empty() || instance.id == 0 ||
             instance.id > definedFailureEffects.destructors.size() ||
             definedFailureEffects.destructors[instance.id - 1],
         .body = lowerBody(
             rounds, source, failureMetadata, instance.body,
             MirBodyKind::Destructor, SemanticType::Void, {},
             definedFailureEffects, retainingProgram, retainingAnalysis, valid,
             result.errors, instance.id, false, nullptr, nullptr, nullptr,
             nullptr, nullptr, nullptr,
             compilerTrustedSourceUnit(source, instance.sourceUnit), nullptr,
             &instance)});
    // A polymorphic class's source destructor runs under its own class:
    // the lifecycle-dispatch contract every backend lowers.
    auto &lowered = result.program.destructors.back();
    if (const auto *destructorOwner =
            result.program.findClassInstance(instance.owner);
        destructorOwner && destructorOwner->polymorphic &&
        lowered.definitionKind == MirDefinitionKind::Source)
      lowered.dispatchState =
          MirDestructorDispatchState{.activeClass = destructorOwner->id};
  }

  result.program.lambdas.reserve(source.lambdaInstances().size());
  for (const HirLambda &instance : source.lambdaInstances()) {
    MirLambdaInstance lowered{
        .id = instance.id,
        .declaration = instance.declaration,
        .type = instance.type,
        .returnType = instance.returnType,
        .parameterTypes = instance.parameterTypes,
        .parameterBindings = instance.parameterBindings,
        .capability = instance.capability,
        .lifecycleBoundBorrowCarrier = instance.lifecycleBoundBorrowCarrier,
        .returnBorrowOrigin = instance.returnBorrowOrigin,
        .returnBorrowParameter = instance.returnBorrowParameter,
        .returnBorrowAccess = instance.returnBorrowAccess};
    lowered.captureTypes.reserve(instance.captures.size());
    lowered.captureModes.reserve(instance.captures.size());
    lowered.captureSymbols.reserve(instance.captures.size());
    lowered.captureRequiresActiveCleanup.reserve(instance.captures.size());
    for (std::size_t capture = 0; capture < instance.captures.size();
         ++capture) {
      lowered.captureTypes.push_back(instance.captures[capture].type);
      lowered.captureModes.push_back(instance.captures[capture].mode);
      lowered.captureSymbols.push_back(
          instance.captures[capture].bindingSymbol);
      lowered.captureRequiresActiveCleanup.push_back(
          capture < instance.captureRequiresActiveCleanup.size()
              ? instance.captureRequiresActiveCleanup[capture]
              : false);
    }
    lowered.body = lowerBody(
        rounds, source, failureMetadata, instance.body, MirBodyKind::Lambda,
        instance.returnType, {}, definedFailureEffects, retainingProgram,
        retainingAnalysis, valid, result.errors, instance.id, false, nullptr,
        nullptr, nullptr, &instance, nullptr, nullptr,
        instance.source != nullptr &&
            compilerTrustedSourcePath(
                source, instance.source->bracket().source.text()));
    result.program.lambdas.push_back(std::move(lowered));
  }
  for (const HirThreadLocalStorage &storage : source.threadLocalStorage()) {
    MirThreadLocalStorage lowered{.symbol = storage.symbol,
                                  .sourceUnit = storage.sourceUnit,
                                  .type = storage.type,
                                  .traits = storage.traits,
                                  .access = storage.access,
                                  .requiresActiveCleanup =
                                      storage.requiresActiveCleanup,
                                  .dataInitializer = storage.dataInitializer};
    lowered.initializer =
        lowerBody(rounds, source, failureMetadata, storage.initializer,
                  MirBodyKind::ThreadLocalInitializer, storage.type, {},
                  definedFailureEffects, retainingProgram, retainingAnalysis,
                  valid, result.errors, storage.symbol);
    const auto cleanup = mirUniqueCleanupType(result.program, storage.type);
    if (!cleanup && storage.requiresActiveCleanup) {
      valid = false;
    } else if (cleanup) {
      lowered.cleanup = *cleanup;
    } else {
      lowered.cleanup.type = storage.type;
    }
    result.program.threadLocalStorage_.push_back(std::move(lowered));
  }
  if (includeHostedStartup) {
    valid =
        lowerHostedStartup(source, failureMetadata, result.program) && valid;
  }
  result.program.threadTasks.reserve(source.threadTaskAdapters().size());
  for (const HirThreadTaskAdapter &adapter : source.threadTaskAdapters()) {
    const HirFunctionInstance *functionTarget =
        adapter.functionTarget
            ? source.findFunctionInstance(*adapter.functionTarget)
            : nullptr;
    const HirLambda *lambdaTarget =
        adapter.lambdaTarget ? source.findLambda(*adapter.lambdaTarget)
                             : nullptr;
    const SemanticType resultType =
        functionTarget != nullptr ? functionTarget->returnType
        : lambdaTarget != nullptr ? lambdaTarget->returnType
                                  : SemanticType::Unknown;
    MirBodyAddress sourceBody;
    MirInstructionId spawnInstruction = 0;
    for (const MirBodyAddress address :
         enumerateMirBodyAddresses(result.program)) {
      const MirBody *body = findMirBody(result.program, address);
      if (body == nullptr) {
        continue;
      }
      for (const MirBlock &block : body->blocks) {
        const auto found = std::find_if(
            block.instructions.begin(), block.instructions.end(),
            [&](const MirInstruction &instruction) {
              if (instruction.hirValue != adapter.spawnValue)
                return false;
              if (adapter.scoped)
                return instruction.intrinsic == IntrinsicKind::ThreadScope &&
                       adapter.scopeArgument <
                           instruction.scopedThreadTasks.size() &&
                       instruction.scopedThreadTasks[adapter.scopeArgument]
                               .adapter == adapter.id;
              return instruction.threadTaskAdapter == adapter.id &&
                     instruction.intrinsic == IntrinsicKind::ThreadSpawn;
            });
        if (found != block.instructions.end()) {
          if (spawnInstruction != 0) {
            valid = false;
          }
          sourceBody = address;
          spawnInstruction = found->id;
        }
      }
    }
    if (spawnInstruction == 0 || adapter.id == 0 ||
        adapter.taskType == SemanticType::Unknown ||
        resultType == SemanticType::Unknown ||
        adapter.functionTarget.has_value() ==
            adapter.lambdaTarget.has_value() ||
        adapter.invocation != CallableInvocationCapability::Once) {
      valid = false;
      continue;
    }
    result.program.threadTasks.push_back(
        {.id = adapter.id,
         .taskType = adapter.taskType,
         .resultType = resultType,
         .spawnValue = adapter.spawnValue,
         .sourceBody = sourceBody,
         .spawnInstruction = spawnInstruction,
         .functionTarget = adapter.functionTarget,
         .lambdaTarget = adapter.lambdaTarget,
         .targetInvocation = adapter.targetInvocation,
         .invocation = adapter.invocation,
         .catchesWorkerFailure = true,
         .catchesNativeExceptions = true,
         .scoped = adapter.scoped,
         .scopeArgument = adapter.scopeArgument});
  }
  result.program.valid_ = valid;
  const MirProgramEffectSummaries effectSummaries =
      deriveMirProgramEffectSummaries(result.program);
  const bool completeEffects =
      effectSummaries.functions.size() == result.program.functions.size() &&
      effectSummaries.constructors.size() ==
          result.program.constructors.size() &&
      effectSummaries.destructors.size() == result.program.destructors.size() &&
      effectSummaries.lambdas.size() == result.program.lambdas.size() &&
      effectSummaries.threadLocalInitializers.size() ==
          result.program.threadLocalStorage_.size();
  if (completeEffects) {
    for (std::size_t index = 0; index < result.program.functions.size();
         ++index) {
      result.program.functions[index].effectSummary =
          effectSummaries.functions[index];
    }
    for (std::size_t index = 0; index < result.program.constructors.size();
         ++index) {
      result.program.constructors[index].effectSummary =
          effectSummaries.constructors[index];
    }
    for (std::size_t index = 0; index < result.program.destructors.size();
         ++index) {
      result.program.destructors[index].effectSummary =
          effectSummaries.destructors[index];
    }
    for (std::size_t index = 0; index < result.program.lambdas.size();
         ++index) {
      result.program.lambdas[index].effectSummary =
          effectSummaries.lambdas[index];
    }
    for (std::size_t index = 0;
         index < result.program.threadLocalStorage_.size(); ++index)
      result.program.threadLocalStorage_[index].effectSummary =
          effectSummaries.threadLocalInitializers[index];
  }
  result.program.valid_ = result.program.valid_ && completeEffects;
  return result;
}

} // namespace lang
