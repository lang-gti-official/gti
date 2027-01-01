#pragma once

#include "gti/backend.h"
#include "gti/borrow_check_options.h"
#include "gti/compile_limits.h"
#include "gti/configuration_flags.h"
#include "gti/cpp_standard.h"
#include "gti/diagnostic.h"
#include "gti/llvm_backend.h"
#include "gti/mir.h"
#include "gti/mir_backend.h"
#include "gti/mir_verifier.h"
#include "gti/optimizer.h"
#include "gti/program_request.h"
#include "gti/progress.h"
#include "gti/source_graph.h"
#include "gti/standard_library.h"
#include "gti/target.h"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lang {
class SourceLoader;
class FrontendCache;
class HirExpressionCache;
class ParsedBodyStore;
class MirVerificationCache;
class StagedDependencyCache;
class SemanticPreambleCache;
} // namespace lang

namespace lang::driver {

namespace detail {
struct VerifiedUnitQueries;
}

// Long-lived callers can share in-memory syntax and semantic preambles.
// Incremental project builds also supply independently keyed, durable phase
// queries. All are optional and cold compilation uses the same checking rules.
struct FrontendReuse {
  std::shared_ptr<HirExpressionCache> hirExpressions;
  std::shared_ptr<FrontendCache> parses;
  std::shared_ptr<SemanticPreambleCache> preambles;
  std::shared_ptr<MirVerificationCache> mir;
  std::shared_ptr<ParsedBodyStore> bodyStore;
};

enum class RuntimeProfile {
  None,
  Hosted,
};

// Immutable frontend-facing configuration resolved by driver adapters before
// source loading. Runtime capabilities are derived from the selected runtime
// profile and target; compiler phases only consume the resulting TargetInfo.
class AnalysisConfiguration final {
public:
  AnalysisConfiguration(
      TargetInfo target = TargetInfo::host(),
      ExecutionProfile executionProfile = ExecutionProfile::SingleThreaded,
      RuntimeProfile runtimeProfile = RuntimeProfile::None,
      ConfigurationFlags configurationFlags = {},
      ConfigurationFlags declaredConfigurationFlags = {});

  [[nodiscard]] const TargetInfo &target() const;
  [[nodiscard]] RuntimeProfile runtimeProfile() const;
  [[nodiscard]] const ConfigurationFlags &configurationFlags() const;
  [[nodiscard]] const ConfigurationFlags &declaredConfigurationFlags() const;

private:
  TargetInfo targetInfo;
  RuntimeProfile selectedRuntimeProfile;
  ConfigurationFlags configuredFlags;
  ConfigurationFlags declaredFlags;
};

struct OptimizationOutputRequest {
  bool capturePreMir = false;
  bool capturePostMir = false;
  bool captureReport = false;

  [[nodiscard]] bool requested() const {
    return capturePreMir || capturePostMir || captureReport;
  }
};

// Consumer-owned diagnostic presentation policy. Package identities come from
// the resolved workspace, never from directory names or a dependency's profile.
// Unowned, selected-package, standard-library and native diagnostics remain
// visible. The compiler still analyzes every package under unchanged semantics.
class PackageWarningPolicy final {
public:
  PackageWarningPolicy() = default;
  PackageWarningPolicy(bool dependencyWarnings,
                       std::string selectedPackageIdentity,
                       std::vector<std::string> dependencyPackageIdentities);

  [[nodiscard]] bool dependencyWarnings() const;
  [[nodiscard]] const std::string &selectedPackage() const;
  [[nodiscard]] const std::vector<std::string> &dependencyPackages() const;
  [[nodiscard]] bool suppresses(const Diagnostic &diagnostic,
                                const SourceGraph &sources) const;

private:
  bool emitDependencyWarnings = true;
  std::string selectedIdentity;
  std::vector<std::string> dependencyIdentities;
};

class CompilationRequest final {
public:
  CompilationRequest(
      std::filesystem::path entry, StandardLibraryLayout standardLibrary,
      TargetInfo target, OptimizationLevel optimization,
      CppStandard cppStandard,
      std::vector<PackageSourceRoot> packageSourceRoots = {},
      ConfigurationFlags configurationFlags = {},
      OptimizationOutputRequest optimizationOutputs = {},
      WarningPolicy warningPolicy = {}, bool debugInfo = false,
      PackageWarningPolicy packageWarnings = {},
      RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off,
      ProgramRequest program = {},
      ConfigurationFlags declaredConfigurationFlags = {},
      bool rawPointerAuditLibraryFindings = false);

  [[nodiscard]] const std::filesystem::path &entry() const;
  [[nodiscard]] const StandardLibraryLayout &standardLibrary() const;
  [[nodiscard]] const TargetInfo &target() const;
  [[nodiscard]] OptimizationLevel optimization() const;
  [[nodiscard]] CppStandard cppStandard() const;
  [[nodiscard]] BackendKind backend() const;
  [[nodiscard]] bool debugInfo() const;
  [[nodiscard]] LlvmInstrumentationMode llvmInstrumentation() const;
  [[nodiscard]] LlvmCodegenUnits llvmCodegenUnits() const { return codegen; }
  [[nodiscard]] unsigned mirLoweringJobs() const { return mirJobs; }
  [[nodiscard]] CompilationRequest withMirLoweringJobs(unsigned jobs) const {
    auto result = *this;
    result.mirJobs = jobs;
    return result;
  }
  [[nodiscard]] CompilationRequest
  withLlvmCodegenUnits(LlvmCodegenUnits policy) const {
    auto result = *this;
    result.codegen = policy;
    return result;
  }
  [[nodiscard]] RawPointerAuditMode rawPointerAudit() const;
  [[nodiscard]] bool rawPointerAuditLibraryFindings() const;
  [[nodiscard]] const std::vector<PackageSourceRoot> &packageSources() const;
  [[nodiscard]] CompilationRequest
  withPackageSources(std::vector<PackageSourceRoot> roots) const;
  [[nodiscard]] const ConfigurationFlags &configurationFlags() const;
  [[nodiscard]] const ConfigurationFlags &declaredConfigurationFlags() const;
  [[nodiscard]] const OptimizationOutputRequest &optimizationOutputs() const;
  [[nodiscard]] const ProgramRequest &program() const;
  [[nodiscard]] const WarningPolicy &warnings() const;
  [[nodiscard]] const PackageWarningPolicy &packageWarnings() const;
  // Retain concrete application bodies for compiled-library export binding;
  // compiler-trusted bodies are still discovered only when reached.
  [[nodiscard]] bool includesPackageInterfaces() const {
    return packageInterfaces_;
  }
  [[nodiscard]] CompilationRequest withPackageInterfaces() const {
    auto result = *this;
    result.packageInterfaces_ = true;
    return result;
  }
  [[nodiscard]] bool applicationBodies() const { return applicationBodies_; }
  [[nodiscard]] CompilationRequest withApplicationBodies() const {
    auto result = *this;
    result.applicationBodies_ = true;
    return result;
  }
  [[nodiscard]] bool requiresEntryPoint() const;
  [[nodiscard]] CompilationRequest forExecutable() const;
  [[nodiscard]] bool requiresFunctionDefinitions() const;
  [[nodiscard]] CompilationRequest withDefinitionClosure() const;
  [[nodiscard]] CompilationRequest withBackend(BackendKind backend) const;
  // Per-request compile-time limits for this whole compilation.
  [[nodiscard]] const CompileLimits &compileLimits() const {
    return resolvedCompileLimits;
  }
  [[nodiscard]] CompilationRequest
  withCompileLimits(CompileLimits limits) const {
    auto result = *this;
    result.resolvedCompileLimits = limits;
    return result;
  }
  // Which borrow checker decides. Every analysis, cache key and shortcut of
  // this compilation asks here.
  [[nodiscard]] const BorrowCheckOptions &borrowCheck() const {
    return borrowCheckOptions;
  }
  [[nodiscard]] CompilationRequest
  withBorrowCheck(BorrowCheckOptions options) const {
    auto result = *this;
    result.borrowCheckOptions = std::move(options);
    return result;
  }
  [[nodiscard]] const FrontendReuse &frontendReuse() const {
    return sharedFrontend;
  }
  [[nodiscard]] CompilationRequest
  withFrontendReuse(FrontendReuse reuse) const {
    auto result = *this;
    result.sharedFrontend = std::move(reuse);
    return result;
  }
  // Requires explicit LLVM selection for any non-None diagnostic mode.
  [[nodiscard]] CompilationRequest
  withLlvmInstrumentation(LlvmInstrumentationMode mode) const;

private:
  std::filesystem::path entryPath;
  StandardLibraryLayout standardLibraryLayout;
  TargetInfo targetInfo;
  OptimizationLevel optimizationLevel;
  CppStandard backendStandard;
  BackendKind selectedBackend = BackendKind::Llvm;
  LlvmInstrumentationMode instrumentationMode = LlvmInstrumentationMode::None;
  LlvmCodegenUnits codegen;
  unsigned mirJobs = 1;
  std::vector<PackageSourceRoot> packageSourceRootSet;
  ConfigurationFlags configuredFlags;
  ConfigurationFlags declaredFlags;
  OptimizationOutputRequest requestedOptimizationOutputs;
  ProgramRequest requestedProgram;
  WarningPolicy warningPolicy;
  PackageWarningPolicy packageWarningPolicy;
  bool entryPointRequired = false;
  bool applicationBodies_ = false;
  bool packageInterfaces_ = false;
  bool functionDefinitionsRequired = false;
  bool sourceDebugInfo = false;
  RawPointerAuditMode rawPointerAuditMode = RawPointerAuditMode::Off;
  bool reportLibraryAuditFindings = false;
  CompileLimits resolvedCompileLimits;
  BorrowCheckOptions borrowCheckOptions = BorrowCheckOptions::fromEnvironment();
  FrontendReuse sharedFrontend;
};

// One driver mapping is shared by object emission and cache identity queries.
[[nodiscard]] LlvmBackendOptions
llvmBackendOptions(const CompilationRequest &request);

enum class CompilationStatus {
  Success,
  FrontendFailure,
  MirVerificationFailure,
  BackendFailure,
};

// The exact source state consumed by one whole-program compilation. Project
// builds may inspect this immutable-at-the-boundary snapshot to derive cache
// identity, then move it into the canonical frontend without loading source a
// second time.
struct CompilationInputs {
  SourceGraph sourceGraph;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;
  bool sourceValid = false;
  std::string standardLibraryBundleDigest;
  std::string projectLibraryBundleDigest;
  std::vector<std::string> packageFunctionReceipts;
  std::vector<std::string> packageHirExpressions;
  std::map<std::string, std::string> packageStagedPrograms;
  std::map<SourceUnitId, std::shared_ptr<StagedDependencyCache>>
      packageExpansions;
  // Fallback for rows with no identified source owner. The ordinary
  // case is attached to each supplying source in sourceGraph.
  std::string packageRecords;
  std::shared_ptr<LlvmPackageCode> packageCode;
  // Invocation-local state owned by the incremental project build.
  detail::VerifiedUnitQueries *unitQueries = nullptr;
  bool recordWrittenUses = false;

  [[nodiscard]] bool succeeded() const { return sourceValid; }
};

// A full-source comparison tied to the actual ordered native object bytes.
// Pending owners are evidence gaps, never a successful final-link proof.
struct ApplicationRegionLinkSelection {
  RegionLinkInventory inventory;
  PackageRelations rows;
  std::vector<std::string> objectDigests;
  std::string recordsDigest;
  bool ownersComplete = false;
  std::vector<std::string> pendingOwners;
  std::vector<LlvmMaterializedDefinition> generatedAbiOwners;
  std::vector<LlvmNativeRequirement> pendingNativeRequirements;
};

struct CompilationResult {
  CompilationStatus status = CompilationStatus::FrontendFailure;
  std::optional<BackendArtifact> artifact;
  std::optional<ApplicationRegionLinkSelection> applicationRegionLinkSelection;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;
  std::vector<std::string> testCases;
  std::vector<MirVerificationError> mirErrors;
  std::optional<std::string> preOptimizationMir;
  std::optional<std::string> postOptimizationMir;
  std::optional<OptimizationReport> optimizationReport;
  // Developer evidence, separate from the backend-neutral user diagnostic.
  // The CLI preserves this text in a log; library callers may inspect it
  // without depending on the selected backend's spelling in a diagnostic.
  std::optional<std::string> backendFailureDetails;

  [[nodiscard]] bool succeeded() const {
    return status == CompilationStatus::Success && artifact.has_value();
  }
};

// Revalidate at final native selection, after all artifact substitution. A
// pending observation, changed bytes or changed records yields no evidence.
[[nodiscard]] const ApplicationRegionLinkSelection *
selectedApplicationRegionLinkRecords(const CompilationResult &);

enum class CheckStatus {
  Success,
  FrontendFailure,
  ValidationFailure,
  ArtifactFailure,
};

struct CheckResult {
  CheckStatus status = CheckStatus::FrontendFailure;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;
  std::optional<std::string> driverDiagnostic;

  [[nodiscard]] bool succeeded() const {
    return status == CheckStatus::Success;
  }
};

[[nodiscard]] CheckResult
checkCompilation(const CompilationRequest &request,
                 ProgressObserver *progress = nullptr);

[[nodiscard]] CheckResult checkCompilation(const CompilationRequest &request,
                                           CompilationInputs inputs,
                                           ProgressObserver *progress);

[[nodiscard]] CompilationInputs loadCompilationInputs(
    const CompilationRequest &request, ProgressObserver *progress = nullptr,
    const std::unordered_map<std::string, std::string> &overrides = {});

[[nodiscard]] CompilationInputs loadCompilationInputs(
    const CompilationRequest &, SourceLoader &, ProgressObserver *,
    const std::unordered_map<std::string, std::string> &overrides);

// Run the canonical whole-program pipeline with a caller-provided backend.
// Backend exceptions are translated into structured compilation failures at
// this driver boundary rather than escaping into individual CLI/library
// callers.
[[nodiscard]] CompilationResult
compileWithBackend(const CompilationRequest &request, Backend &backend,
                   ProgressObserver *progress = nullptr);

[[nodiscard]] CompilationResult
compileWithBackend(const CompilationRequest &request, CompilationInputs inputs,
                   Backend &backend, ProgressObserver *progress = nullptr);

// The frozen C++ backend is compiled in only with GTI_ENABLE_CPP_BACKEND.
// Selecting it in a toolchain without it is a configuration error the CLI
// and project planning report before compilation starts.
[[nodiscard]] bool cppBackendAvailable() noexcept;
[[nodiscard]] std::string_view cppBackendUnavailableMessage() noexcept;

[[nodiscard]] CompilationResult
compileToCpp(const CompilationRequest &request,
             ProgressObserver *progress = nullptr);

[[nodiscard]] CompilationResult
compileToCpp(const CompilationRequest &request, CompilationInputs inputs,
             ProgressObserver *progress = nullptr);

// Selects the executable backend recorded by the immutable request. LLVM is
// the default; inspection backends retain their explicit entry points below.
[[nodiscard]] CompilationResult
compileToSelectedBackend(const CompilationRequest &request,
                         ProgressObserver *progress = nullptr);

namespace detail {
class ApplicationRecords;
}

// With `records`, it compiles only what they lack, or else replaces them.
[[nodiscard]] CompilationResult
compileToSelectedBackend(const CompilationRequest &request,
                         CompilationInputs inputs,
                         ProgressObserver *progress = nullptr,
                         LlvmCodegenUnitCache *unitCache = nullptr,
                         detail::ApplicationRecords *records = nullptr);

[[nodiscard]] CompilationResult
compileToNativeHeader(const CompilationRequest &request,
                      ProgressObserver *progress = nullptr);

// Serializes the verified optimized MIR snapshot that executable backends
// consume, in the deterministic versioned text format owned by `MirPrinter`.
[[nodiscard]] CompilationResult
compileToMir(const CompilationRequest &request,
             ProgressObserver *progress = nullptr);

// The same serialization under explicit MIR emission options, such as the
// RFC 0004 loan-bookkeeping normalization.
[[nodiscard]] CompilationResult
compileToMir(const CompilationRequest &request, MirBackendOptions options,
             ProgressObserver *progress = nullptr);

// Textual LLVM IR for the program the LLVM backend would compile: the same
// definition closure and backend options as an LLVM executable build, stopped
// after GTI's MIR optimization and the selected LLVM pipeline, before target
// code generation. Debug info and instrumentation are not supported here.
[[nodiscard]] CompilationResult
compileToLlvmIr(const CompilationRequest &request,
                ProgressObserver *progress = nullptr);

// The RFC 0004 borrow-dependency inventory of the canonical MIR as JSON
// (`borrowDependencyReport` in gti/driver/borrow_dependencies.h).
[[nodiscard]] CompilationResult
compileToBorrowDependencies(const CompilationRequest &request,
                            ProgressObserver *progress = nullptr);

} // namespace lang::driver
