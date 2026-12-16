#include "gti/driver/compilation.h"

#include "gti/application_functions.h"
#include "gti/background_release.h"
#include "gti/instance_identities.h"
#include "gti/preparation_census.h"

#include "application_records.h"
#include "compilation_pipeline.h"
#include "compiled_module_archive.h"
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
#include "gti/source_loader.h"
#include "gti/support.h"
#include "verified_units.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace lang::driver {
namespace {

// `artifact` is set when the result is compiled. `check` reports every
// declaration's diagnostics, so it lowers library declarations completely.
FrontendResult analyze(const CompilationRequest &request,
                       CompilationInputs inputs, ProgressObserver *progress,
                       bool artifact, bool reachedCodeOnly = false) {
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
  options.rawPointerAudit = request.rawPointerAudit();
  options.reportLibraryAuditFindings = request.rawPointerAuditLibraryFindings();
  options.limits = request.compileLimits();
  options.program = request.program();
  options.cache = request.frontendReuse().parses;
  options.mirVerificationCache = request.frontendReuse().mir;
  options.mirLoweringJobs = request.mirLoweringJobs();
  options.hirExpressions = request.frontendReuse().hirExpressions;
  options.testCatalogHint = request.frontendReuse().testCatalog;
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
  const bool sourceBodies = !artifact || request.program().testSuite ||
                            options.rawPointerAudit != RawPointerAuditMode::Off;
  // Imported package tables have source IDs scoped to this graph. Detach
  // them before include-fix trials and on exceptional exit. Producers use
  // a fresh, write-only table on their private verification cache.
  struct ExpansionScope {
    MirVerificationCache *cache = nullptr;
    void clear() {
      if (cache)
        cache->packageExpansions.clear();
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
    addIncludeSuggestions(result, suggestionOptions, request.entry(),
                          {request.standardLibrary().prelude}, {},
                          {request.standardLibrary().root},
                          request.packageSources());
    result.hadSuppressedDiagnostics =
        std::erase_if(result.diagnostics, [&](const Diagnostic &diagnostic) {
          return request.warnings().suppresses(diagnostic) ||
                 request.packageWarnings().suppresses(diagnostic,
                                                      result.sourceGraph);
        }) != 0;
    detail::restoreInstalledDiagnosticSources(result);
    return result;
  };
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
  auto parseOptions = options;
  if (inputs.unitQueries)
    parseOptions.stopAfter = FrontendPhase::Parsing;
  FrontendResult result =
      Frontend(parseOptions)
          .analyzeLoaded(request.entry(), std::move(inputs.sourceGraph),
                         std::move(inputs.sources),
                         std::move(inputs.diagnostics), inputs.sourceValid);
  if (inputs.unitQueries) {
    inputs.unitQueries->schedule(result);
    result =
        Frontend(options).analyzeParsed(request.entry(), std::move(result));
    if (!result.canGenerateCode() || !result.diagnostics.empty() ||
        result.hadSuppressedDiagnostics)
      inputs.unitQueries->current.clear();
  }
  if (auditDiagnostics && result.canGenerateCode())
    result.diagnostics = std::move(*auditDiagnostics);
  return finish(std::move(result));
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
      optimizedProgram.sourceMir, std::move(optimizedProgram.mir),
      optimizedProgram.report.transformations, request.target(), verified);
}

} // namespace

FrontendResult detail::analyzeForArtifact(const CompilationRequest &request,
                                          CompilationInputs inputs,
                                          ProgressObserver *progress) {
  return analyze(request, std::move(inputs), progress, true,
                 request.backend() == BackendKind::Llvm);
}

CompilationResult detail::generateArtifact(const CompilationRequest &request,
                                           FrontendResult frontend,
                                           Backend &backend,
                                           ProgressObserver *progress,
                                           FrontendResult *retain) {
  CompilationResult result;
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
        .compatibility = &optimizations});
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
    result.preOptimizationMir = MirPrinter().print(optimizedProgram.sourceMir);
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
    retain->mir = std::move(optimizedProgram.sourceMir);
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
                LlvmPackageCode *packageCode = nullptr) {
  switch (request.backend()) {
  case BackendKind::Cpp:
    return makeCppBackend(request);
  case BackendKind::Llvm: {
    auto options = llvmBackendOptions(request);
    options.unitCache = unitCache;
    options.packageCode = packageCode;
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
    std::optional<prep::InstructionScope> loadScope("records-load");
    if (records->load(inputs)) {
      loadScope.reset();
      std::optional<prep::InstructionScope> editedScope("compile-edited");
      if (auto result =
              detail::compileEdited(compile, inputs, progress, *records))
        return std::move(*result);
    }
    loadScope.reset();
    std::optional<prep::InstructionScope> analysisScope("fallback-analysis");
    auto frontend =
        detail::analyzeForArtifact(compile, std::move(inputs), progress);
    analysisScope.reset();
    const prep::InstructionScope generateScope("fallback-generate-and-save");
    LlvmBaseDefinitions definitions;
    auto options = llvmBackendOptions(compile);
    options.unitCache = unitCache;
    options.packageCode = packageCode.get();
    options.baseDefinitions = &definitions;
    LlvmBackend backend(options);
    FrontendResult built;
    auto result = detail::generateArtifact(compile, std::move(frontend),
                                           backend, progress, &built);
    if (result.succeeded() && !definitions.bodies.empty()) {
      const PhaseTimeScope timeScope("gti-save-records");
      records->save(built, definitions, result.diagnostics,
                    result.artifact->objects);
    }
    return result;
  }
  FrontendResult frontend =
      detail::analyzeForArtifact(compile, std::move(inputs), progress);
  auto backend = selectedBackend(compile, unitCache, packageCode.get());
  return detail::generateArtifact(compile, std::move(frontend), *backend,
                                  progress);
}

namespace {

// Off by default. With GTI_EDIT_COMPARE=1 an accepted edit is also analysed
// and generated whole. Its diagnostics, the dynamic call inventory of every
// view the edited program has, and the LLVM IR of every function the edited
// build defines must equal the whole build's; any difference aborts.
bool compareEdits() {
  const char *value = std::getenv("GTI_EDIT_COMPARE");
  return value && std::string_view(value) == "1";
}

[[noreturn]] void editDiffers(const std::string &what) {
  std::fprintf(stderr, "gti edit compare: %s differs from a whole build\n",
               what.c_str());
  std::abort();
}

std::string diagnosticText(const std::vector<Diagnostic> &diagnostics) {
  std::vector<std::string> rows;
  for (const auto &diagnostic : diagnostics)
    rows.push_back(diagnostic.code + " " + diagnostic.primary.source + ":" +
                   std::to_string(diagnostic.primary.start) + "-" +
                   std::to_string(diagnostic.primary.end) + " " +
                   diagnostic.message);
  std::ranges::sort(rows);
  std::string text;
  for (const auto &row : rows)
    text += row + "\n";
  return text;
}

void compareAcceptedEdit(const CompilationRequest &request,
                         const CompilationInputs &whole,
                         const CompilationInputs &edited,
                         const LlvmReplacement &replacement,
                         const std::vector<Diagnostic> &diagnostics,
                         ProgressObserver *progress) {
  auto part = detail::analyzeForArtifact(request, edited, progress);
  auto all = detail::analyzeForArtifact(request, whole, progress);
  if (!all.canGenerateCode() || !part.canGenerateCode())
    editDiffers("whether code can be generated");
  if (diagnosticText(diagnostics) != diagnosticText(all.diagnostics))
    editDiffers("the diagnostics");
  {
    const auto partIds = persistentInstanceIdentities(part.semantics, part.hir);
    const auto allIds = persistentInstanceIdentities(all.semantics, all.hir);
    const auto partInventory = applicationInventory(
        part.semantics, part.sourceGraph, part.hir, part.mir, partIds, true);
    const auto allInventory = applicationInventory(
        all.semantics, all.sourceGraph, all.hir, all.mir, allIds, false);
    if (partInventory.has_value() != allInventory.has_value())
      editDiffers("whether a dynamic call inventory forms");
    // The edited program also assumes what omitted code may still create;
    // only those assumptions may be extra.
    std::set<std::pair<std::string, std::string>> assumed;
    const auto shapes = applicationClassShapes(part.semantics, part.hir);
    for (const auto &[view, hidden] : part.hir.hiddenImplementations())
      for (const auto &row : hidden)
        assumed.emplace(shapes.at(view - 1), row.first);
    if (partInventory)
      for (const auto &[view, entries] : partInventory->implementations) {
        const auto found = allInventory->implementations.find(view);
        if (found == allInventory->implementations.end())
          editDiffers("the presence of view " + view);
        for (const auto &[type, borrowFree] : found->second)
          if (const auto same = entries.find(type);
              same == entries.end() || same->second != borrowFree)
            editDiffers("implementation " + type + " of view " + view);
        for (const auto &row : entries)
          if (!found->second.contains(row.first) &&
              !assumed.contains({view, row.first}))
            editDiffers("implementation " + row.first + " of view " + view);
      }
  }
  // The verified MIR of each compiled body. Program-wide numbering differs
  // between the two programs: instance references are compared by their
  // persistent identity, and allocation-order ids by first occurrence.
  const auto partIds = persistentInstanceIdentities(part.semantics, part.hir);
  const auto allIds = persistentInstanceIdentities(all.semantics, all.hir);
  const auto table = [](const PersistentInstanceIdentities &ids,
                        MirBodyKind kind) -> const std::vector<std::string> * {
    switch (kind) {
    case MirBodyKind::Function:
    case MirBodyKind::HostedStartup:
      return &ids.functions;
    case MirBodyKind::Constructor:
      return &ids.constructors;
    case MirBodyKind::Destructor:
      return &ids.destructors;
    case MirBodyKind::Lambda:
      return &ids.lambdas;
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      return &ids.classes;
    default:
      return nullptr;
    }
  };
  const auto canonical = [](std::string text,
                            const PersistentInstanceIdentities &ids) {
    static const std::map<std::string, int> instances = {
        {"function", 0},
        {"function-pointer-function", 0},
        {"forward-caller", 0},
        {"constructor", 1},
        {"destructor", 2},
        {"lambda", 3},
        {"function-pointer-lambda", 3},
        {"instance", 4},
        {"dispatch-class", 4}};
    static const std::set<std::string> renumbered = {
        "hir-value",    "hir-statement", "call-site",
        "caller-site",  "symbol",        "source",
        "statement",    "hir",           "domain",
        "site",         "binding",       "full-expression",
        "failure-site", "failure-sites", "root",
        "roots",        "carriers",      "constructor-initializer"};
    std::map<std::string, std::map<std::string, std::size_t>> seen;
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
      const auto equals = text.find('=', at);
      if (equals == std::string::npos) {
        out.append(text, at);
        break;
      }
      auto start = equals;
      while (start > at &&
             (std::isalnum(static_cast<unsigned char>(text[start - 1])) ||
              text[start - 1] == '-'))
        --start;
      auto end = equals + 1;
      while (end < text.size() &&
             (std::isalnum(static_cast<unsigned char>(text[end])) ||
              text[end] == ':'))
        ++end;
      out.append(text, at, equals + 1 - at);
      const std::string key = text.substr(start, equals - start);
      // A list of allocation-order ids.
      if (renumbered.contains(key) && equals + 1 < text.size() &&
          text[equals + 1] == '[') {
        const auto close = text.find(']', equals);
        auto &order = seen[key];
        std::string item;
        out += '[';
        for (auto index = equals + 2; index <= close; ++index) {
          if (index < close &&
              std::isdigit(static_cast<unsigned char>(text[index]))) {
            item += text[index];
            continue;
          }
          if (!item.empty())
            out +=
                "#" + std::to_string(
                          order.try_emplace(item, order.size()).first->second);
          item.clear();
          out += text[index];
        }
        at = close + 1;
        continue;
      }
      const std::string value = text.substr(equals + 1, end - equals - 1);
      const auto number = [&]() -> std::optional<std::size_t> {
        if (value.empty() ||
            !std::ranges::all_of(value, [](char c) { return std::isdigit(c); }))
          return std::nullopt;
        return std::stoull(value);
      }();
      // A class instance outside a type; within one, `class` is the
      // declaration, which both programs number alike.
      const bool classInstance =
          (key == "pointee" ||
           (key == "class" && start > 1 &&
            (text[start - 1] == ' ' ||
             (text[start - 1] == ';' && text[start - 2] == ')')))) &&
          number && *number != 0;
      // HIR values are numbered across the program.
      const bool hirValue = value.size() > 1 && value[0] == 'v' &&
                            std::all_of(value.begin() + 1, value.end(),
                                        [](char c) { return std::isdigit(c); });
      if (hirValue) {
        auto &order = seen["v"];
        out += "v#" + std::to_string(
                          order.try_emplace(value, order.size()).first->second);
      } else if (classInstance) {
        out += *number <= ids.classes.size()
                   ? "<" + ids.classes[*number - 1] + ">"
                   : "<unknown " + value + ">";
      } else if (const auto found = instances.find(key);
                 found != instances.end() && number && *number != 0) {
        const std::vector<std::string> *rows[] = {
            &ids.functions, &ids.constructors, &ids.destructors, &ids.lambdas,
            &ids.classes};
        const auto &row = *rows[found->second];
        out += *number <= row.size() ? "<" + row[*number - 1] + ">"
                                     : "<unknown " + value + ">";
      } else if (renumbered.contains(key) && !value.empty() && value != "0") {
        auto &order = seen[key];
        out += "#" + std::to_string(
                         order.try_emplace(value, order.size()).first->second);
      } else {
        out += value;
      }
      at = end;
    }
    return out;
  };
  std::size_t compared = 0;
  for (const auto &[kind, owner] : replacement.bodies) {
    const auto *partNames = table(partIds, kind);
    const auto *allNames = table(allIds, kind);
    if (!partNames || !owner || owner > partNames->size() ||
        (*partNames)[owner - 1].empty())
      editDiffers("an edited body without a persistent identity");
    const auto match = std::ranges::find(*allNames, (*partNames)[owner - 1]);
    if (match == allNames->end())
      editDiffers("an edited body's identity");
    const auto *partBody = findMirBody(part.mir, {kind, owner});
    const auto *allBody = findMirBody(
        all.mir,
        {kind, static_cast<std::size_t>(match - allNames->begin()) + 1});
    if (!partBody || !allBody)
      editDiffers("whether an edited body exists");
    const auto partText = canonical(MirPrinter().print(*partBody), partIds);
    const auto allText = canonical(MirPrinter().print(*allBody), allIds);
    if (partText != allText) {
      if (const char *trace = std::getenv("GTI_PREPARATION_TRACE")) {
        std::ofstream(std::string(trace) + "/edit-compare-part.mir")
            << partText;
        std::ofstream(std::string(trace) + "/edit-compare-whole.mir")
            << allText;
      }
      editDiffers("the verified MIR of " + (*partNames)[owner - 1]);
    }
    ++compared;
  }
  std::fprintf(stderr,
               "gti edit compare: %zu edited bodies, diagnostics and "
               "inventory equal a whole build\n",
               compared);
}

} // namespace

std::optional<CompilationResult>
detail::compileEdited(const CompilationRequest &request,
                      CompilationInputs inputs, ProgressObserver *progress,
                      ApplicationRecords &records) {
  const auto packageCode = inputs.packageCode;
  FrontendResult frontend;
  std::optional<LlvmReplacement> replacement;
  CompilationInputs current;
  // Each change to what the callers of a function rely on adds them.
  for (int round = 0; !replacement; ++round) {
    if (round == 4)
      return records.miss("too many functions depend on the edited ones"),
             std::nullopt;
    current = inputs;
    current.sourceGraph.attachApplicationEntries(records.entries());
    {
      const prep::InstructionScope roundScope("edited-analysis-" +
                                              std::to_string(round));
      // Kept only for the comparison of an accepted edit.
      frontend = analyzeForArtifact(request,
                                    compareEdits() ? CompilationInputs(current)
                                                   : std::move(current),
                                    progress);
    }
    if (!frontend.canGenerateCode() ||
        !ApplicationRecords::recordable(frontend.diagnostics))
      return records.miss("an edited function has errors or other warnings"),
             std::nullopt;
    const PhaseTimeScope timeScope("gti-match-records");
    const prep::InstructionScope matchScope("edited-match-" +
                                            std::to_string(round));
    replacement = records.replacement(frontend);
    if (!replacement && !records.widened())
      return std::nullopt;
  }
  auto options = llvmBackendOptions(request);
  options.codegen = {};
  options.packageCode = packageCode.get();
  options.replacement = &*replacement;
  LlvmBackend backend(options);
  auto result =
      generateArtifact(request, std::move(frontend), backend, progress);
  if (!result.succeeded() || result.artifact->objects.size() != 1)
    return records.miss("an edited function needs more than its own code"),
           std::nullopt;
  result.diagnostics = records.warnings(std::move(result.diagnostics));
  if (compareEdits())
    compareAcceptedEdit(request, inputs, current, *replacement,
                        result.diagnostics, progress);
  result.artifact->objects =
      records.link(std::move(result.artifact->objects.front()));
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
