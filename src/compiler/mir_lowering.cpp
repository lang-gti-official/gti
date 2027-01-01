#include "gti/mir_lowering.h"
#include "gti/mir_editor.h"
#include "gti/mir_effects.h"
#include "gti/mir_verifier.h"
#include "gti/source_graph.h"
#include "gti/work_census.h"
#include "hir_mir_reuse.h"
#include "mir_body_answers.h"
#include "mir_carrier_flow.h"
#include "mir_lowering_rounds.h"
#include "mir_lowering_schedule.h"
#include "mir_native_verification.h"
#include "mir_source_debug.h"
#include "mir_verification_session.h"
#include "mir_verification_support.h"
#include <unordered_map>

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
  program.collectUnionMembers();
  std::erase_if(program.checkedPackageDefinitions_, [&](const auto &row) {
    return row.first > program.functions.size();
  });
  std::erase_if(program.packageRetentions_, [&](const auto &row) {
    return row.first > program.functions.size();
  });
  std::erase_if(program.packageConstructors_, [&](const auto &row) {
    return row.first > program.constructors.size();
  });
  std::erase_if(program.packageDestructors_, [&](const auto &row) {
    return row.first > program.destructors.size();
  });
  std::erase_if(program.packageLambdas_, [&](const auto &row) {
    return row.first > program.lambdas.size();
  });
  const auto callables = [&](MirBodyKind kind) {
    return kind == MirBodyKind::Function      ? program.functions.size()
           : kind == MirBodyKind::Constructor ? program.constructors.size()
           : kind == MirBodyKind::Destructor  ? program.destructors.size()
                                              : program.lambdas.size();
  };
  std::erase_if(program.lifecycleStorage_, [&](const auto &row) {
    const auto &[kind, owner] = row.first;
    return owner > callables(kind);
  });
  std::erase_if(program.regionRelations_, [&](const auto &row) {
    const auto &[kind, owner] = row.first;
    return owner > callables(kind);
  });
  std::erase_if(program.failureFreeImports_, [&](const auto &row) {
    const auto &[kind, owner] = row;
    return owner > callables(kind);
  });
  std::erase_if(program.noAmbientStorageImports_,
                [&](auto id) { return id > program.functions.size(); });
  // Diagnostic lowering saw the larger HIR. The executable prefix must keep
  // exactly the assumptions projected onto its retained instance tables.
  program.hiddenImplementations_ = reachable.hiddenImplementations();
  program.assumedPointerTargets_ = reachable.assumedPointerTargets();
  program.omittedStatics_ = reachable.omittedStatics();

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
        !(nativeVerification
              ? mir_detail::verifyMirProgramWithVerifiedBodies(
                    program, nullptr, nullptr, nativeVerification)
              : verifyMirProgram(program, requiredMirVerificationComponents,
                                 verification))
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
  // A contextual lowering has its own provisional policy. Do not import
  // or publish ordinary body/lowering receipts from any round or retry.
  if (nativeVerification && verification) {
    auto isolated = *this;
    isolated.verification = nullptr;
    return isolated.lower(source, failureMetadata, ProofRetention::Discard);
  }
  mir_detail::discardRecentMirVerifications();
  MirLoweringResult result = lowerVerified(source, failureMetadata, retention);
  if (result.valid() || (!shareExitCleanup_ && !shareFailureCleanup_)) {
    return result;
  }
  // A retry replaces both the program and its diagnostics. Release the
  // rejected graph before allocating its successor.
  result = {};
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
    result = {};
    const Unshared unsharedFailureCleanup(shareFailureCleanup_);
    return lowerVerified(source, failureMetadata, retention);
  }
  const Unshared unsharedFailureCleanup(shareFailureCleanup_);
  return lowerVerified(source, failureMetadata, retention);
}

MirLoweringResult
MirLowerer::lowerVerified(const HirProgram &source,
                          const FailureMetadata &failureMetadata,
                          ProofRetention retention) const {
  auto result = lowerProgram(source, failureMetadata);
  if (!result.valid())
    return result;
  // No provisional proof crosses a component boundary. Reconstruct the
  // contracts and verify every body against the completed immutable program.
  MirCarrierAnalysis analysis(result.program);
  const MirCarrierAnalysisScope scope(analysis);
  const auto effects = deriveMirDefinedFailureEffects(result.program);
  if (verification)
    verification->finishedProgram(true);
  const auto proof =
      nativeVerification || retention == ProofRetention::Discard
          ? mir_detail::verifyMirProgramWithVerifiedBodies(
                result.program, nullptr, verification, nativeVerification)
          : verifyMirProgram(result.program, requiredMirVerificationComponents,
                             verification);
  if (verification)
    verification->finishedProgram(false);
  for (const auto &error : proof.errors)
    result.errors.push_back({.body = {error.bodyKind, error.owner},
                             .block = error.block,
                             .instruction = error.instruction,
                             .message = error.message,
                             .borrow = error.borrow});
  result.program.valid_ =
      proof.valid() && exactDefinedFailureSummaries(effects, result.program);
  return result;
}

MirLoweringResult
MirLowerer::lowerProgram(const HirProgram &source,
                         const FailureMetadata &failureMetadata) const {
  countWork(WorkKind::MirProgramRound);
  MirDefinedFailureEffects definedFailureEffects;
  definedFailureEffects.functions.assign(source.functionInstances().size(),
                                         true);
  definedFailureEffects.constructors.assign(
      source.constructorInstances().size(), true);
  definedFailureEffects.destructors.assign(source.destructorInstances().size(),
                                           true);
  MirLoweringResult result;
  result.program.nativeBorrowProofRequired_ = nativeVerification != nullptr;
  result.program.stagedForNativeCheck_ = nativeVerification && stages;
  if (!source.valid()) {
    result.program.valid_ = false;
    return result;
  }

  bool valid = verifyFailureMetadata(failureMetadata).valid();
  result.program.sourceDebugProfile_ = source.sourceDebugProfile();
  result.program.executionProfile_ = source.executionProfile();
  result.program.programKind_ = source.programKind();
  result.program.foreignStorage_ = source.foreignStorageDeclarations();
  {
    std::unordered_map<HirBindingId, const HirBinding *> globals;
    for (const auto &binding : source.module().bindings)
      globals.emplace(binding.id, &binding);
    for (const auto &step : source.programInitializationPlan().steps)
      if (const auto found = globals.find(step.binding);
          found != globals.end()) {
        const auto &info = found->second->info;
        if (info.type.kind == SemanticType::StringView ||
            info.type.kind == SemanticType::CString)
          result.program.textStaticSymbols_.push_back(step.symbol);
        if (info.access == AccessMode::ReadOnly && !info.foreignStorage &&
            !info.threadLocal && !info.traits.containsBorrowedState &&
            step.role == ProgramInitializationStepRole::DataOnly)
          result.program.pendingImmutableData_.push_back(step.symbol);
      }
    std::sort(result.program.pendingImmutableData_.begin(),
              result.program.pendingImmutableData_.end());
  }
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
      lowered.variants.push_back(
          {.variantIndex = variant.variantIndex,
           .payloadTypes = variant.payloadTypes,
           .payloadSymbols = variant.payloadSymbols,
           .payloadRequiresActiveCleanup = variant.payloadRequiresActiveCleanup,
           .payloadStaticText = variant.payloadStaticText});
    }
    result.program.payloadEnums_.push_back(std::move(lowered));
  }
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
        .unobservedDrop = instance.unobservedDrop,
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
           .requiresActiveCleanup = field.requiresActiveCleanup,
           .staticText = field.staticText});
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
  result.program.collectUnionMembers();

  result.program.hiddenImplementations_ = source.hiddenImplementations();
  result.program.assumedPointerTargets_ = source.assumedPointerTargets();
  result.program.omittedStatics_ = source.omittedStatics();
  // The body is in the last build, and this program is only a part of the
  // application.
  const auto importOmission = [&](const HirPackageEntry &entry) {
    if (!entry.record || !entry.record->application)
      return;
    result.program.omitsApplicationDefinitions_ = true;
    result.program.omitsThreadStart_ |= entry.record->startsThreads;
  };
  const auto importFailures = [&](MirBodyKind kind, std::size_t id,
                                  const HirPackageEntry &entry,
                                  std::vector<bool> &effects) {
    importOmission(entry);
    if (entry.mayRaise)
      return;
    result.program.failureFreeImports_.emplace(kind, id);
    effects[id - 1] = false;
  };
  const auto &functions = source.functionInstances();
  result.program.functions.reserve(functions.size());
  for (const HirFunctionInstance &instance : functions) {

    // Only the verified producer can supply these effects. An editor
    // omission has neither a checked definition nor a storage proof.
    if (instance.bodyOmitted && source.packageEntries().contains(instance.id)) {
      const auto &entry = source.packageEntries().at(instance.id);
      const auto &effects = entry.storage;
      result.program.checkedPackageDefinitions_.emplace(instance.id, effects);
      importFailures(MirBodyKind::Function, instance.id, entry,
                     definedFailureEffects.functions);
      if (!entry.retention.empty())
        result.program.packageRetentions_.emplace(instance.id, entry.retention);
      if (entry.relations)
        result.program.recordRegionRelations(
            {MirBodyKind::Function, instance.id}, *entry.relations);
      if (effects.empty())
        result.program.noAmbientStorageImports_.insert(instance.id);
    }
    if (instance.source && !instance.source->body() && !instance.bodyOmitted &&
        instance.linkage == LanguageLinkage::Gti) {
      const auto &units = source.analysisSeal().sourceGraph.units;
      const auto unit = std::ranges::find(units, instance.sourceUnit,
                                          &SemanticSourceUnitSeal::id);
      if (unit != units.end() && unit->compiledScalarInterface) {
        const auto &facts = unit->compiledDeclarations;
        const auto position = instance.source->name().position;
        if (std::ranges::binary_search(facts.noAmbientStorage, position))
          result.program.noAmbientStorageImports_.insert(instance.id);
        if (const auto row = facts.relationPositions.find(position);
            row != facts.relationPositions.end())
          result.program.recordRegionRelations(
              {MirBodyKind::Function, instance.id}, {true, row->second, {}});
      }
    }
    std::vector<MirCallableParameter> callableParameters;
    callableParameters.reserve(instance.callableParameters.size());
    for (const HirCallableParameter &parameter : instance.callableParameters) {
      MirCallableParameter lowered{.parameterIndex = parameter.parameterIndex,
                                   .callableType = parameter.callableType,
                                   .access = parameter.access,
                                   .boundary = parameter.boundary,
                                   .ownedTransport = parameter.ownedTransport,
                                   .once = parameter.once};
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
    result.program.functions.push_back(
        {MirFunctionContract{
             .id = instance.id,
             .declaration = instance.declaration,
             .typeArguments = instance.typeArguments,
             .valueArguments = instance.valueArguments,
             .owner = instance.owner,
             .returnType = instance.returnType,
             .parameterTypes = instance.parameterTypes,
             .publishedTextFields = instance.publishedTextFields,
             .declaredStores = instance.declaredStores,
             .storedOnlyResultParameters = instance.storedOnlyResultParameters,
             .referenceResultSuppliers = instance.referenceResultSuppliers,
             .dependentTextReturn = instance.dependentTextReturn,
             .parameterBindings = instance.parameterBindings,
             .entryKind = instance.entryKind,
             .entryArgumentAppendTarget = instance.entryArgumentAppendTarget,
             .staticMember = instance.staticMember,
             .receiverMutability = instance.receiverMutability,
             .overloadedOperator = instance.overloadedOperator,
             .constexprFunction = instance.constexprFunction,
             .proceduralFunction = instance.proceduralFunction,
             .requiresUnsafe = instance.requiresUnsafe,
             .neverReturns = instance.neverReturns,
             .tracksCaller = instance.tracksCaller,
             .codegenAttributes = instance.codegenAttributes,
             .cThreadOperation = instance.cThreadOperation,
             .threadConfinedCallback = instance.threadConfinedCallback,
             .unborrowedParameters = instance.unborrowedParameters,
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
                 definedFailureEffects.functions[instance.id - 1],
             .asyncCompletionTarget = instance.asyncCompletionTarget},
         {}});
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

  result.program.constructors.reserve(source.constructorInstances().size());
  for (const HirConstructorInstance &instance : source.constructorInstances()) {
    if (const auto entry = source.packageConstructors().find(instance.id);
        instance.bodyOmitted && entry != source.packageConstructors().end()) {
      result.program.packageConstructors_.emplace(instance.id,
                                                  entry->second.retention);
      if (!entry->second.storage.empty())
        result.program.lifecycleStorage_.emplace(
            std::pair(MirBodyKind::Constructor, std::size_t{instance.id}),
            entry->second.storage);
      importFailures(MirBodyKind::Constructor, instance.id, entry->second,
                     definedFailureEffects.constructors);
      if (entry->second.relations)
        result.program.recordRegionRelations(
            {MirBodyKind::Constructor, instance.id}, *entry->second.relations);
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
         .declaredStores = instance.declaredStores,
         .completeBorrow = instance.completeBorrow,
         .definitionKind =
             !instance.bodyOmitted && (instance.generatedDefault ||
                                       (instance.source != nullptr &&
                                        instance.source->body() != nullptr))
                 ? MirDefinitionKind::Source
                 : MirDefinitionKind::Declaration,
         .initializers = std::move(initializers)});
  }
  result.program.destructors.reserve(source.destructorInstances().size());
  for (const HirDestructorInstance &instance : source.destructorInstances()) {
    if (const auto entry = source.packageDestructors().find(instance.id);
        instance.bodyOmitted && entry != source.packageDestructors().end()) {
      result.program.packageDestructors_.emplace(instance.id,
                                                 entry->second.retention);
      if (!entry->second.storage.empty())
        result.program.lifecycleStorage_.emplace(
            std::pair(MirBodyKind::Destructor, std::size_t{instance.id}),
            entry->second.storage);
      importFailures(MirBodyKind::Destructor, instance.id, entry->second,
                     definedFailureEffects.destructors);
      if (entry->second.relations)
        result.program.recordRegionRelations(
            {MirBodyKind::Destructor, instance.id}, *entry->second.relations);
    }
    result.program.destructors.push_back({
        .codegenAttributes = instance.codegenAttributes,
        .id = instance.id,
        .owner = instance.owner,
        .definitionKind = !instance.bodyOmitted && instance.source != nullptr &&
                                  instance.source->body() != nullptr
                              ? MirDefinitionKind::Source
                              : MirDefinitionKind::Declaration,
    });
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
    const auto entry = source.packageLambdas().find(instance.id);
    const bool imported =
        instance.bodyOmitted && entry != source.packageLambdas().end();
    if (imported) {
      result.program.packageLambdas_.emplace(instance.id,
                                             entry->second.retention);
      importOmission(entry->second);
      if (!entry->second.storage.empty())
        result.program.lifecycleStorage_.emplace(
            std::pair(MirBodyKind::Lambda, std::size_t{instance.id}),
            entry->second.storage);
      if (!entry->second.mayRaise)
        result.program.failureFreeImports_.emplace(MirBodyKind::Lambda,
                                                   instance.id);
      if (entry->second.relations)
        result.program.recordRegionRelations({MirBodyKind::Lambda, instance.id},
                                             *entry->second.relations);
    }
    MirLambdaInstance lowered{
        .id = instance.id,
        .definitionKind = instance.bodyOmitted ? MirDefinitionKind::Declaration
                                               : MirDefinitionKind::Source,
        .importedMayRaise =
            instance.bodyOmitted && (!imported || entry->second.mayRaise),
        .declaration = instance.declaration,
        .type = instance.type,
        .returnType = instance.returnType,
        .parameterTypes = instance.parameterTypes,
        .parameterBindings = instance.parameterBindings,
        .capability = instance.capability,
        .lifecycleBoundBorrowCarrier = instance.lifecycleBoundBorrowCarrier,
        .returnBorrowOrigin = instance.returnBorrowOrigin,
        .returnBorrowParameter = instance.returnBorrowParameter,
        .returnBorrowAccess = instance.returnBorrowAccess,
        .returnBorrowParameters = instance.returnBorrowParameters,
        .asyncCompletionTarget = instance.asyncCompletionTarget};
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
    result.program.lambdas.push_back(std::move(lowered));
  }

  // Allocate the complete set of immutable signatures before scheduling any
  // calls. The public IDs and diagnostics retain their source order.
  auto dense = [](const auto &instances) {
    std::size_t next = 0;
    for (const auto &row : instances)
      if (row.id != ++next)
        return false;
    return true;
  };
  if (!dense(result.program.functions) || !dense(result.program.classes) ||
      !dense(result.program.constructors) ||
      !dense(result.program.destructors) || !dense(result.program.lambdas)) {
    result.program.valid_ = false;
    return result;
  }
  // Forming a callback needs the adapter identity and type, even in a
  // component unrelated to the target. Fill the target effect once solved.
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
         .failurePolicy = MirNativeCallbackFailurePolicy::TerminateInvocation,
         .catchesNativeExceptions = true});
  }

  // EnsureThreadLocal can be proved failure-free for data initializers.
  // Publish these storage contracts before solving the first component.
  // Executable initializer bodies are roots and still follow their callees.
  result.program.threadLocalStorage_.reserve(
      source.threadLocalStorage().size());
  for (const HirThreadLocalStorage &storage : source.threadLocalStorage()) {
    MirThreadLocalStorage lowered{.symbol = storage.symbol,
                                  .sourceUnit = storage.sourceUnit,
                                  .type = storage.type,
                                  .traits = storage.traits,
                                  .access = storage.access,
                                  .requiresActiveCleanup =
                                      storage.requiresActiveCleanup,
                                  .dataInitializer = storage.dataInitializer};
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

  const auto lowerOne = [&](MirBodyAddress address,
                            mir_detail::LoweringInputs &inputs,
                            MirCarrierAnalysis *analysis, bool &bodyValid,
                            std::vector<MirLoweringError> &errors) -> MirBody {
    const MirProgram *retainingProgram =
        analysis ? &analysis->program() : nullptr;
    switch (address.kind) {
    case MirBodyKind::Function: {
      const auto &instance = source.functionInstances()[address.owner - 1];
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
      const bool implicitZeroReturn = !instance.bodyOmitted &&
                                      !instance.owner &&
                                      instance.source != nullptr &&
                                      instance.source->name().lexeme == "main";
      return lowerBody(&inputs, source, failureMetadata, instance.body,
                       MirBodyKind::Function,
                       // An async body returns its result into the frame; the
                       // call returns the task (draft RFC 0015).
                       instance.async ? instance.asyncResultType
                                      : instance.returnType,
                       {}, definedFailureEffects, retainingProgram, analysis,
                       bodyValid, errors, instance.id, implicitZeroReturn,
                       nullptr, signatureOnly ? &*signatureOnly : &instance,
                       nullptr, nullptr, nullptr, nullptr,
                       compilerTrustedSourceUnit(source, instance.sourceUnit));
    }
    case MirBodyKind::Constructor: {
      const auto &instance = source.constructorInstances()[address.owner - 1];
      const MirClassInstance *constructorOwner =
          result.program.findClassInstance(instance.owner);
      // An omitted constructor body lowers as a declaration, as above.
      std::optional<HirConstructorInstance> signatureOnly;
      if (instance.bodyOmitted) {
        signatureOnly = instance;
        signatureOnly->source = nullptr;
      }
      return lowerBody(&inputs, source, failureMetadata, instance.body,
                       MirBodyKind::Constructor, SemanticType::Void,
                       instance.initializerValues, definedFailureEffects,
                       retainingProgram, analysis, bodyValid, errors,
                       instance.id, false, &instance.initializers, nullptr,
                       signatureOnly ? &*signatureOnly : &instance, nullptr,
                       nullptr, nullptr,
                       compilerTrustedSourceUnit(source, instance.sourceUnit),
                       constructorOwner);
    }
    case MirBodyKind::Destructor: {
      const auto &instance = source.destructorInstances()[address.owner - 1];
      return lowerBody(&inputs, source, failureMetadata, instance.body,
                       MirBodyKind::Destructor, SemanticType::Void, {},
                       definedFailureEffects, retainingProgram, analysis,
                       bodyValid, errors, instance.id, false, nullptr, nullptr,
                       nullptr, nullptr, nullptr, nullptr,
                       compilerTrustedSourceUnit(source, instance.sourceUnit),
                       nullptr, &instance);
    }
    case MirBodyKind::Lambda: {
      const auto &instance = source.lambdaInstances()[address.owner - 1];
      return lowerBody(
          &inputs, source, failureMetadata, instance.body, MirBodyKind::Lambda,
          instance.async ? instance.asyncResultType : instance.returnType, {},
          definedFailureEffects, retainingProgram, analysis, bodyValid, errors,
          instance.id, false, nullptr, nullptr, nullptr, &instance, nullptr,
          nullptr,
          instance.source != nullptr &&
              compilerTrustedSourcePath(
                  source, instance.source->bracket().source.text()));
    }
    case MirBodyKind::FieldInitializers: {
      const auto &instance = source.classInstances()[address.owner - 1];
      return lowerBody(
          &inputs, source, failureMetadata, instance.fieldInitializers,
          MirBodyKind::FieldInitializers, SemanticType::Void, {},
          definedFailureEffects, retainingProgram, analysis, bodyValid, errors,
          instance.id, false, nullptr, nullptr, nullptr, nullptr, nullptr,
          nullptr, compilerTrustedSourceUnit(source, instance.sourceUnit));
    }
    case MirBodyKind::StaticFieldInitializers: {
      const auto &instance = source.classInstances()[address.owner - 1];
      return lowerBody(
          &inputs, source, failureMetadata, instance.staticFieldInitializers,
          MirBodyKind::StaticFieldInitializers, SemanticType::Void, {},
          definedFailureEffects, retainingProgram, analysis, bodyValid, errors,
          instance.id, false, nullptr, nullptr, nullptr, nullptr, nullptr,
          nullptr, compilerTrustedSourceUnit(source, instance.sourceUnit));
    }

    default:
      bodyValid = false;
      return {};
    }
  };
  // Bodies are detached while their cohort runs. Only the publishing
  // thread mutates this table, after all readers have joined.
  std::vector<mir_detail::MirFunctionSummary> summaries;
  summaries.reserve(result.program.functions.size());
  for (const auto &function : result.program.functions) {
    auto &summary = summaries.emplace_back(
        mir_detail::MirFunctionSummary{.contract = function});
    if (const auto answers = mir_detail::BodyAnswers::read(
            result.program.checkedPackageRetention(function.id))) {
      summary.copiedReferenceParameter = answers->copied;
      for (const auto input : answers->owned)
        if (input == 0)
          summary.ownedContents.receiver = true;
        else
          summary.ownedContents.parameters.push_back(input - 1);
    }
  }
  struct Completion {
    MirBody body;
    bool valid = true;
    std::vector<MirLoweringError> errors;
    MirCleanupSharingStatistics sharing;
    mir_detail::LoweringInputs inputs;
  };
  auto lowerGroup = [&](std::span<const MirBodyAddress> group, bool recursive) {
    if (group.empty())
      return;
    // Only the members of a recursive component need a provisional shape.
    // Their first attempt has no retaining authority. Subsequent attempts
    // read the entire previous component while writing detached output.
    const auto workers = MirBodyWorkers::count(group.size(), functionJobs);
    if (peakFunctionWorkers)
      *peakFunctionWorkers =
          std::max<std::size_t>(*peakFunctionWorkers, workers);
    const auto shareExits = shareExitCleanup_,
               shareFailures = shareFailureCleanup_;
    // Allow a dependency to travel around the entire cycle, plus the
    // original refinement budget for interactions with cleanup and loans.
    constexpr std::size_t refinementBudget = 10;
    for (std::size_t round = 0; round < group.size() + refinementBudget;
         ++round) {
      const bool seed = recursive && round == 0;
      std::vector<Completion> next(group.size());
      {
        std::optional<MirCarrierAnalysis> snapshot;
        if (!seed)
          snapshot.emplace(result.program).readPredecessors(summaries);
        auto run = [&](std::size_t i, MirCarrierAnalysis *analysis) {
          auto &slot = next[i];
          if (workers != 1) {
            shareExitCleanup_ = shareExits;
            shareFailureCleanup_ = shareFailures;
          }
          slot.inputs.functions = summaries;
          if (!recursive && group[i].kind == MirBodyKind::Function &&
              verification && verification->lowerings &&
              verification->lowerings->restoreMir(
                  source.functionInstances()[group[i].owner - 1],
                  failureMetadata, slot.body)) {
            verification->recordRoundBody(true);
          } else {
            slot.body = lowerOne(group[i], slot.inputs, analysis, slot.valid,
                                 slot.errors);
          }
          if (workers != 1)
            slot.sharing = std::exchange(cleanupSharingStatistics_, {});
        };
        auto *parent = snapshot ? &*snapshot : nullptr;
        if (workers == 1) {
          for (std::size_t i = 0; i < group.size(); ++i)
            run(i, parent);
        } else {
          MirBodyWorkers::run(workers, group.size(), parent,
                              MirBodyWorkers::Input::Detached, run);
        }
        // Recursive attempts can see a provisional peer. Discard those
        // relations and let a downstream reader solve the closed component.
        if (!recursive)
          snapshot->publishPredecessors(summaries);
      }
      bool stable = !seed;
      for (std::size_t i = 0; i < group.size(); ++i) {
        auto &slot = next[i];
        auto *dest = findMirBody(result.program, group[i]);
        if (!dest) {
          valid = false;
          return;
        }
        if (recursive && *dest != slot.body)
          stable = false;
        *dest = std::move(slot.body);
        // The record of an omitted body has its summary; the body is empty.
        if (group[i].kind == MirBodyKind::Function &&
            result.program.checkedPackageRetention(group[i].owner).empty()) {
          const auto index = group[i].owner - 1;
          auto &summary = summaries[index];
          if (recursive && summary.ownedContents != slot.inputs.owned)
            stable = false;
          summary.ownedContents = std::move(slot.inputs.owned);
          summary.copiedReferenceParameter =
              mir_detail::MirFunctionSummary::copiedParameter(
                  result.program.functions[index]);
        }
        auto &stats = cleanupSharingStatistics_;
        stats.exitSharingBodies += slot.sharing.exitSharingBodies;
        stats.exitSharingBodyFallbacks += slot.sharing.exitSharingBodyFallbacks;
        if (slot.sharing.exitSharingBodyFallbacks)
          stats.lastExitSharingBodyFallback =
              std::move(slot.sharing.lastExitSharingBodyFallback);
      }
      mir_detail::deriveComponentFailures(result.program, group,
                                          definedFailureEffects);
      const mir_detail::BodyFailureInputs current(definedFailureEffects,
                                                  nullptr);
      for (std::size_t i = 0; i < group.size(); ++i) {
        const auto [kind, id] = group[i];
        if (kind == MirBodyKind::Function)
          result.program.functions[id - 1].mayRaiseDefinedFailure =
              definedFailureEffects.functions[id - 1];
        if (kind == MirBodyKind::Constructor)
          result.program.constructors[id - 1].mayRaiseDefinedFailure =
              definedFailureEffects.constructors[id - 1];
        if (kind == MirBodyKind::Destructor)
          result.program.destructors[id - 1].mayRaiseDefinedFailure =
              definedFailureEffects.destructors[id - 1];
        for (const auto &read : next[i].inputs.reads)
          if (current.mayRaise(read.kind, read.id) != read.mayRaise)
            stable = false;
      }
      if (!stable && recursive)
        continue;
      valid = valid && stable;
      for (std::size_t i = 0; i < group.size(); ++i)
        if (next[i].inputs.incomplete)
          result.program.incompleteBodies_.push_back(group[i]);
      for (auto &slot : next) {
        valid = valid && slot.valid;
        for (auto &error : slot.errors)
          result.errors.push_back(std::move(error));
      }
      return;
    }
    valid = false;
    result.program.incompleteBodies_.insert(
        result.program.incompleteBodies_.end(), group.begin(), group.end());
    result.errors.push_back(
        {.body = group.front(),
         .message = "recursive MIR lowering did not converge"});
  };
  for (const auto &level :
       mir_detail::loweringSchedule(source, result.program)) {
    lowerGroup(level.singletons, false);
    for (const auto &cycle : level.cycles)
      lowerGroup(cycle, true);
  }
  std::stable_sort(result.errors.begin(), result.errors.end(),
                   [](const auto &a, const auto &b) {
                     return std::tie(a.body.kind, a.body.owner) <
                            std::tie(b.body.kind, b.body.owner);
                   });
  for (auto &lowered : result.program.constructors) {
    const auto *constructorOwner =
        result.program.findClassInstance(lowered.owner);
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

  for (auto &adapter : result.program.nativeCallbacks)
    adapter.targetMayRaiseDefinedFailure =
        summaries[adapter.target - 1].contract.mayRaiseDefinedFailure;

  // Module initialization and TLS are roots. Lower them after their callees.
  mir_detail::LoweringInputs roots{.functions = summaries};
  MirCarrierAnalysis rootAnalysis(result.program);
  rootAnalysis.readPredecessors(summaries);
  auto *retainingAnalysis = &rootAnalysis;
  const auto *retainingProgram = &result.program;
  result.program.moduleBody = lowerBody(
      &roots, source, failureMetadata, source.module(), MirBodyKind::Module,
      SemanticType::Void, {}, definedFailureEffects, retainingProgram,
      retainingAnalysis, valid, result.errors, 0, false, nullptr, nullptr,
      nullptr, nullptr, &source.programInitializationPlan(),
      &result.program.programInitialization);
  if (roots.incomplete)
    result.program.incompleteBodies_.push_back({.kind = MirBodyKind::Module});
  result.program.pendingImmutableData_.clear();

  for (std::size_t i = 0; i < source.threadLocalStorage().size(); ++i) {
    const auto &storage = source.threadLocalStorage()[i];
    auto &lowered = result.program.threadLocalStorage_[i];
    lowered.initializer =
        lowerBody(&roots, source, failureMetadata, storage.initializer,
                  MirBodyKind::ThreadLocalInitializer, storage.type, {},
                  definedFailureEffects, retainingProgram, retainingAnalysis,
                  valid, result.errors, storage.symbol);
    if (roots.incomplete)
      result.program.incompleteBodies_.push_back(
          {.kind = MirBodyKind::ThreadLocalInitializer,
           .owner = storage.symbol});
  }
  valid = lowerHostedStartup(source, failureMetadata, result.program) && valid;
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
