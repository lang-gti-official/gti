#include "gti/driver/compilation.h"

#include "../compiler/diagnostic_registry.h"

#include "gti/background_release.h"

#include "application_records.h"
#include "compilation_pipeline.h"
#include "compiled_module_archive.h"
#include "edit_comparison.h"
#include "gti/driver/borrow_dependencies.h"

#ifndef GTI_HAS_CPP_BACKEND
#define GTI_HAS_CPP_BACKEND 0
#endif
#if GTI_HAS_CPP_BACKEND
#include "gti/cpp_backend.h"
#endif
#include "gti/frontend.h"
#include "gti/hir_expression_cache.h"
#include "gti/llvm_backend.h"
#include "gti/lowered_program_builder.h"
#include "gti/mir_backend.h"
#include "gti/mir_printer.h"
#include "gti/native_header.h"
#include "gti/region_check.h"
#include "gti/region_link_records.h"
#include "gti/source_loader.h"
#include "gti/support.h"
#include "procedural_worker.h"
#include "sha256.h"
#include "verified_units.h"

#include <algorithm>
#include <exception>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace lang::driver {
namespace {

// `artifact` is set when the result is compiled. `check` reports every
// declaration's diagnostics, so it lowers library declarations completely.
FrontendResult
analyzeOnce(const CompilationRequest &request, CompilationInputs inputs,
            ProgressObserver *progress, bool artifact, bool reachedCodeOnly,
            std::shared_ptr<const CheckedPackageEntries> application) {
  // Compilation and `check` consume diagnostics, semantics, and symbols; only
  // editor position queries read the occurrence table, so it is not built on
  // this path.
  FrontendOptions options{
      .target = request.target(),
      .configurationFlags = request.configurationFlags(),
      .declaredConfigurationFlags = request.declaredConfigurationFlags(),
      .toolingOccurrences = false,
      .requireEntryPoint = request.requiresEntryPoint(),
      .requireFunctionDefinitions = request.requiresFunctionDefinitions(),
      .progress = progress};
  options.borrowCheck = request.borrowCheck();
  options.retainNativeProof = artifact && options.borrowCheck.needsProof();
  options.recordWrittenUses = inputs.recordWrittenUses;
  options.rawPointerAudit = request.rawPointerAudit();
  options.reportLibraryAuditFindings = request.rawPointerAuditLibraryFindings();
  options.limits = request.compileLimits();
  options.program = request.program();
  options.cache = request.frontendReuse().parses;
  options.mirVerificationCache = request.frontendReuse().mir;
  options.mirLoweringJobs = request.mirLoweringJobs();
  options.hirExpressions = request.frontendReuse().hirExpressions;
  options.bodyStore = request.frontendReuse().bodyStore;
  options.preambleCache = request.frontendReuse().preambles;
  options.sourceDebugProfile = request.debugInfo()
                                   ? SourceDebugProfile::LexicalV1
                                   : SourceDebugProfile::None;
  // Artifact analysis retains complete application diagnostics while
  // discovering compiler-trusted bodies only through application use.
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = artifact;
  options.retainApplicationBodies = artifact && request.applicationBodies();
  options.lowerExecutableRootsOnly = reachedCodeOnly;
  const bool sourceBodies = !artifact || request.borrowCheck().needsProof() ||
                            request.program().testSuite ||
                            options.rawPointerAudit != RawPointerAuditMode::Off;
  // Imported package tables have source IDs scoped to this graph. Detach
  // them before include-fix trials and on exceptional exit. Producers use
  // a fresh, write-only table on their private verification cache.
  struct ExpansionScope {
    MirVerificationCache *cache = nullptr;
    void clear() {
      if (cache) {
        cache->packageExpansions.clear();
        cache->packageRecords.clear();
        compiled_module::PackageStagedPrograms::unbindProducers(*cache);
      }
      cache = nullptr;
    }
    ~ExpansionScope() { clear(); }
  } expansions;
  if (sourceBodies || request.applicationBodies())
    inputs.sourceGraph.clearVerifiedPackageBodies(!sourceBodies);
  else if (!inputs.packageFunctionReceipts.empty() ||
           !inputs.packageStagedPrograms.empty() ||
           !inputs.packageExpansions.empty() ||
           !inputs.packageHirExpressions.empty()) {
    if (!options.hirExpressions)
      options.hirExpressions = std::make_shared<HirExpressionCache>();
    for (const auto &rows : inputs.packageHirExpressions)
      options.hirExpressions->importSnapshot(rows);
    if (!options.mirVerificationCache)
      options.mirVerificationCache = std::make_shared<MirVerificationCache>();
    auto &cache = *options.mirVerificationCache;
    expansions.cache = &cache;
    cache.packageExpansions = std::move(inputs.packageExpansions);
    cache.packageRecords = std::move(inputs.packageRecords);
    if (!cache.packageRecords.empty() ||
        std::ranges::any_of(
            inputs.sourceGraph.sourceUnits(),
            [](const auto &u) { return !u.checkedPackageRecords.empty(); }))
      compiled_module::PackageStagedPrograms::bindProducers(cache, false);
    for (const auto &rows : inputs.packageFunctionReceipts)
      cache.importVerifiedFunctionSnapshot(rows);
    auto programs = std::make_shared<compiled_module::PackageStagedPrograms>(
        std::move(inputs.packageStagedPrograms),
        cache.sharedStagedMacroStore());
    for (const auto &unit : inputs.sourceGraph.sourceUnits())
      if (unit.verifiedPackageBodies)
        programs->includeConstantSource(unit.path.string());
    cache.setStagedMacroStore(std::move(programs));
  }
  const auto finish = [&](FrontendResult result) {
    expansions.clear();
    // Include-fix trials analyse one-off import graphs. Each would select a
    // trusted prefix of its own, which costs more than the trial; they
    // report the same advice without one.
    FrontendOptions suggestionOptions = options;
    suggestionOptions.preambleCache.reset();
    suggestionOptions.inspectMir = {};
    suggestionOptions.inspectionOnly = true;
    addIncludeSuggestions(result, suggestionOptions, request.entry(),
                          {request.standardLibrary().prelude}, {},
                          {request.standardLibrary().root},
                          request.packageSources());
    result.hadSuppressedDiagnostics =
        std::erase_if(result.diagnostics,
                      [&](const Diagnostic &diagnostic) {
                        return request.warnings().suppresses(diagnostic) ||
                               request.packageWarnings().suppresses(
                                   diagnostic, result.sourceGraph);
                      }) != 0 ||
        result.hadSuppressedDiagnostics;
    detail::restoreInstalledDiagnosticSources(result);
    return result;
  };
  // A body that a package or an earlier build defines is not lowered here, and
  // the check does not apply the relations that their records could hold yet.
  // Those programs, and a plain check, get an analysis of their own.
  const bool wholeSource =
      artifact && !application &&
      options.rawPointerAudit == RawPointerAuditMode::Off &&
      std::ranges::none_of(
          inputs.sourceGraph.sourceUnits(), [](const SourceUnit &unit) {
            return unit.recordedBodies || unit.verifiedPackageBodies ||
                   !unit.packageEntries.empty();
          });
  BuildRegionCheck buildCheck;
  const bool judgesBuild = wholeSource && buildCheck.attach(options);
  std::optional<std::set<std::string>> judged;
  if (!judgesBuild)
    judged = printRegionCheck(options, [&](const FrontendOptions &checked) {
      // What this analysis asks of a macro leaves no record for later builds.
      struct Unsaved {
        bool before = worker::allowSaving(false);
        ~Unsaved() { worker::allowSaving(before); }
      } unsaved;
      // A package's compiled bodies must not stand in for its sources, which
      // `records` would let them do.
      auto graph = inputs.sourceGraph;
      graph.clearVerifiedPackageBodies();
      return Frontend(checked).analyzeLoaded(request.entry(), std::move(graph),
                                             inputs.sources, inputs.diagnostics,
                                             inputs.sourceValid);
    });
  // What a package or an earlier build defines is judged above, with everything
  // else. Here its rows stand in for it.
  const bool recordsPart =
      artifact && !judgesBuild &&
      request.borrowCheck().records() != RegionRecordMode::Disabled &&
      buildCheck.attach(options);
  std::optional<std::vector<Diagnostic>> auditDiagnostics;
  if (artifact && options.rawPointerAudit != RawPointerAuditMode::Off) {
    // Auditing retains complete trusted-body coverage, including concrete
    // generic findings. Its model must not select artifact identities or code:
    // even macro isolation must be independent of optional audit policy.
    auto auditOptions = options;
    auditOptions.sourceDebugProfile = SourceDebugProfile::None;
    FrontendResult audited =
        Frontend(auditOptions)
            .analyzeLoaded(request.entry(), inputs.sourceGraph, inputs.sources,
                           inputs.diagnostics, inputs.sourceValid);
    if (!audited.canGenerateCode())
      return finish(std::move(audited));
    auditDiagnostics = std::move(audited.diagnostics);
  }
  if (artifact) {
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
    options.rawPointerAudit = RawPointerAuditMode::Off;
    options.reportLibraryAuditFindings = false;
  }
  // Test artifacts clear imported receipts before installing the proof for
  // this edit. A complete application-body request or audit still uses source.
  if (application && !request.borrowCheck().needsProof() &&
      !request.applicationBodies() &&
      request.rawPointerAudit() == RawPointerAuditMode::Off)
    inputs.sourceGraph.attachApplicationEntries(std::move(application));
  // If a previous complete verification required package sources, try
  // them first. Preserve the loaded graph for a normal diagnostic pass
  // if that scheduling hint no longer applies. An edited program relies
  // on the base build's checked entries and must use normal binding.
  auto *const unitQueries = inputs.unitQueries;
  const bool trySources = artifact && !sourceBodies &&
                          !request.applicationBodies() && unitQueries &&
                          !unitQueries->packageSources &&
                          !unitQueries->previousSourceRetry.empty() &&
                          std::ranges::none_of(inputs.sourceGraph.sourceUnits(),
                                               [](const auto &unit) {
                                                 return unit.recordedBodies;
                                               });
  const auto parse = [&](CompilationInputs loaded) {
    auto parseOptions = options;
    if (loaded.unitQueries)
      parseOptions.stopAfter = FrontendPhase::Parsing;
    return Frontend(parseOptions)
        .analyzeLoaded(request.entry(), std::move(loaded.sourceGraph),
                       std::move(loaded.sources), std::move(loaded.diagnostics),
                       loaded.sourceValid);
  };
  FrontendResult result = trySources ? parse(inputs) : parse(std::move(inputs));
  if (unitQueries) {
    auto &queries = *unitQueries;
    queries.schedule(result);
    options.preferPackageSources =
        trySources && queries.previousSourceRetry == queries.sourceOutline;
    options.packageSources = queries.packageSources;
    auto snapshot = result.sourceGraph.sharedMacroInputs();
    std::optional<MacroInputSnapshot::Checkpoint> checkpoint;
    if (options.preferPackageSources && snapshot)
      checkpoint = snapshot->checkpoint();
    result =
        Frontend(options).analyzeParsed(request.entry(), std::move(result));
    const auto clean = [&] {
      return result.canGenerateCode() && result.diagnostics.empty() &&
             !result.hadSuppressedDiagnostics;
    };
    if (result.preferredPackageSources && !result.cancelled && !clean()) {
      if (checkpoint)
        snapshot->restore(std::move(*checkpoint));
      options.preferPackageSources = false;
      result = parse(std::move(inputs));
      queries.schedule(result);
      result =
          Frontend(options).analyzeParsed(request.entry(), std::move(result));
    }
    queries.preferredSources = result.preferredPackageSources;
    queries.retriedSources = result.retriedPackageSources;
    if (!clean() || result.cancelled)
      queries.sourceOutline.clear();
  }
  if (judgesBuild)
    judged = buildCheck.print(result);
  if (auditDiagnostics && result.canGenerateCode())
    result.diagnostics = std::move(*auditDiagnostics);
  // Admission must see the diagnostics of the final build, including warnings
  // suppressed by the package or project after MIR inspection.
  result = finish(std::move(result));
  if (judgesBuild || recordsPart)
    buildCheck.record(result, recordsPart);
  if (result.qualifiedRegions) {
    // These rows come from the same complete judgment that admitted the
    // producer, even when no comparison has been requested.
    const auto report = std::move(result.qualifiedRegions);
    (void)recordRegionRows(result, *report, false, RegionRecordMode::Store,
                           false);
  }
  if (judged && artifact && result.canGenerateCode())
    std::cerr << formatLinkedBodies(result, *judged);
  return result;
}

// A program that reaches a function without a body has no borrow proof. The
// frontend reports no error then, because an editor shows such a program as
// valid. A command that fails for this reason has to name the function.
FrontendResult
analyze(const CompilationRequest &request, CompilationInputs inputs,
        ProgressObserver *progress, bool artifact, bool reachedCodeOnly = false,
        std::shared_ptr<const CheckedPackageEntries> application = {}) {
  // Only an analysis that may lack definitions is repeated. It needs the same
  // inputs, because an interface of a compiled library is in no file.
  std::optional<CompilationInputs> again;
  if (artifact && request.borrowCheck().needsProof() &&
      !request.requiresFunctionDefinitions() && !request.requiresEntryPoint() &&
      !request.applicationBodies())
    again = inputs;
  auto result = analyzeOnce(request, std::move(inputs), progress, artifact,
                            reachedCodeOnly, std::move(application));
  if (!request.borrowCheck().needsProof() || result.cancelled ||
      result.canGenerateCode() || hasErrorDiagnostics(result.diagnostics))
    return result;
  if (again) {
    auto explained =
        analyzeOnce(request.withDefinitionClosure(), std::move(*again),
                    progress, artifact, reachedCodeOnly, {});
    if (explained.cancelled || hasErrorDiagnostics(explained.diagnostics))
      return explained;
  }
  result.diagnostics.push_back(makeDiagnostic(
      DiagnosticId::RegionProofIncomplete,
      SourceSpan{request.entry().string(), 0, 0, 1}, {"the complete program"}));
  return result;
}

LoweredProgramBuild sealBackendInput(const CompilationRequest &request,
                                     const FrontendResult &frontend,
                                     OptimizedProgram &optimizedProgram) {
  const PhaseTimeScope timeScope("gti-lowered-program");
  // The frontend verified the source MIR. Under validation, the pipeline also
  // verified its input and the coherence of its output on exactly these
  // programs and records, which the builder need not repeat; an ordinary
  // compile does not check the optimizer's work at all.
  const OptimizationReport &report = optimizedProgram.report;
  const bool validate = loweredProgramSealValidation();
  const LoweredProgramVerifiedInputs verified{
      .sourceMirVerified = report.inputVerification.valid(),
      .optimizedMirVerified = !validate,
      .optimizationCoherenceVerified =
          !validate ||
          (report.verificationEnabled && report.outputVerification.valid())};
  return LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir,
      optimizedProgram.sourceMir(), std::move(optimizedProgram.mir),
      optimizedProgram.report.transformations, request.target(), verified,
      optimizedProgram.nativeRegionProof());
}

} // namespace

FrontendResult detail::analyzeForArtifact(
    const CompilationRequest &request, CompilationInputs inputs,
    ProgressObserver *progress,
    std::shared_ptr<const CheckedPackageEntries> application) {
  // A library has to prove each of its bodies, and no program that uses it can
  // define a function for it. Ask for the definitions at once, so that the
  // error names the missing function and not the body that calls it.
  if (request.borrowCheck().needsProof() && request.applicationBodies() &&
      !request.requiresFunctionDefinitions())
    return analyzeForArtifact(request.withDefinitionClosure(),
                              std::move(inputs), progress,
                              std::move(application));
  return analyze(request, std::move(inputs), progress, true,
                 request.backend() == BackendKind::Llvm,
                 std::move(application));
}

static std::string
selectionIdentity(const ApplicationRegionLinkSelection &selection) {
  Sha256 hash;
  hash.update(selection.ownersComplete ? "complete" : "pending");
  for (const auto &object : selection.objectDigests)
    hash.update(object);
  hash.update(encodeRegionLinkRecords(selection.inventory, selection.rows));
  for (const auto &owner : selection.generatedAbiOwners) {
    hash.update("generated:");
    hash.update(std::to_string(owner.objectIndex));
    hash.update(":");
    hash.update(std::to_string(static_cast<unsigned>(*owner.generatedAbi)));
    hash.update(":");
    hash.update(std::to_string(owner.symbol.size()));
    hash.update(":");
    hash.update(owner.symbol);
  }
  for (const auto &requirement : selection.pendingNativeRequirements) {
    hash.update("pending-native:");
    hash.update(std::to_string(requirement.objectIndex));
    hash.update(":");
    hash.update(std::to_string(static_cast<unsigned>(requirement.kind)));
    hash.update(";");
  }
  return hash.finishHex();
}

std::optional<ApplicationRegionLinkSelection>
detail::bindApplicationRegionLinkSelection(
    const RegionLinkRecords &records, const RegionLinkBodyNames &owners,
    const LlvmMaterialization &materialization,
    const BackendArtifact &artifact) {
  if (!records.first || artifact.kind != BackendArtifactKind::Object ||
      artifact.objects.empty() ||
      artifact.objects.size() != materialization.objectDigests.size())
    return std::nullopt;
  const auto hash = [](std::string_view bytes) {
    Sha256 hash;
    hash.update(bytes);
    return hash.finishHex();
  };
  ApplicationRegionLinkSelection selection;
  selection.inventory = *records.first;
  selection.rows = records.second;
  if (!materialization.complete || materialization.definitions.empty())
    selection.pendingOwners.emplace_back("native-owner capture incomplete");
  std::set<std::size_t> memoryUnits;
  for (const auto &requirement : materialization.pendingNativeRequirements) {
    if (requirement.kind !=
            LlvmNativeRequirementKind::GeneratedAbiMemoryServices ||
        requirement.objectIndex >= artifact.objects.size() ||
        !memoryUnits.insert(requirement.objectIndex).second)
      return std::nullopt;
  }
  // An originator introduces this barrier for the entire emitted unit set,
  // including units where no generated definition survives optimization.
  if (!memoryUnits.empty() && memoryUnits.size() != artifact.objects.size())
    return std::nullopt;
  selection.pendingNativeRequirements =
      materialization.pendingNativeRequirements;
  std::set<std::pair<std::size_t, std::string>> symbols;
  for (const auto &definition : materialization.definitions) {
    if (definition.symbol.empty() ||
        definition.objectIndex >= artifact.objects.size() ||
        !symbols.emplace(definition.objectIndex, definition.symbol).second) {
      selection.pendingOwners.push_back("native:" + definition.symbol);
      continue;
    }
    if (definition.generatedAbi) {
      if (definition.body ||
          *definition.generatedAbi !=
              LlvmGeneratedAbiOperation::FailureOriginatorV1 ||
          !memoryUnits.contains(definition.objectIndex)) {
        selection.pendingOwners.push_back("generated ABI provenance:" +
                                          definition.symbol);
      } else {
        // Ownership is known, but no RegionRelations row is invented. Runtime
        // services must be independently proved before this can become a unit.
        selection.generatedAbiOwners.push_back(definition);
      }
      continue;
    }
    if (!definition.body) {
      selection.pendingOwners.push_back("native:" + definition.symbol);
      continue;
    }
    const auto found =
        owners.find({definition.body->kind, definition.body->owner});
    if (found == owners.end() || found->second.empty()) {
      selection.pendingOwners.push_back("native:" + definition.symbol);
      continue;
    }
    if (!selection.inventory.positions.contains(found->second))
      selection.pendingOwners.push_back("body:" + found->second);
  }
  selection.ownersComplete = selection.pendingOwners.empty();
  for (std::size_t i = 0; i < artifact.objects.size(); ++i) {
    const auto &object = artifact.objects[i];
    if (object.empty() || hash(object) != materialization.objectDigests[i])
      return std::nullopt;
  }
  selection.objectDigests = materialization.objectDigests;
  try {
    selection.recordsDigest = selectionIdentity(selection);
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
  return selection;
}

const ApplicationRegionLinkSelection *
selectedApplicationRegionLinkRecords(const CompilationResult &result) {
  if (!result.succeeded() || !result.applicationRegionLinkSelection ||
      result.artifact->kind != BackendArtifactKind::Object)
    return nullptr;
  const auto &selection = *result.applicationRegionLinkSelection;
  if (!selection.ownersComplete || !selection.pendingOwners.empty() ||
      !selection.pendingNativeRequirements.empty() ||
      !selection.generatedAbiOwners.empty() ||
      selection.objectDigests.size() != result.artifact->objects.size() ||
      selection.objectDigests.empty())
    return nullptr;
  const auto hash = [](std::string_view bytes) {
    Sha256 hash;
    hash.update(bytes);
    return hash.finishHex();
  };
  try {
    if (selection.recordsDigest != selectionIdentity(selection))
      return nullptr;
  } catch (const std::invalid_argument &) {
    return nullptr;
  }
  for (std::size_t i = 0; i < selection.objectDigests.size(); ++i)
    if (selection.objectDigests[i] != hash(result.artifact->objects[i]))
      return nullptr;
  return &selection;
}

CompilationResult
detail::generateArtifact(const CompilationRequest &request,
                         FrontendResult frontend, Backend &backend,
                         ProgressObserver *progress, FrontendResult *retain,
                         const LlvmMaterialization *materialization) {
  CompilationResult result;
  RegionLinkRecords linkRecords;
  RegionLinkBodyNames linkOwners;
  if (materialization && frontend.regionLinkJudgments) {
    linkRecords = regionLinkRecordsForUnit(frontend, applicationScope);
    if (!linkRecords.first)
      std::cerr << "region-check native gap: source inventory unavailable\n";
    if (linkRecords.first) {
      linkOwners = regionLinkBodyNames(frontend);
      // Startup belongs to this fresh application only. Never save it as a
      // package body or reuse it for an edited entry point.
      if (frontend.mir.hostedStartupPlan()) {
        auto startup = hostedStartupRegionComparison(frontend);
        if (!startup)
          std::cerr
              << "region-check native gap: generated startup incomplete\n";
        if (!startup ||
            !linkRecords.first->positions
                 .emplace("hosted-startup", startup->positions)
                 .second ||
            !linkRecords.second.emplace("hosted-startup", std::move(*startup))
                 .second)
          linkRecords = {};
      }
    }
  }
  result.testCases = std::move(frontend.testCases);
  if (!frontend.canGenerateCode()) {
    result.status = CompilationStatus::FrontendFailure;
    result.sources = std::move(frontend.sources);
    result.diagnostics = std::move(frontend.diagnostics);
    return result;
  }

  ProgressScope optimizationProgress(progress, ProgressPhase::Optimizing);
  const OptimizationPipeline optimizationPipeline;
  OptimizedProgram optimizedProgram = [&] {
    const PhaseTimeScope timeScope("gti-optimize");
    const OptimizationResult optimizations = optimizationPipeline.run(
        frontend.hir, request.optimization(), request.target());
    return optimizationPipeline.run(OptimizationRequest{
        .hir = frontend.hir,
        .mir = std::move(frontend.mir),
        .level = request.optimization(),
        .target = request.target(),
        .options = {.verifyMir = loweredProgramSealValidation()},
        .compatibility = &optimizations,
        .nativeProof = frontend.nativeRegionProof()});
  }();
  optimizationProgress.finish();
  if (!optimizedProgram.valid()) {
    result.status = CompilationStatus::MirVerificationFailure;
    result.sources = std::move(frontend.sources);
    result.diagnostics = std::move(frontend.diagnostics);
    result.mirErrors =
        optimizedProgram.report.inputVerification.valid()
            ? std::move(optimizedProgram.report.outputVerification.errors)
            : std::move(optimizedProgram.report.inputVerification.errors);
    return result;
  }

  const OptimizationOutputRequest &optimizationOutputs =
      request.optimizationOutputs();
  if (optimizationOutputs.capturePreMir) {
    result.preOptimizationMir =
        MirPrinter().print(optimizedProgram.sourceMir());
  }
  if (optimizationOutputs.capturePostMir) {
    result.postOptimizationMir = MirPrinter().print(optimizedProgram.mir);
  }
  if (optimizationOutputs.captureReport) {
    result.optimizationReport = optimizedProgram.report;
  }

  // Draft RFC 0015: a completing frame calls the scheduler's completion
  // hook, which `std.async` declares.
  // Synchronous code consumes a task only through `std::async::run`, so an
  // executable whose async bodies are reachable imports that module. A frame
  // without the target (an async body kept for a program that lacks the run
  // queue) stops here with a source diagnostic instead of reaching a backend.
  std::vector<Diagnostic> asyncStops;
  const auto asyncStop = [&](std::optional<SourceSpan> span) {
    if (!span) {
      const SourceUnit *entryUnit =
          std::as_const(frontend.sourceGraph)
              .findUnit(frontend.sourceGraph.entryUnit());
      span = SourceSpan{entryUnit ? entryUnit->path.string()
                                  : request.entry().string(),
                        0, 0, 1};
    }
    asyncStops.push_back(makeDiagnostic(
        "GTI-S2131", DiagnosticPhase::Semantics, *span,
        "An async function in a program needs the task run queue: import "
        "std.async and start the outermost task with std::async::run."));
  };
  for (const MirLambdaInstance &instance :
       optimizedProgram.mir.lambdaInstances()) {
    if (!instance.async || instance.async->completionTarget)
      continue;
    const HirLambda *source = frontend.hir.findLambda(instance.id);
    asyncStop(source != nullptr && source->source != nullptr &&
                      source->source->asyncKeyword()
                  ? std::optional{tokenSpan(*source->source->asyncKeyword())}
                  : std::nullopt);
  }
  for (const MirFunctionInstance &instance :
       optimizedProgram.mir.functionInstances()) {
    if (!instance.async || instance.async->completionTarget)
      continue;
    std::optional<SourceSpan> span;
    if (const HirFunctionInstance *source =
            instance.id <= frontend.hir.functionInstances().size()
                ? &frontend.hir.functionInstances()[instance.id - 1]
                : nullptr;
        source != nullptr && source->id == instance.id &&
        source->source != nullptr)
      span = tokenSpan(source->source->name());
    asyncStop(std::move(span));
  }
  if (!asyncStops.empty()) {
    result.status = CompilationStatus::FrontendFailure;
    result.sources = std::move(frontend.sources);
    result.diagnostics = std::move(frontend.diagnostics);
    result.diagnostics.insert(result.diagnostics.end(),
                              std::make_move_iterator(asyncStops.begin()),
                              std::make_move_iterator(asyncStops.end()));
    return result;
  }

  std::string backendName = "unknown";
  try {
    backendName = backend.name();
  } catch (...) {
    // A backend name is presentation metadata, not permission to let a
    // backend exception escape the reusable compilation boundary.
  }
  const SourceUnit *entry = std::as_const(frontend.sourceGraph)
                                .findUnit(frontend.sourceGraph.entryUnit());
  const SourceSpan entrySpan{
      entry ? entry->path.string() : request.entry().string(), 0, 0, 1};
  if (retain)
    result.sources = frontend.sources;
  else
    result.sources = std::move(frontend.sources);
  result.diagnostics = std::move(frontend.diagnostics);
  const auto backendFailure = [&](std::string detail) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-B0001", DiagnosticPhase::Backend, entrySpan,
        "Internal compiler error: backend failed while generating a "
        "representation.");
    diagnostic.hints.emplace_back(
        "Report this as a GTI compiler bug and include this diagnostic, the "
        "GTI version, selected target, optimization level, and a reduced "
        "source input when possible, together with the saved backend "
        "diagnostics.");
    result.status = CompilationStatus::BackendFailure;
    result.backendFailureDetails = "Backend: " + backendName +
                                   "\nStage: representation generation\n" +
                                   "Detail: " + detail + "\n";
    result.diagnostics.emplace_back(std::move(diagnostic));
    return result;
  };
  const auto backendLimitation = [&](const BackendUnsupportedError &error) {
    Diagnostic diagnostic =
        makeDiagnostic("GTI-B0003", DiagnosticPhase::Backend,
                       error.location().value_or(entrySpan),
                       "The selected backend does not yet support this valid "
                       "GTI program: " +
                           std::string(error.what()));
    result.status = CompilationStatus::BackendFailure;
    result.diagnostics.emplace_back(std::move(diagnostic));
    return result;
  };

  const ProgressScope emissionProgress(progress, ProgressPhase::Emitting,
                                       backendName);
  LoweredProgramBuild loweredBuild =
      sealBackendInput(request, frontend, optimizedProgram);
  if (retain) {
    *retain = std::move(frontend);
    retain->mir = std::move(optimizedProgram).takeSourceMir();
  } else {
    BackgroundRelease::release(std::exchange(frontend, {}));
    BackgroundRelease::release(std::exchange(optimizedProgram, {}));
  }
  if (!loweredBuild.valid()) {
    const std::string detail =
        loweredBuild.issues.empty()
            ? "unknown lowered-program construction failure"
            : loweredBuild.issues.front().detail;
    return backendFailure("lowered-program construction failed: " + detail);
  }
  LoweredProgram loweredProgram = std::move(*loweredBuild.program);

  try {
    const PhaseTimeScope timeScope("gti-backend");
    result.artifact = backend.generate(std::move(loweredProgram));
  } catch (const BackendUnsupportedError &exception) {
    return backendLimitation(exception);
  } catch (const std::exception &exception) {
    return backendFailure(exception.what());
  } catch (...) {
    return backendFailure("a non-standard exception was thrown");
  }
  result.status = CompilationStatus::Success;
  if (materialization && linkRecords.first)
    result.applicationRegionLinkSelection =
        detail::bindApplicationRegionLinkSelection(
            linkRecords, linkOwners, *materialization, *result.artifact);
  if (materialization && linkRecords.first) {
    if (!result.applicationRegionLinkSelection)
      std::cerr << "region-check native gap: cannot bind application objects\n";
    else
      for (const auto &owner :
           result.applicationRegionLinkSelection->pendingOwners)
        std::cerr << "region-check native gap: " << owner << '\n';
    if (result.applicationRegionLinkSelection)
      for (const auto &requirement :
           result.applicationRegionLinkSelection->pendingNativeRequirements)
        std::cerr << "region-check native gap: generated ABI memory services "
                     "pending for object "
                  << requirement.objectIndex << '\n';
  }
  return result;
}

CompilationRequest::CompilationRequest(
    std::filesystem::path entry, StandardLibraryLayout standardLibrary,
    TargetInfo target, OptimizationLevel optimization, CppStandard cppStandard,
    std::vector<PackageSourceRoot> packageSourceRoots,
    ConfigurationFlags configurationFlags,
    OptimizationOutputRequest optimizationOutputs, WarningPolicy warnings,
    bool debugInfo, PackageWarningPolicy packageWarnings,
    RawPointerAuditMode rawPointerAudit, ProgramRequest program,
    ConfigurationFlags declaredConfigurationFlags,
    bool rawPointerAuditLibraryFindings)
    : entryPath(std::move(entry)),
      standardLibraryLayout(std::move(standardLibrary)),
      targetInfo(std::move(target)), optimizationLevel(optimization),
      backendStandard(cppStandard),
      packageSourceRootSet(std::move(packageSourceRoots)),
      configuredFlags(std::move(configurationFlags)),
      declaredFlags(std::move(declaredConfigurationFlags)),
      requestedOptimizationOutputs(optimizationOutputs),
      requestedProgram(std::move(program)), warningPolicy(std::move(warnings)),
      packageWarningPolicy(std::move(packageWarnings)),
      sourceDebugInfo(debugInfo), rawPointerAuditMode(rawPointerAudit),
      reportLibraryAuditFindings(rawPointerAuditLibraryFindings) {
  if (targetInfo.build.profile == "direct") {
    targetInfo.build.optimization = static_cast<unsigned>(optimization);
    targetInfo.build.debugInfo = debugInfo;
  }
  normalizeConfigurationFlags(configuredFlags);
  normalizeConfigurationFlags(declaredFlags);
}

const std::filesystem::path &CompilationRequest::entry() const {
  return entryPath;
}

const StandardLibraryLayout &CompilationRequest::standardLibrary() const {
  return standardLibraryLayout;
}

const TargetInfo &CompilationRequest::target() const { return targetInfo; }

OptimizationLevel CompilationRequest::optimization() const {
  return optimizationLevel;
}

CppStandard CompilationRequest::cppStandard() const { return backendStandard; }

BackendKind CompilationRequest::backend() const { return selectedBackend; }

bool CompilationRequest::debugInfo() const { return sourceDebugInfo; }

LlvmInstrumentationMode CompilationRequest::llvmInstrumentation() const {
  return instrumentationMode;
}

RawPointerAuditMode CompilationRequest::rawPointerAudit() const {
  return rawPointerAuditMode;
}

bool CompilationRequest::rawPointerAuditLibraryFindings() const {
  return reportLibraryAuditFindings;
}

const std::vector<PackageSourceRoot> &
CompilationRequest::packageSources() const {
  return packageSourceRootSet;
}

const ConfigurationFlags &CompilationRequest::configurationFlags() const {
  return configuredFlags;
}

const ConfigurationFlags &
CompilationRequest::declaredConfigurationFlags() const {
  return declaredFlags;
}

const OptimizationOutputRequest &
CompilationRequest::optimizationOutputs() const {
  return requestedOptimizationOutputs;
}

const ProgramRequest &CompilationRequest::program() const {
  return requestedProgram;
}

const WarningPolicy &CompilationRequest::warnings() const {
  return warningPolicy;
}

const PackageWarningPolicy &CompilationRequest::packageWarnings() const {
  return packageWarningPolicy;
}

bool CompilationRequest::requiresEntryPoint() const {
  return entryPointRequired;
}

CompilationRequest CompilationRequest::forExecutable() const {
  CompilationRequest result = *this;
  result.entryPointRequired = requestedProgram.kind == ProgramKind::Executable;
  return result;
}

bool CompilationRequest::requiresFunctionDefinitions() const {
  return functionDefinitionsRequired;
}

CompilationRequest CompilationRequest::withDefinitionClosure() const {
  CompilationRequest result = *this;
  result.functionDefinitionsRequired = true;
  return result;
}

CompilationRequest CompilationRequest::withBackend(BackendKind backend) const {
  if (backend != BackendKind::Llvm &&
      instrumentationMode != LlvmInstrumentationMode::None)
    throw std::invalid_argument(
        "LLVM instrumentation requires the LLVM backend");
  CompilationRequest result = *this;
  result.selectedBackend = backend;
  return result;
}

CompilationRequest CompilationRequest::withLlvmInstrumentation(
    LlvmInstrumentationMode mode) const {
  static_cast<void>(llvmInstrumentationModeName(mode));
  if (mode != LlvmInstrumentationMode::None &&
      selectedBackend != BackendKind::Llvm)
    throw std::invalid_argument(
        "LLVM instrumentation requires the LLVM backend");
  CompilationRequest result = *this;
  result.instrumentationMode = mode;
  return result;
}

CompilationRequest CompilationRequest::withPackageSources(
    std::vector<PackageSourceRoot> roots) const {
  auto copy = *this;
  copy.packageSourceRootSet = std::move(roots);
  return copy;
}

CompilationInputs loadCompilationInputs(
    const CompilationRequest &request, ProgressObserver *progress,
    const std::unordered_map<std::string, std::string> &overrides) {
  SourceLoader sourceLoader;
  return loadCompilationInputs(request, sourceLoader, progress, overrides);
}

CompilationInputs loadCompilationInputs(
    const CompilationRequest &request, SourceLoader &sourceLoader,
    ProgressObserver *progress,
    const std::unordered_map<std::string, std::string> &overrides) {
  sourceLoader.setCompileLimits(request.compileLimits());
  CompilationInputs inputs;
  std::vector<std::filesystem::path> preludes{
      request.standardLibrary().prelude};
  if (request.program().testSuite) {
    preludes.push_back(request.standardLibrary().root / "std/string.gti");
    preludes.push_back(request.standardLibrary().root / "std/vector.gti");
  }
  {
    const PhaseTimeScope timeScope("gti-source-load");
    const ProgressScope loadProgress(progress, ProgressPhase::Loading);
    inputs.sourceGraph = sourceLoader.load(
        request.entry(), std::nullopt, preludes, overrides,
        {request.standardLibrary().root}, std::nullopt,
        request.packageSources(), request.target(),
        request.configurationFlags(), request.declaredConfigurationFlags(),
        request.includesPackageInterfaces());
    loadProgress.update({}, inputs.sourceGraph.sourceUnits().size(),
                        inputs.sourceGraph.sourceUnits().size());
  }
  inputs.sources = sourceLoader.sources();
  inputs.diagnostics = sourceLoader.errors();
  applyErrorLimit(inputs.diagnostics, request.compileLimits().errorLimit);
  inputs.sourceValid = !sourceLoader.hadError();
  std::erase_if(inputs.diagnostics, [&](const Diagnostic &diagnostic) {
    return request.warnings().suppresses(diagnostic) ||
           request.packageWarnings().suppresses(diagnostic, inputs.sourceGraph);
  });
  return inputs;
}

CompilationResult compileWithBackend(const CompilationRequest &request,
                                     Backend &backend,
                                     ProgressObserver *progress) {
  return compileWithBackend(request, loadCompilationInputs(request, progress),
                            backend, progress);
}

CompilationResult compileWithBackend(const CompilationRequest &request,
                                     CompilationInputs inputs, Backend &backend,
                                     ProgressObserver *progress) {
  return detail::generateArtifact(request,
                                  analyze(request, std::move(inputs), progress,
                                          true, backend.reachedCodeOnly()),
                                  backend, progress);
}

CheckResult checkCompilation(const CompilationRequest &request,
                             ProgressObserver *progress) {
  return checkCompilation(request, loadCompilationInputs(request, progress),
                          progress);
}

CheckResult checkCompilation(const CompilationRequest &request,
                             CompilationInputs inputs,
                             ProgressObserver *progress) {
  FrontendResult frontend =
      analyze(request, std::move(inputs), progress, false);
  CheckResult result;
  result.sources = std::move(frontend.sources);
  result.diagnostics = std::move(frontend.diagnostics);
  result.status = frontend.canGenerateCode() ? CheckStatus::Success
                                             : CheckStatus::FrontendFailure;
  return result;
}

bool cppBackendAvailable() noexcept { return GTI_HAS_CPP_BACKEND != 0; }

std::string_view cppBackendUnavailableMessage() noexcept {
  return "the C++ backend is not included in this toolchain; it is frozen and "
         "built only with -DGTI_ENABLE_CPP_BACKEND=ON. Use the default LLVM "
         "backend.";
}

namespace {

// Constructs the frozen C++ backend, or reports that this toolchain omits it.
std::unique_ptr<Backend> makeCppBackend(const CompilationRequest &request) {
#if GTI_HAS_CPP_BACKEND
  return std::make_unique<CppBackend>(request.cppStandard(),
                                      request.debugInfo());
#else
  (void)request;
  throw std::invalid_argument(std::string(cppBackendUnavailableMessage()));
#endif
}

} // namespace

CompilationResult compileToCpp(const CompilationRequest &request,
                               ProgressObserver *progress) {
  if (request.llvmInstrumentation() != LlvmInstrumentationMode::None)
    throw std::invalid_argument(
        "LLVM instrumentation requires the LLVM backend");
  const std::unique_ptr<Backend> backend = makeCppBackend(request);
  return compileWithBackend(request.withDefinitionClosure(), *backend,
                            progress);
}

namespace {

LlvmCodegenOptimization
llvmCodegenOptimization(OptimizationLevel optimization) {
  switch (optimization) {
  case OptimizationLevel::O0:
    return LlvmCodegenOptimization::None;
  case OptimizationLevel::O1:
    return LlvmCodegenOptimization::Less;
  case OptimizationLevel::O2:
    return LlvmCodegenOptimization::Default;
  case OptimizationLevel::O3:
    return LlvmCodegenOptimization::Aggressive;
  }
  throw std::logic_error("unknown optimization level");
}

} // namespace

LlvmBackendOptions llvmBackendOptions(const CompilationRequest &request) {
  return {.optimization = llvmCodegenOptimization(request.optimization()),
          .debugInfo = request.debugInfo(),
          .instrumentation = request.llvmInstrumentation(),
          .codegen = request.llvmCodegenUnits()};
}

namespace {

std::unique_ptr<Backend>
selectedBackend(const CompilationRequest &request,
                LlvmCodegenUnitCache *unitCache = nullptr,
                LlvmPackageCode *packageCode = nullptr,
                LlvmMaterialization *materialization = nullptr) {
  switch (request.backend()) {
  case BackendKind::Cpp:
    return makeCppBackend(request);
  case BackendKind::Llvm: {
    auto options = llvmBackendOptions(request);
    options.unitCache = unitCache;
    options.packageCode = packageCode;
    options.materialization = materialization;
    return std::make_unique<LlvmBackend>(options);
  }
  }
  throw std::logic_error("unknown executable backend selection");
}

} // namespace

CompilationResult compileToSelectedBackend(const CompilationRequest &request,
                                           ProgressObserver *progress) {
  std::unique_ptr<Backend> backend = selectedBackend(request);
  return compileWithBackend(request.withDefinitionClosure(), *backend,
                            progress);
}

CompilationResult
compileToSelectedBackend(const CompilationRequest &request,
                         CompilationInputs inputs, ProgressObserver *progress,
                         LlvmCodegenUnitCache *unitCache,
                         detail::ApplicationRecords *records) {
  auto compile = request.withDefinitionClosure();
  auto packageCode = inputs.packageCode;
  if (records) {
    std::optional<std::string> writtenEntry;
    if (compile.program().testSuite) {
      const auto &graph = inputs.sourceGraph;
      if (const auto *entry = graph.findUnit(graph.entryUnit()))
        if (const auto *source = inputs.sources.find(entry->path.string()))
          writtenEntry = *source;
    }
    // The region check judges every body from its source, so nothing is taken
    // from the records and such an analysis could not match them.
    if (!request.borrowCheck().needsProof() && records->load(inputs)) {
      if (auto result = detail::compileEdited(compile, inputs, progress,
                                              *records, writtenEntry))
        return std::move(*result);
    }
    inputs.recordWrittenUses = records->canSave();
    auto frontend =
        detail::analyzeForArtifact(compile, std::move(inputs), progress);
    LlvmBaseDefinitions definitions;
    LlvmMaterialization materialization;
    auto options = llvmBackendOptions(compile);
    if (frontend.regionLinkJudgments)
      options.materialization = &materialization;
    options.unitCache = unitCache;
    options.packageCode = packageCode.get();
    options.baseDefinitions = &definitions;
    options.storage = &definitions.storage;
    LlvmBackend backend(options);
    FrontendResult built;
    auto result =
        detail::generateArtifact(compile, std::move(frontend), backend,
                                 progress, &built, options.materialization);
    if (result.succeeded() && !definitions.bodies.empty()) {
      const PhaseTimeScope timeScope("gti-save-records");
      records->save(built, definitions, result.diagnostics,
                    result.artifact->objects, result.testCases, writtenEntry);
    }
    return result;
  }
  FrontendResult frontend =
      detail::analyzeForArtifact(compile, std::move(inputs), progress);
  LlvmMaterialization materialization;
  auto *observe = frontend.regionLinkJudgments ? &materialization : nullptr;
  auto backend =
      selectedBackend(compile, unitCache, packageCode.get(), observe);
  return detail::generateArtifact(compile, std::move(frontend), *backend,
                                  progress, nullptr, observe);
}

std::optional<CompilationResult>
detail::compileEdited(const CompilationRequest &request,
                      CompilationInputs inputs, ProgressObserver *progress,
                      ApplicationRecords &records,
                      const std::optional<std::string> &writtenEntry) {
  const auto packageCode = inputs.packageCode;
  FrontendResult frontend;
  std::optional<LlvmReplacement> replacement;
  std::shared_ptr<const CheckedPackageEntries> application;
  // Each change to what the callers of a function rely on adds them.
  // Bound expensive frontend retries. If the precise rounds still
  // propagate new facts, check the rest of the caller closure together.
  constexpr int preciseRounds = 8;
  int round = 0;
  std::vector<LlvmStorage> storage;
  CompilationResult result;
  FrontendResult built;
  std::vector<std::string> symbols;
  std::set<std::string> data;
  std::set<HirClassInstanceId> allocated;
  inputs.recordWrittenUses = true;
  for (;; ++round) {
    if (round > preciseRounds)
      return records.miss("too many functions depend on the edited ones"),
             std::nullopt;
    application = records.entries();
    frontend = analyzeForArtifact(request, inputs, progress, application);
    if (!frontend.canGenerateCode() ||
        !ApplicationRecords::recordable(frontend.diagnostics)) {
      if (!records.settles(frontend))
        return records.missForDiagnostics(frontend), std::nullopt;
      result.status = CompilationStatus::FrontendFailure;
      result.sources = std::move(frontend.sources);
      result.testCases = std::move(frontend.testCases);
      result.diagnostics = records.refuse(std::move(frontend));
      if (detail::compareEdits())
        detail::compareRefusedEdit(request, std::move(inputs), *application,
                                   result.diagnostics, progress);
      return result;
    }
    const PhaseTimeScope timeScope("gti-match-records");
    replacement = records.replacement(frontend, round + 1 == preciseRounds);
    if (!replacement) {
      if (!records.widened())
        return std::nullopt;
      continue;
    }
    records.explain(frontend, round + 1);
    std::vector<std::string> missing;
    replacement->missing = &missing;
    replacement->symbols = &symbols;
    allocated.clear();
    replacement->allocated = &allocated;
    data.clear();
    replacement->data = &data;
    auto options = llvmBackendOptions(request);
    options.codegen = {.threads = options.codegen.threads};
    options.packageCode = packageCode.get();
    options.replacement = &*replacement;
    storage.clear();
    options.storage = &storage;
    LlvmBackend backend(options);
    result = generateArtifact(request, std::move(frontend), backend, progress,
                              &built);
    replacement->missing = nullptr;
    if (missing.empty()) {
      if (!result.succeeded() || records.keepsStorage(storage))
        break;
      if (!records.widened())
        return std::nullopt;
      replacement.reset();
      continue;
    }
    if (!records.compileFirst(missing))
      return std::nullopt;
    replacement.reset();
  }
  if (!result.succeeded() || result.artifact->objects.empty()) {
    std::string reason = "an edited function needs more than its own code";
    if (result.backendFailureDetails) {
      const auto &details = *result.backendFailureDetails;
      constexpr std::string_view label = "Detail: ";
      if (const auto at = details.find(label); at != std::string::npos)
        reason +=
            ": " + details.substr(at + label.size(),
                                  details.find('\n', at) - at - label.size());
    } else if (!result.mirErrors.empty()) {
      reason += ": " + result.mirErrors.front().message;
    } else if (!result.diagnostics.empty()) {
      reason += ": " + result.diagnostics.front().message;
    }
    return records.miss(reason), std::nullopt;
  }
  records.adoptStorage(*replacement);
  result.diagnostics = records.warnings(std::move(result.diagnostics));
  std::optional<FrontendResult> whole;
  if (detail::compareEdits())
    whole = detail::compareAcceptedEdit(
        request, inputs, std::move(application), *replacement, records.data(),
        records.functionAt(), result.diagnostics, records.packageSources(),
        progress);
  result.artifact->objects =
      records.link(std::move(result.artifact->objects), std::move(symbols));
  {
    const PhaseTimeScope timeScope("gti-save-records");
    if (records.canSave()) {
      // Without it, the next edit would redo what changed in this one as well,
      // and report it as its own.
      if (!records.advance(built, *replacement, storage, result.diagnostics,
                           result.testCases, writtenEntry))
        return records.miss("the edited program cannot be recorded"),
               std::nullopt;
      if (whole) {
        records.compareCode(*whole, built, *replacement);
        records.compare(*whole, built, *replacement, result.testCases,
                        writtenEntry);
        records.writeCode(*whole);
      } else {
        records.dropCode();
      }
      records.write();
    }
  }
  return result;
}

CompilationResult compileToCpp(const CompilationRequest &request,
                               CompilationInputs inputs,
                               ProgressObserver *progress) {
  if (request.llvmInstrumentation() != LlvmInstrumentationMode::None)
    throw std::invalid_argument(
        "LLVM instrumentation requires the LLVM backend");
  const std::unique_ptr<Backend> backend = makeCppBackend(request);
  return compileWithBackend(request.withDefinitionClosure(), std::move(inputs),
                            *backend, progress);
}

CompilationResult compileToNativeHeader(const CompilationRequest &request,
                                        ProgressObserver *progress) {
  NativeHeaderBackend backend;
  return compileWithBackend(request, backend, progress);
}

CompilationResult compileToMir(const CompilationRequest &request,
                               ProgressObserver *progress) {
  MirBackend backend;
  return compileWithBackend(request, backend, progress);
}

CompilationResult compileToMir(const CompilationRequest &request,
                               MirBackendOptions options,
                               ProgressObserver *progress) {
  MirBackend backend(options);
  return compileWithBackend(request, backend, progress);
}

CompilationResult compileToLlvmIr(const CompilationRequest &request,
                                  ProgressObserver *progress) {
  if (request.debugInfo() ||
      request.llvmInstrumentation() != LlvmInstrumentationMode::None)
    throw std::invalid_argument(
        "textual LLVM IR emission supports neither debug info nor "
        "instrumentation");
  const CompilationRequest llvm = request.withBackend(BackendKind::Llvm);
  LlvmBackendOptions options = llvmBackendOptions(llvm);
  options.textualIr = true;
  LlvmBackend backend(options);
  return compileWithBackend(llvm.withDefinitionClosure(), backend, progress);
}

CompilationResult compileToBorrowDependencies(const CompilationRequest &request,
                                              ProgressObserver *progress) {
  FrontendResult frontend = analyze(
      request, loadCompilationInputs(request, progress), progress, true);
  CompilationResult result;
  result.testCases = frontend.testCases;
  if (!frontend.canGenerateCode()) {
    result.status = CompilationStatus::FrontendFailure;
    result.sources = std::move(frontend.sources);
    result.diagnostics = std::move(frontend.diagnostics);
    return result;
  }
  try {
    result.artifact =
        BackendArtifact{.kind = BackendArtifactKind::Source,
                        .contents = borrowDependencyReport(frontend),
                        .extension = ".json"};
    result.status = CompilationStatus::Success;
  } catch (const std::exception &error) {
    result.status = CompilationStatus::BackendFailure;
    result.backendFailureDetails =
        std::string("Backend: borrow-dependencies\nDetail: ") + error.what() +
        "\n";
  }
  result.sources = std::move(frontend.sources);
  result.diagnostics = std::move(frontend.diagnostics);
  return result;
}

} // namespace lang::driver
