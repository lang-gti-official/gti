#pragma once

#include "gti/application_functions.h"
#include "gti/borrow_check_options.h"
#include "gti/compile_limits.h"
#include "gti/configuration_flags.h"
#include "gti/diagnostic.h"
#include "gti/failure_metadata.h"
#include "gti/frontend_cache.h"
#include "gti/frontend_work.h"
#include "gti/hir.h"
#include "gti/include_suggestions.h"
#include "gti/instance_analysis_cache.h"
#include "gti/mir.h"
#include "gti/mir_verification_cache.h"
#include "gti/parser.h"
#include "gti/program_request.h"
#include "gti/progress.h"
#include "gti/semantic_model.h"
#include "gti/semantic_preamble.h"
#include "gti/source_graph.h"
#include "gti/target.h"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang {
class NativeConstantCoverage;
namespace mir_detail {
class NativeBorrowVerification;
}

struct RegionCheckReport;
struct RegionCheckObservation;
class NativeRegionProof;
class RegionSchemeProvider;
class SemanticVisitor;
class VerifiedMacroUnit;

enum class FrontendPhase {
  Parsing,
  Semantics,
  Hir,
  Mir,
};

struct EditedLookupRange {
  std::size_t start;
  std::size_t end;
  // The full replacement for a name reported by this partial query.
  bool recheck = false;
  bool construction = false;
  // An exact spelling fix may retire a completed local-name diagnostic only
  // if the corrected use resolves to this declaration in a clean body.
  std::optional<SourceSpan> requiredLocal;
};

// Which functions of packages that were built by themselves a program compiles
// from source, because what the packages say of them is not exact enough.
struct PackageSourceChoice {
  // All, and when the build turned to them. An analysis that follows another
  // knows the constants that the first worked out, and code can hold their
  // values instead of reading them.
  enum class All { No, First, InSameAnalysis, InNewAnalysis };
  All all = All::No;
  // Otherwise these, each by its file and place in it.
  std::set<std::pair<std::string, std::size_t>> functions;
};

struct FrontendOptions {
  TargetInfo target = TargetInfo::host();
  ProgramRequest program;
  ConfigurationFlags configurationFlags;
  // Declared but possibly inactive switches; this set never selects a branch.
  ConfigurationFlags declaredConfigurationFlags;
  RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off;
  // Per-request compile-time resource limits for the whole compilation; they
  // join every semantic cache identity below.
  CompileLimits limits;
  // Reuse staged constant results and lowered call closures within this
  // analysis (see "Bounded Constant Evaluation" in static-semantics.md).
  // Reuse never changes which requests succeed; tests clear it to prove so.
  bool reuseConstantEvaluations = true;
  bool analyzeRecoveredProgram = false;
  // Retain the declaration environment for isolated editor queries on a
  // subsequently edited body. Batch compilation releases it as usual.
  bool retainBodyQueryContext = false;
  // New-source byte interval. Only an observed lookup on these bytes may be
  // published before the ordinary declaration walk.
  std::optional<EditedLookupRange> editedRange;
  // Editor-only partial snapshots may inspect available units after a load
  // failure. The graph stays invalid and never reaches HIR or code generation.
  bool analyzeRecoveredSourceGraph = false;
  std::optional<std::size_t> completionOffset;
  // A language query only consumes the captured member list and its checked
  // declarations. Its partial result cannot be used to generate code.
  bool memberCompletionQuery = false;
  // Documentation only: analyse a function body only when a declaration needs
  // it, such as a constexpr helper. Errors in other bodies are not found, so
  // the result cannot be cached, checked or used to generate code.
  bool declarationsOnly = false;
  FrontendPhase stopAfter = FrontendPhase::Mir;
  // Developer inspection of a program that passed analysis, before its
  // semantic state is released. No build, check or editor request sets it.
  // Analysis keeps what lifetime schemes need from checked generic lambdas
  // only when it is set.
  std::function<void(SemanticVisitor &, const FrontendResult &)>
      inspectSemantics;
  // The same for MIR, with the program's lifetime schemes still available. It
  // sees MIR that the borrow checker rejected too. A body that a package or an
  // earlier build defines is lowered from source as well: the RFC 0021 check
  // does not apply the relations that their records can hold yet.
  std::function<void(RegionSchemeProvider &, const HirProgram &,
                     const MirProgram &)>
      inspectMir;
  // Private comparison observations for freshly analyzed projected stores.
  // Missing observations (including reused bodies) are not coverage.
  bool recordProjectedStores = false;
  // The analysis is made for `inspectMir` alone. Otherwise its result is also
  // compiled, and must be what it is without the inspection: the bodies that
  // only the inspection needs are lowered apart, and no key of a cache that
  // outlives the process knows about it.
  bool inspectionOnly = true;
  // Which checker decides about borrows. A client may ask for more than the
  // environment does; `Frontend` only settles what one choice implies.
  BorrowCheckOptions borrowCheck = BorrowCheckOptions::fromEnvironment();
  // Retain a fresh final executable judgment for future native admission.
  // Diagnostic-only clients leave this off. Observer callbacks make proof
  // issuance unavailable; they still run. It never disables legacy rules.
  bool retainNativeProof = false;
  // Owned diagnostic output of native checking; no callback receives the
  // semantic provider, and this observation never grants authority.
  struct RegionObservationOptions {
    bool enabled = false;
    bool retainMir = false;
    bool digests = false;
  } regionObservation;

  [[nodiscard]] bool needsRegionFacts() const {
    return borrowCheck.needsProof() || inspectMir;
  }
  // For the same inspection only: an error for which this is true does not end
  // the analysis and is not in its result, which therefore says nothing about
  // the program. The errors that the RFC 0021 check replaces hide what it says
  // about the same program.
  std::function<bool(const Diagnostic &)> overlook;
  bool toolingOccurrences = true;
  // Set only for an executable root, never inferred from a source filename.
  bool requireEntryPoint = false;
  // Test-suite analysis still validates/discovers tests and entry contracts,
  // but editor snapshots must retain written source rather than append a
  // generated hosted dispatcher. Artifact requests keep the default.
  bool synthesizeTestEntry = true;
  // Executable representation requests require selected GTI call definitions
  // even when they intentionally do not require a hosted entry point.
  bool requireFunctionDefinitions = false;
  ProgressObserver *progress = nullptr;
  // An editor's stop request for a superseded snapshot. Set by another
  // thread; semantic analysis stops at its next safe point, and the frontend
  // checks it again before MIR; the result then reports `cancelled`. Caches
  // receive only work completed before the stop.
  const std::atomic<bool> *cancellation = nullptr;
  // Optional synchronous work accounting. The caller owns this object for the
  // complete Frontend invocation.
  FrontendWorkMetrics *workMetrics = nullptr;
  // Job budget for MIR lowering and verification. Embedders and editors
  // stay serial unless the caller has assigned this invocation a budget.
  unsigned mirLoweringJobs = 1;
  // Synchronous on extraction only. A consumer can retain the verified
  // producer independently of the frontend and the invocation's arena.
  std::function<void(std::shared_ptr<const VerifiedMacroUnit>)> onMacroUnit;
  std::shared_ptr<MirVerificationCache> mirVerificationCache;
  std::shared_ptr<HirExpressionCache> hirExpressions;
  std::shared_ptr<ParsedBodyStore> bodyStore;
  std::shared_ptr<FrontendCache> cache;
  std::unordered_map<std::string, std::uint64_t> sourceGenerations;
  // Exact digests learned from a completed snapshot for the corresponding
  // source generation. Missing identities force SourceLoader to read and
  // digest the file before it may populate or reuse a cache row.
  std::unordered_map<std::string, std::uint64_t> sourceDigests;
  // Offer optional scaffolds for ordinary enum switches in the editor entry
  // unit.
  bool suggestEnumSwitchCases = false;
  bool suggestIncludes = true;
  std::vector<IncludeSearchRoot> includeSearchRoots;
  // Candidate scans shared across discoveries (see IncludeDiscoveryCache).
  // Editor snapshots set it; one-shot checks and builds do not.
  std::shared_ptr<IncludeDiscoveryCache> includeDiscoveryCache;
  IncludeDiscoveryLimits includeDiscoveryLimits;
  // Lower to MIR only the instances reachable from the program roots. The
  // complete program is still analyzed, so diagnostics are unchanged; artifact
  // builds set this, while inspection of every declaration's lowering does
  // not.
  bool lowerReachableOnly = false;
  // With `lowerReachableOnly`, lower compiler-trusted (prelude and
  // standard-library) declarations only when the program roots reach them. The
  // entry unit and unverified application units are still lowered completely.
  // A local package verified with the same complete dependency closure may
  // schedule its concrete bodies on demand. Its reachable specializations
  // still receive the normal checks. Library instances that
  // nothing reaches are not concretely analyzed. Artifact builds set this; `gti
  // check` does not, so its diagnostics remain complete.
  bool lowerLibraryReachableOnly = false;
  // Keep the complete application HIR closure when lowering to MIR, rather
  // than selecting only the executable-root prefix. Compiled-library
  // producers use this with both reachability options above: exports need
  // not be reachable from main, but unrelated trusted declarations must not
  // become imports or native dependencies.
  bool retainApplicationBodies = false;
  // With `lowerReachableOnly`, see HirLoweringScope::executableRootsOnly. See
  // Backend::reachedCodeOnly.
  bool lowerExecutableRootsOnly = false;
  // Lower HIR only for the program roots and the entry source unit's own
  // declarations, discovering everything they reach. Concrete-instance
  // diagnostics are then reported for the entry unit's code and the library
  // code it instantiates, not for library instances nothing in the entry unit
  // reaches. Editor snapshots set this; `gti check` and builds never do, so
  // their diagnostics remain complete. With `stopAfter == Mir`, MIR lowers
  // and checks exactly that HIR, so MIR diagnostics have the same scope.
  // Never combined with code generation.
  bool lowerEntryUnitOnly = false;
  // When false, HIR analyses but does not lower the bodies of library-only
  // instances (compiler-trusted declarations whose arguments name only
  // compiler-trusted types); see HirLoweringScope::omitLibraryOnlyBodies.
  // Editor snapshots clear it; code generation requires it. With
  // `stopAfter == Mir`, MIR lowers each omitted instance as a signature-only
  // declaration and checks its callers against that declaration.
  bool lowerLibraryOnlyInstanceBodies = true;
  // Confirm a scoped MIR rejection with complete library bodies in the
  // same checked source snapshot. Used for editor diagnostic visibility.
  bool confirmSignatureOnlyMir = false;
  // Report raw-pointer audit findings located inside compiler-trusted units
  // (the prelude and the standard library) to an application. Off by default:
  // such a finding describes the library's own implementation, which the
  // library checks with that unit as the entry. The audit still analyses
  // those bodies, because application provenance flows through them.
  bool reportLibraryAuditFindings = false;
  // When compiler-trusted function bodies are analysed; see
  // TrustedBodyAnalysis. `Deferred` is a test mode; artifacts and editor
  // snapshots may use `Reachable`. Full checks retain `Complete`.
  TrustedBodyAnalysis trustedBodies = TrustedBodyAnalysis::Complete;
  // Schedule the all-source lowering used after a conservative package
  // rejection first. The caller must repeat the ordinary route if a
  // preferred attempt fails or has diagnostics.
  bool preferPackageSources = false;
  // For a comparison with an edited build: what the build before the edit took
  // from source.
  std::optional<PackageSourceChoice> packageSources;
  bool recordWrittenUses = false;
  // Bounded (`Reachable`) analysis, and the bucketing of a trusted prefix
  // preamble, defer trusted constexpr definitions like other trusted bodies;
  // the compile-time path that reaches one demands it (#398). Test-only:
  // tests turn it off to compare eager and deferred constexpr bodies in one
  // binary; no driver, project or editor configuration does.
  bool deferConstexprBodies = true;
  // Concrete instance analyses of compiler-trusted declarations shared
  // across snapshots (see InstanceAnalysisCache). Consulted only by
  // `Reachable` analysis; editor snapshots set it, builds and checks do not.
  std::shared_ptr<InstanceAnalysisCache> instanceCache;
  // A `Reachable` analysis can keep its own concrete instance analyses
  // alongside a preamble or trusted cross-snapshot cache. It
  // reuses each for later requests of the same instance, such as HIR's
  // request for an instance the program-effect sweep already analysed.
  // Test-only off switch: tests turn it off for a baseline without reuse.
  bool reuseInstancesWithinAnalysis = true;
  // Differential tests can retain parsing while forcing fresh body checks.
  bool reuseApplicationBodies = true;
  // Analysed trusted prefixes shared across snapshots (see
  // SemanticPreambleCache). With it set, and no raw-pointer audit, an
  // analysis adopts the preamble of its program's leading compiler-trusted
  // units (building it first when absent) and analyses only the rest.
  // Editor snapshots set it; builds and checks do not.
  std::shared_ptr<SemanticPreambleCache> preambleCache;
  SourceDebugProfile sourceDebugProfile = SourceDebugProfile::None;
  // With a `preambleCache` that holds no preamble for this program, analyse
  // it without one (bounded analysis, which reports the same diagnostics)
  // and return the build in FrontendResult::deferredPreambleBuild rather
  // than running it first. An editor builds it off the latency-critical
  // path: a cold prefix analysed completely costs several times a bounded
  // analysis of one file.
  bool deferPreambleBuild = false;
};

// A trusted-prefix preamble build that an analysis deferred (see
// FrontendOptions::deferPreambleBuild). It owns copies of everything the
// build reads, so any thread may run it after that analysis has finished.
class SemanticPreambleBuild final {
public:
  struct State;
  explicit SemanticPreambleBuild(std::unique_ptr<State> state);
  ~SemanticPreambleBuild();
  SemanticPreambleBuild(const SemanticPreambleBuild &) = delete;
  SemanticPreambleBuild &operator=(const SemanticPreambleBuild &) = delete;

  // The cache entry the build fills.
  [[nodiscard]] const SemanticPreambleKey &key() const;
  // Whether `run` was stopped by its cancellation token.
  [[nodiscard]] bool cancelled() const;
  // Builds the preamble and stores it in the analysis's cache, unless the
  // cache already holds one for this key. Returns the cached preamble, or
  // null when the prefix is invalid or `cancellation` stopped the build;
  // nothing is stored then. Runs at most once.
  std::shared_ptr<const SemanticPreamble>
  run(const std::atomic<bool> *cancellation = nullptr,
      FrontendWorkMetrics *workMetrics = nullptr);

private:
  std::unique_ptr<State> state;
};

struct FrontendResult {
  // `FrontendOptions::cancellation` stopped this analysis; nothing else in
  // the result describes the program.
  bool cancelled = false;
  std::optional<SyntaxCompletionContext> syntaxCompletion;
  Program program;
  SemanticModel semantics;
  HirProgram hir;
  FailureMetadata failureMetadata;
  MirProgram mir;
  // Only judgments matched in the latest full comparison pass. Imported or
  // retained MIR rows cannot certify the source unit's complete inventory.
  std::optional<PackageRelations> regionLinkJudgments;
  SourceGraph sourceGraph;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;
  // Sorted semantic test names; empty for ordinary and legacy main programs.
  std::vector<std::string> testCases;
  bool sourceValid = false;
  bool hadSuppressedDiagnostics = false;
  bool syntaxValid = false;
  bool semanticValid = false;
  bool hirValid = false;
  bool failureMetadataValid = false;
  bool mirValid = false;
  // Without FrontendOptions::inspectionOnly: why `inspectMir` did not see the
  // constructors that nothing calls. Empty when it saw them or there are none.
  std::string inspectionGap;
  // A library producer can publish rows only after the driver's final
  // warning policy. Retain the successful judgment until then.
  std::shared_ptr<const RegionCheckReport> qualifiedRegions;
  std::shared_ptr<const RegionCheckObservation> regionObservation;

  // The MIR borrow checker rejected the program. Its diagnostics are
  // source-language (Semantics-phase) errors, so semanticValid is false too;
  // this records that the rejection came from MIR rather than semantics.
  bool mirBorrowRejected = false;
  // The completed diagnostic set came entirely from loading, parsing and
  // primary type checking. Later checks can also emit Semantics errors.
  bool stoppedAtPrimaryCheck = false;
  bool confirmedWithLibraryBodies = false;
  // A complete build consumed the caller's source-first scheduling hint.
  bool preferredPackageSources = false;
  // The ordinary complete build rejected package effects and tried source.
  bool retriedPackageSources = false;
  PackageSourceChoice packageSources;
  // Whether a distinct diagnostic HIR was checked before executable trim.
  bool hadSeparateDiagnosticHir = false;
  // Of a complete program that is recorded, before executable trimming.
  std::optional<ApplicationUseGraph> applicationUses;
  std::shared_ptr<const ConstantUses> constantUses;
  // The bodies that only the diagnostics of that program needed.
  std::vector<ApplicationCheckedBody> applicationChecked;
  // See HirLoweringResult.
  std::vector<HirFunctionInstanceId> recheckedFunctions;
  std::vector<HirConstructorInstanceId> recheckedConstructors;
  // Complete, borrow-checked application view inventory before executable
  // prefix trimming. An edited program's partial inventory is not a seal.
  std::optional<ApplicationInventory> diagnosticInventory;
  // Stable, pointer-free demand graph from the paired complete HIR snapshot.
  // It is evidence for later authentication, not permission to omit checks.
  std::optional<ApplicationDemandGraph> applicationDemands;
  // The graph was requested but exceeds what a record may hold.
  bool applicationDemandsTooLarge = false;
  // A partial edit assumed the producer's diagnostic implementations.
  bool reusedDiagnosticInventory = false;
  // The producer did not record them. The driver must retry the full source.
  bool diagnosticInventoryMissing = false;
  // Whether the facts of the implementations that an edit leaves out are all
  // of those that the last build found, for each check of the edited program.
  InventoryProof omittedInventory = InventoryProof::Unverified;

  [[nodiscard]] bool
  needsLibraryBodyConfirmation(std::size_t omittedBodies) const {
    return omittedBodies != 0 && !cancelled && sourceValid && syntaxValid &&
           (semanticValid || mirBorrowRejected) && hirValid &&
           failureMetadataValid && !mirValid;
  }
  // Files consulted while discovering fixes, including negative candidates.
  // Editors must invalidate suggestions when any of these inputs changes.
  std::vector<std::filesystem::path> includeSuggestionInputs;
  bool includeSuggestionsRequested = false;
  // The preamble build this analysis deferred instead of running; see
  // FrontendOptions::deferPreambleBuild.
  std::shared_ptr<SemanticPreambleBuild> deferredPreambleBuild;

  [[nodiscard]] std::shared_ptr<const NativeRegionProof>
  nativeRegionProof() const {
    return nativeRegionProof_;
  }

  [[nodiscard]] bool canGenerateCode() const {
    return sourceValid && syntaxValid && semanticValid && hirValid &&
           failureMetadataValid && mirValid &&
           (!mir.requiresNativeBorrowProof() || nativeRegionProof_);
  }

private:
  std::shared_ptr<const NativeRegionProof> nativeRegionProof_;
  struct LookupCandidate {
    Token token;
    bool uniqueSpelling;
    bool recheck;
    const FunctionDecl *function = nullptr;
  };
  std::optional<LookupCandidate> editedLookup;
  friend class Frontend;
  friend class EditorBodyDiagnostics;
  bool parsingComplete = false;
  std::shared_ptr<const SemanticVisitor> bodyQueryContext;
};

// An edited body can be type-checked against a completed declaration
// environment. The context and the snapshot whose identities it uses have
// one owner. A partial result is for editor diagnostics only.
class EditorBodyDiagnostics {
public:
  static std::shared_ptr<const EditorBodyDiagnostics>
  takeFrom(const std::shared_ptr<FrontendResult> &snapshot);
  [[nodiscard]] bool matchesSource(std::string_view source) const;
  // Only dependencies use these retained locations. The root must always
  // be indexed against the text supplied to check().
  [[nodiscard]] const SourceManager &baselineSources() const {
    return baseline->sources;
  }
  std::optional<std::vector<Diagnostic>>
  check(const std::string &source, const std::atomic<bool> *cancel = nullptr,
        bool *borrowProof = nullptr) const;

  // A completed recovery pass may also diagnose the body it recovered.
  // Establish local ownership only if the isolated checker reproduces every
  // diagnostic, including positions, related information and fixes.
  [[nodiscard]] bool reproducesRecovery(const std::string &source,
                                        const std::vector<Diagnostic> &observed,
                                        const std::atomic<bool> *cancel) const;

private:
  std::optional<std::vector<Diagnostic>>
  checkEdit(const std::string &source, const std::atomic<bool> *cancel,
            std::optional<std::size_t> recoveryLimit,
            bool *borrowProof = nullptr) const;
  explicit EditorBodyDiagnostics(
      const std::shared_ptr<FrontendResult> &snapshot);
  std::shared_ptr<const FrontendResult> baseline;
  std::shared_ptr<const SemanticVisitor> context;
  // The visitor reuses its sealed lookup catalog across successive queries.
  mutable std::mutex queryMutex;
};

class Frontend {
public:
  explicit Frontend(FrontendOptions options = {});

  [[nodiscard]] FrontendResult analyze(
      const std::filesystem::path &entryPath,
      std::optional<std::string> entrySource = std::nullopt,
      const std::vector<std::filesystem::path> &preludePaths = {},
      const std::unordered_map<std::string, std::string> &sourceOverrides = {},
      const std::vector<std::filesystem::path> &standardLibraryRoots = {},
      const std::vector<PackageSourceRoot> &packageSourceRoots = {}) const;

  [[nodiscard]] FrontendResult
  analyzeLoaded(const std::filesystem::path &entryPath, SourceGraph sourceGraph,
                SourceManager sources,
                std::vector<Diagnostic> sourceDiagnostics = {},
                bool sourceValid = true) const;

  // Resume a Parsing-phase result with the same inputs and configuration.
  // Earlier source/parse limits remain terminal. The program and source
  // graph move into the remaining phases without loading or parsing again.
  [[nodiscard]] FrontendResult
  analyzeParsed(const std::filesystem::path &entryPath,
                FrontendResult parsed) const;

  // Observe registered signatures, entry declarations that produced
  // diagnostics, and the primary type-check result. Generic discovery and MIR
  // may add further diagnostics. The observer is invocation-local and cannot
  // escape through frontend caches.
  enum class DiagnosticStage { Registered, Lookup, Declaration, TypeChecking };
  using DiagnosticCheckpoint =
      std::function<void(DiagnosticStage, const FrontendResult &,
                         const SemanticModel &, std::span<const Diagnostic>)>;
  [[nodiscard]] FrontendResult
  analyzeParsed(const std::filesystem::path &entryPath, FrontendResult parsed,
                const DiagnosticCheckpoint &observer) const;

private:
  [[nodiscard]] FrontendResult
  finishAnalysis(const std::filesystem::path &entryPath,
                 FrontendResult result) const;
  static bool
  appendTestDispatcher(FrontendResult &, SourceUnit &,
                       const std::unordered_map<std::string, std::string> &);
  [[nodiscard]] FrontendResult
  checkParsed(const std::filesystem::path &entryPath, FrontendResult parsed,
              const DiagnosticCheckpoint &observer = {}) const;
  struct TestDispatcherPrediction;
  [[nodiscard]] FrontendResult
  checkExpanded(const std::filesystem::path &entryPath, FrontendResult parsed,
                const DiagnosticCheckpoint &observer,
                TestDispatcherPrediction *prediction = nullptr) const;
  static void
  appendParserDiagnostics(std::vector<Diagnostic> &destination,
                          const std::vector<ParseDiagnostic> &diagnostics,
                          const SourceGraph &sourceGraph, SourceUnitId unit);

  template <typename DiagnosticType>
  static void append(std::vector<Diagnostic> &destination,
                     const std::vector<DiagnosticType> &source);

  HirLoweringResult
  lowerHir(const FrontendResult &result, SemanticVisitor &semantic,
           bool includeLibraryBodies, bool bindPackages,
           const std::unordered_set<const FunctionDecl *> &packageSources,
           LoweringReuse *reuse) const;
  void
  verifyLowering(const std::filesystem::path &entryPath, FrontendResult &result,
                 HirLoweringResult &hir, SemanticVisitor &semantics,
                 LoweringReuse *reuse,
                 std::unordered_set<const FunctionDecl *> &retrySources) const;

  void
  retainNativeRegionProof(const std::filesystem::path &entryPath,
                          FrontendResult &result, SemanticVisitor &semantic,
                          const mir_detail::NativeBorrowVerification *native,
                          const NativeConstantCoverage *constantCoverage) const;

  FrontendOptions options;
};

// The target and configuration identity these options give lexical and
// parsed cache rows (`FrontendUnitCacheKey::context`). Callers that memoize
// syntax-level facts derived from those rows key them by the same identity.
[[nodiscard]] std::string frontendCacheContext(const FrontendOptions &options);

} // namespace lang
