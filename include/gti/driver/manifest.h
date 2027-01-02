#pragma once

#include "gti/backend.h"
#include "gti/compile_limits.h"
#include "gti/configuration_flags.h"
#include "gti/cpp_standard.h"
#include "gti/diagnostic.h"
#include "gti/driver/compiled_library.h"
#include "gti/driver/native_toolchain.h"
#include "gti/optimizer.h"
#include "gti/target.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lang::driver {

inline constexpr int currentManifestVersion = 1;

// Manifest admission policy. Production enables library requests; callers may
// still explicitly disable them. Backend closure admission governs execution.
struct ManifestFeaturePolicy {
  bool dormantLibraryTargets = true;
};

[[nodiscard]] bool isPortableProjectName(std::string_view name);
[[nodiscard]] std::string portableProjectNameKey(std::string_view name);

struct ProjectNativePlatform {
  std::optional<std::string> os;
  std::optional<std::string> vendor;
  std::optional<std::string> arch;
  NativeInputs inputs;
  ConfigurationFlags forwardDefines;
  std::vector<SourceSpan> includeDirectoryDeclarations;
  std::vector<SourceSpan> cSourceDeclarations;
  std::vector<SourceSpan> cppSourceDeclarations;
  std::vector<SourceSpan> libraryDirectoryDeclarations;
  std::vector<SourceSpan> libraryFileDeclarations;
  std::vector<SourceSpan> frameworkDeclarations;
  SourceSpan declaration;
};

struct ProjectNativeSettings {
  NativeInputs inputs;
  ConfigurationFlags forwardDefines;
  std::vector<SourceSpan> includeDirectoryDeclarations;
  std::vector<SourceSpan> cSourceDeclarations;
  std::vector<SourceSpan> cppSourceDeclarations;
  std::vector<SourceSpan> libraryDirectoryDeclarations;
  std::vector<SourceSpan> libraryFileDeclarations;
  std::vector<SourceSpan> frameworkDeclarations;
  SourceSpan declaration;
  std::vector<ProjectNativePlatform> platforms;
};

// A host-side package build program. The command is an exact argv vector run
// with the package directory as its working directory. Inputs are declared as
// package-contained paths so the driver can form a deterministic identity;
// outputs are reported by the program through GTI_BUILD_OUTPUT.
struct ProjectBuildScript {
  std::vector<std::string> command;
  std::optional<std::filesystem::path> source;
  std::optional<std::string> declaredSource;
  std::vector<std::filesystem::path> inputs;
  std::vector<std::string> declaredInputs;
  SourceSpan declaration;
  SourceSpan sourceDeclaration;
  std::vector<SourceSpan> commandDeclarations;
  std::vector<SourceSpan> inputDeclarations;
};

struct ProjectCapabilityRequirement {
  std::string name;
  SourceSpan declaration;
};

struct ProjectPackage {
  std::string name;
  std::string version;
  std::optional<std::string> description;
  std::optional<std::string> license;
  std::optional<std::string> licenseFile;
  std::filesystem::path sourceRoot;
  SourceSpan sourceRootDeclaration;
  ProjectNativeSettings native;
  std::optional<ProjectBuildScript> buildScript;
  std::vector<std::pair<std::string, std::filesystem::path>> modules;
  std::vector<std::pair<std::string, std::vector<std::filesystem::path>>>
      moduleImplementations;
  std::vector<std::pair<std::string, std::filesystem::path>> moduleLookupPaths;
  std::optional<std::string> defaultLibrary;
  std::vector<ProjectCapabilityRequirement> requiredCapabilities;
};

// A pinned git dependency source as spelled in the manifest: an exact URL
// plus a mandatory full 40-hex commit. Branch, tag, and range selectors are
// deliberately rejected so a build plan never depends on mutable remote
// state.
struct ProjectGitDependencySource {
  std::string url;
  std::string revision;
  SourceSpan urlDeclaration;
  SourceSpan revisionDeclaration;
};

struct ProjectRegistryDependencySource {
  std::string registry = "official";
  std::string package;
  std::string requirement;
};

struct ProjectDependency {
  std::string alias;
  // For a path dependency, the resolved package directory. A Git dependency
  // leaves this empty until workspace resolution materializes its verified
  // checkout.
  std::filesystem::path packageRoot;
  std::optional<ProjectGitDependencySource> git;
  std::optional<ProjectRegistryDependencySource> registry;
  SourceSpan declaration;
  SourceSpan pathDeclaration;
  bool optional = false;
};

struct ProjectWorkspaceManifest {
  std::vector<std::filesystem::path> members;
  std::vector<SourceSpan> memberDeclarations;
  SourceSpan declaration;
};

// One `[bindgen.<alias>]` import: the driver generates GTI declarations from
// the named C header during project builds and exposes them to this
// package's sources as `#include <alias/bindings>`. The alias occupies the
// same per-package namespace as dependency aliases.
struct ProjectBindgenImport {
  std::string alias;
  // Resolved absolute header path, contained in the package directory.
  std::filesystem::path header;
  // The package-relative spelling as declared, for relocation-stable model
  // identity.
  std::string declaredHeader;
  // Optional GTI namespace wrapped around the generated source names.
  std::string namespaceName;
  std::vector<std::filesystem::path> includeDirectories;
  // Validated `-D<name>[=<value>]` / `-U<name>` preprocessor arguments in
  // declaration order.
  std::vector<std::string> macroArguments;
  // Opt-in import policy (C-07): name selectors, GTI source renames, and
  // declared pointer-plus-count results. Function renames retain their C
  // symbol through [[link_name]]. Sorted for deterministic identity.
  std::vector<std::string> allowPatterns;
  std::vector<std::string> denyPatterns;
  std::vector<std::pair<std::string, std::string>> renames;
  std::vector<std::pair<std::string, std::string>> arrayReturns;
  SourceSpan declaration;
  SourceSpan headerDeclaration;
};

// One declared cross-compilation toolchain: `[toolchains.<triple>]`. The
// table key names the target the entry configures and is normalized through
// the compiler's own triple vocabulary, so a manifest never introduces a
// second spelling table. Selection compares only the OS, vendor, and
// architecture; the data layout always comes from the resolved build target.
struct ProjectToolchain {
  // The triple exactly as spelled in the manifest. Retained for diagnostics
  // and for a relocation-stable project model identity.
  std::string declaredTriple;
  // The normalized target the key selects.
  TargetInfo target;
  // Native C++ compiler and linker for this target. Required, because a
  // declared toolchain that named no compiler would silently fall back to
  // host discovery and link host objects into a cross build.
  std::string cxx;
  // Native C compiler. Optional here; a build that compiles C requires this
  // value or an explicit caller override.
  std::string cc;
  // Resolved platform sysroot, or empty when the entry declares none. A
  // package-contained relative spelling resolves against the package root;
  // an absolute spelling is taken as declared.
  std::filesystem::path sysroot;
  // The sysroot exactly as spelled, for model identity.
  std::string declaredSysroot;
  // Optional native triple spelling passed to the compiler as
  // `--target=<value>`. Omitted for a target-prefixed cross compiler that
  // already knows its target; required for a multi-target Clang. GTI cannot
  // verify that this spelling agrees with the selected target, so it is an
  // explicit declaration in the same sense as a native argument vector.
  std::string nativeTarget;
  SourceSpan declaration;
  SourceSpan cxxDeclaration;
  SourceSpan ccDeclaration;
  SourceSpan sysrootDeclaration;
  SourceSpan nativeTargetDeclaration;
};

enum class ProjectTargetKind {
  Executable,
  Test,
  Library,
  CompiledLibrary,
};

[[nodiscard]] std::string_view projectTargetKindName(ProjectTargetKind kind);

enum class ProjectTargetLinkage {
  None,
  Shared,
};

[[nodiscard]] std::string_view
projectTargetLinkageName(ProjectTargetLinkage linkage);

struct ProjectExport {
  std::string function;
  std::string symbol;
  SourceSpan declaration;
  SourceSpan functionDeclaration;
  SourceSpan symbolDeclaration;
};

struct CompiledSourceDependency {
  std::optional<std::string> packageAlias;
  std::string target;
  std::filesystem::path interfacePath;
  SourceSpan declaration;
  bool automatic = false;
};

struct MacosBundleSettings {
  std::string name;
  std::string identifier;
  std::string icon;
  std::vector<std::string> resources;
};

struct ProjectTarget {
  std::string name;
  ProjectTargetKind kind = ProjectTargetKind::Executable;
  ProjectTargetLinkage linkage = ProjectTargetLinkage::None;
  std::filesystem::path root;
  SourceSpan declaration;
  std::vector<ProjectExport> exports;
  std::vector<std::string> compiledFunctions;
  std::optional<CompiledLibraryImport> compiledImport;
  std::vector<CompiledLibraryImport> compiledImports;
  std::vector<CompiledSourceDependency> compiledDependencies;
  ConfigurationFlags defines;
  std::vector<SourceSpan> defineDeclarations;
  ProjectNativeSettings native;
  std::string libraryModule;
  bool packageCode = false;
  std::optional<MacosBundleSettings> macosBundle;
  std::optional<std::string> environment;
  std::optional<std::string> policy;
  SourceSpan policyDeclaration;
};

struct ProjectFeature {
  std::string name;
  std::vector<std::string> dependencies;
  ConfigurationFlags defines;
  SourceSpan declaration;
};

struct ProjectEnvironment {
  std::string name;
  std::string target;
  std::vector<std::string> features;
  SourceSpan declaration;
};

struct ProjectDependencyPolicy {
  std::string name;
  std::vector<std::string> allowedCapabilities;
  SourceSpan declaration;
};

struct ProjectGeneratorRole {
  std::string target;
  std::string role;
  std::optional<std::string> environment;
};

struct ProjectGeneratorMarker {
  std::string module;
  std::string name;
  std::vector<std::string> producers;
  std::vector<std::string> providers;
  SourceSpan declaration;
};

struct ProjectDeclarationGenerator {
  std::string name;
  std::string dependency;
  std::string module;
  std::string function;
  std::vector<std::string> sourceModules;
  std::vector<ProjectGeneratorRole> roles;
  std::vector<ProjectGeneratorMarker> markers;
  SourceSpan declaration;
};

struct ProjectTrackedOutput {
  std::string name;
  std::string dependency;
  std::string module;
  std::string function;
  std::vector<std::string> targets;
  std::vector<std::string> files;
  std::vector<std::string> sourceModules;
  std::string markerModule;
  std::string markerName;
  std::optional<std::string> declarationGenerator;
  SourceSpan declaration;
};

struct ProjectProfile {
  std::string name;
  OptimizationLevel optimization = OptimizationLevel::O0;
  CppStandard cppStandard = CppStandard::Cpp23;
  ExecutionProfile executionProfile = ExecutionProfile::SingleThreaded;
  RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off;
  // Report audit findings located inside the standard library; see
  // FrontendOptions::reportLibraryAuditFindings.
  bool rawPointerAuditLibraryFindings = false;
  WarningPolicy warningPolicy;
  bool dependencyWarnings = true;
  bool keepCpp = false;
  bool debugInfo = false;
  SourceSpan declaration;
  ConfigurationFlags defines;
  std::vector<SourceSpan> defineDeclarations;
  ProjectNativeSettings native;
  // Unset selects the target's default backend unless the profile retains
  // C++ output, which configures the C++ backend.
  std::optional<BackendKind> backend;
};

struct TransitiveBuildScriptApproval {
  std::string dependency;
  // The direct dependency's exact source, followed by the sorted sources of
  // every script-owning package, then their sorted host helper sources.
  std::vector<std::string> resolved;

  friend bool operator==(const TransitiveBuildScriptApproval &,
                         const TransitiveBuildScriptApproval &) = default;
};

struct ProjectBuildSettings {
  ConfigurationFlags defines;
  std::vector<SourceSpan> defineDeclarations;
  // Consumer-owned permission list. Dependency packages cannot authorize
  // their own build programs: only the selected root/member's [build] table
  // is consulted when plans are assembled.
  std::vector<std::string> allowedBuildScripts;
  std::vector<SourceSpan> allowedBuildScriptDeclarations;
  std::vector<TransitiveBuildScriptApproval> transitiveBuildScriptApprovals;
  SourceSpan declaration;
};

// The `[limits]` table: per-request compile-time resource limits for a
// compilation whose root (selected) package this is. Like a C++
// per-compilation flag, a dependency package's table is validated with its
// manifest but never applied to a consumer's compilation.
struct ProjectLimitSettings {
  CompileLimitOverrides values;
  SourceSpan declaration;
};

class ProjectManifest final {
public:
  ProjectManifest(
      std::filesystem::path path, ProjectPackage package,
      std::vector<ProjectTarget> targets, std::vector<ProjectProfile> profiles,
      std::vector<ProjectDependency> dependencies = {},
      std::optional<ProjectWorkspaceManifest> workspace = std::nullopt,
      ProjectBuildSettings build = {},
      std::vector<ProjectBindgenImport> bindgenImports = {},
      std::vector<ProjectToolchain> toolchains = {},
      ProjectLimitSettings limits = {},
      std::vector<ProjectDependency> buildDependencies = {},
      std::vector<ProjectFeature> features = {},
      std::vector<ProjectEnvironment> environments = {},
      std::vector<ProjectDependencyPolicy> policies = {},
      std::vector<ProjectDeclarationGenerator> generators = {},
      std::vector<ProjectTrackedOutput> outputs = {});

  [[nodiscard]] const std::filesystem::path &path() const;
  [[nodiscard]] const std::filesystem::path &packageRoot() const;
  [[nodiscard]] const ProjectPackage &package() const;
  [[nodiscard]] const std::vector<ProjectTarget> &targets() const;
  [[nodiscard]] const std::vector<ProjectProfile> &profiles() const;
  [[nodiscard]] const std::vector<ProjectDependency> &dependencies() const;
  // `[build-dependencies]`: packages only the package's GTI build program may
  // import. Same declaration forms as `[dependencies]`.
  [[nodiscard]] const std::vector<ProjectDependency> &buildDependencies() const;
  [[nodiscard]] const std::optional<ProjectWorkspaceManifest> &
  workspace() const;
  [[nodiscard]] const ProjectBuildSettings &build() const;
  [[nodiscard]] const std::vector<ProjectBindgenImport> &bindgen() const;
  [[nodiscard]] const std::vector<ProjectToolchain> &toolchains() const;
  [[nodiscard]] const ProjectLimitSettings &limits() const;
  // Finds the declared toolchain whose normalized key selects `target`.
  // Only the OS, vendor, and architecture participate.
  [[nodiscard]] const ProjectToolchain *
  findToolchain(const TargetInfo &target) const;
  [[nodiscard]] const std::vector<ProjectFeature> &features() const;
  [[nodiscard]] const std::vector<ProjectEnvironment> &environments() const;
  [[nodiscard]] const std::vector<ProjectDeclarationGenerator> &
  declarationGenerators() const {
    return projectDeclarationGenerators;
  }
  [[nodiscard]] const std::vector<ProjectTrackedOutput> &
  trackedOutputs() const {
    return projectTrackedOutputs;
  }
  [[nodiscard]] const ProjectFeature *findFeature(std::string_view name) const;
  [[nodiscard]] const ProjectEnvironment *
  findEnvironment(std::string_view name) const;
  [[nodiscard]] const ProjectDependencyPolicy *
  findPolicy(std::string_view name) const;
  [[nodiscard]] const ProjectTarget *findTarget(std::string_view name) const;
  [[nodiscard]] const ProjectProfile *findProfile(std::string_view name) const;

private:
  std::filesystem::path manifestPath;
  std::filesystem::path rootPath;
  ProjectPackage packageIdentity;
  std::vector<ProjectTarget> projectTargets;
  std::vector<ProjectProfile> buildProfiles;
  std::vector<ProjectDependency> packageDependencies;
  std::optional<ProjectWorkspaceManifest> workspaceManifest;
  ProjectBuildSettings projectBuildSettings;
  std::vector<ProjectBindgenImport> projectBindgenImports;
  std::vector<ProjectToolchain> projectToolchains;
  ProjectLimitSettings projectLimits;
  std::vector<ProjectDependency> packageBuildDependencies;
  std::vector<ProjectFeature> projectFeatures;
  std::vector<ProjectEnvironment> projectEnvironments;
  std::vector<ProjectDependencyPolicy> projectPolicies;
  std::vector<ProjectDeclarationGenerator> projectDeclarationGenerators;
  std::vector<ProjectTrackedOutput> projectTrackedOutputs;
};

enum class ManifestDiscoveryStatus {
  Found,
  NotFound,
  FilesystemFailure,
};

struct ManifestDiscoveryResult {
  ManifestDiscoveryStatus status = ManifestDiscoveryStatus::NotFound;
  std::optional<std::filesystem::path> path;
  std::vector<Diagnostic> diagnostics;

  [[nodiscard]] bool succeeded() const {
    return status == ManifestDiscoveryStatus::Found && path.has_value();
  }
};

enum class ManifestLoadStatus {
  Success,
  IoFailure,
  ParseFailure,
  ValidationFailure,
};

struct ManifestLoadResult {
  ManifestLoadStatus status = ManifestLoadStatus::ValidationFailure;
  std::optional<ProjectManifest> manifest;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;

  [[nodiscard]] bool succeeded() const {
    return status == ManifestLoadStatus::Success && manifest.has_value();
  }
};

[[nodiscard]] ManifestDiscoveryResult
discoverProjectManifest(const std::filesystem::path &startDirectory);

[[nodiscard]] ManifestLoadResult loadProjectManifest(
    const std::filesystem::path &manifestPath,
    const std::optional<std::string> &textOverride = std::nullopt,
    ManifestFeaturePolicy features = {});

} // namespace lang::driver
