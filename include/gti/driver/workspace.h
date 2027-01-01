#pragma once

#include "gti/driver/dependencies.h"
#include "gti/driver/manifest.h"
#include "gti/driver/registry.h"
#include "gti/source_graph.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang::driver {

enum class ProjectPackageMembership {
  Root,
  Member,
  Dependency,
};

struct ResolvedProjectDependency {
  std::string alias;
  std::string targetIdentity;
  std::filesystem::path targetRoot;
  SourceSpan declaration;
};

struct ResolvedProjectPackage {
  ProjectManifest manifest;
  ProjectPackageMembership membership = ProjectPackageMembership::Dependency;
  std::vector<ResolvedProjectDependency> dependencies;
  // Edges from `[build-dependencies]`, visible only to this package's GTI
  // build program.
  std::vector<ResolvedProjectDependency> buildDependencies;
  // Set for a git-sourced package: the pinned acquisition source and the
  // verified content checksum of its materialized tree.
  std::optional<GitSourceKey> gitSource;
  std::string gitChecksum;
  std::optional<LockedRegistryPackage> registrySource;

  [[nodiscard]] std::string identity() const;
  // Logical source/revision/checksum identity for Git or registry packages.
  [[nodiscard]] std::optional<std::string> sourceIdentity() const;
  [[nodiscard]] bool selectable() const;
};

// How workspace resolution treats pinned git dependencies. Stored trees are
// always checksum-verified before source loading; the policy only selects
// whether gti.lock is the coverage authority and whether a missing checkout
// may be acquired.
struct WorkspaceDependencyPolicy {
  // Verify every git dependency against gti.lock (missing or stale coverage
  // is a diagnostic). Only `gti fetch` resolves without this requirement,
  // because it exists to write the lock.
  bool requireLock = true;
  // Permit running git to materialize a missing checkout. `--offline`,
  // `--locked`, `gti metadata`, and `gti clean` refuse acquisition.
  bool allowAcquisition = true;
  // Registry acquisition is explicit: only fetch/add opt in. Normal builds,
  // metadata, project facts and LSP snapshots remain offline for registries.
  bool acquireRegistry = false;
  // Explicit fetch/add may unpack verified archives, even offline. Read-only
  // project facts never create an extracted source directory.
  bool materializeRegistry = false;
  // Add selects the latest compatible direct package, even if it was already
  // transitively locked. Reused exact versions still retain integrity checks.
  std::optional<RegistryPackageKey> preferLatestRegistryPackage;
  std::string fetchDependency;
  // Lock-writing commands resolve the union of optional edges. Ordinary
  // builds consult the same pins but follow only selected edges.
  bool includeOptionalDependencies = false;
};

struct ProjectSelection {
  std::optional<std::string> environment;
  std::optional<std::string> target;
  std::vector<std::string> features;
  // Manifest-only inspection for enumerating presets. No dependency graph is
  // available and the result cannot be used to plan a build.
  bool enumerateOnly = false;
};

struct ResolvedProjectSelection {
  std::optional<std::string> target;
  std::vector<std::string> features;
  std::optional<std::string> preset;
  ConfigurationFlags defines;
  bool metadataOnly = false;
};

class ProjectWorkspace;
struct WorkspaceResolutionResult;

// A proposed manifest edit supplied as source text. Resolution observes it
// without changing files; used by `gti add` before publishing any project edit.
struct WorkspaceManifestOverlay {
  std::filesystem::path path;
  std::string text;
};

[[nodiscard]] WorkspaceResolutionResult resolveProjectWorkspace(
    const std::filesystem::path &startDirectory,
    const std::optional<std::string> &requestedPackage = std::nullopt,
    const WorkspaceDependencyPolicy &dependencyPolicy = {},
    const std::optional<WorkspaceManifestOverlay> &overlay = std::nullopt,
    ManifestFeaturePolicy manifestFeatures = {},
    const ProjectSelection &selection = {});

// The lock closure `gti fetch` records: one entry per Git/registry package in
// the resolved workspace, with its verified checksums and the identities of its
// direct manifest dependencies.
[[nodiscard]] DependencyLock
lockFromWorkspace(const ProjectWorkspace &workspace);

class ProjectWorkspace final {
public:
  [[nodiscard]] const std::filesystem::path &root() const;
  [[nodiscard]] bool declared() const;
  [[nodiscard]] const ResolvedProjectSelection &selection() const;
  // Packages the selected program may draw on. Packages reached only through
  // `[build-dependencies]` are kept apart in buildOnlyPackages(), so no
  // program, library or native group can include them.
  [[nodiscard]] const std::vector<ResolvedProjectPackage> &packages() const;
  [[nodiscard]] const std::vector<ResolvedProjectPackage> &
  buildOnlyPackages() const;
  [[nodiscard]] const ResolvedProjectPackage &selectedPackage() const;
  [[nodiscard]] const ResolvedProjectPackage *
  findPackage(std::string_view identity) const;
  // Narrow source ownership and native inputs to a library's own dependency
  // closure. Outputs remain under the consuming workspace's managed root.
  [[nodiscard]] ProjectWorkspace
  buildViewFor(const ResolvedProjectPackage &package) const;
  [[nodiscard]] std::vector<PackageSourceRoot> packageSourceRoots() const;
  // The packages `owner`'s build program may import: its build dependencies
  // and their ordinary dependency closure, in workspace order.
  [[nodiscard]] std::vector<const ResolvedProjectPackage *>
  buildDependencyClosure(const ResolvedProjectPackage &owner) const;
  // Source owners for compiling `owner`'s GTI build program: the owner, whose
  // imports reach only its build dependencies, then their closure. Builds and
  // editor analysis of the program both use this.
  [[nodiscard]] std::vector<PackageSourceRoot>
  buildProgramSourceRoots(const ResolvedProjectPackage &owner) const;
  // Program-wide [build] flags from the selected package and its transitive
  // dependency closure; target/profile flags are selected separately.
  [[nodiscard]] ConfigurationFlags configurationFlags() const;
  // Selected consumer target/profile names are declared even when inactive.
  [[nodiscard]] ConfigurationFlags declaredConfigurationFlags() const;
  [[nodiscard]] std::string modelIdentity() const;

private:
  friend WorkspaceResolutionResult
  resolveProjectWorkspace(const std::filesystem::path &,
                          const std::optional<std::string> &,
                          const WorkspaceDependencyPolicy &,
                          const std::optional<WorkspaceManifestOverlay> &,
                          ManifestFeaturePolicy, const ProjectSelection &);

  ProjectWorkspace(std::filesystem::path root,
                   std::vector<ResolvedProjectPackage> packages,
                   std::string selectedIdentity, bool declaredWorkspace,
                   std::vector<ResolvedProjectPackage> buildOnly = {},
                   ResolvedProjectSelection selection = {});

  std::filesystem::path workspaceRoot;
  std::vector<ResolvedProjectPackage> resolvedPackages;
  std::vector<ResolvedProjectPackage> buildOnlyResolvedPackages;
  std::string selectedPackageIdentity;
  bool explicitWorkspace = false;
  ResolvedProjectSelection resolvedSelection;
};

// Validate a target using its selected package's active artifact graph. The
// separately resolved host build dependency graph uses build-script approval.
[[nodiscard]] bool
validateProjectDependencyPolicy(const ProjectWorkspace &workspace,
                                const ProjectTarget &target,
                                std::vector<Diagnostic> &diagnostics);

[[nodiscard]] std::string
projectSelectionJson(const ProjectWorkspace &workspace,
                     const ProjectTarget &target, std::string_view profile,
                     const ConfigurationFlags &cliDefines,
                     std::string_view platform = {});

struct LockedBuildScriptRequest {
  TransitiveBuildScriptApproval approval;
  std::vector<std::string> scriptPackages;
};

// Uses only verified registry identities in the resolved graph. An empty
// result grants no authority, including when the dependency has no scripts.
[[nodiscard]] std::optional<LockedBuildScriptRequest>
lockedBuildScriptRequest(const ProjectWorkspace &workspace,
                         const ResolvedProjectDependency &dependency);

// An approval covers a request through the same dependency alias whose
// script-owning sources match exactly. The recorded source of the direct
// dependency describes what was reviewed but does not limit the approval: a
// new release that runs no new or changed script needs no new review.
[[nodiscard]] bool
buildScriptApprovalCovers(const TransitiveBuildScriptApproval &approval,
                          const TransitiveBuildScriptApproval &request);

enum class WorkspaceResolutionStatus {
  Success,
  DiscoveryFailure,
  ManifestFailure,
  GraphFailure,
  SelectionFailure,
};

struct WorkspaceResolutionResult {
  WorkspaceResolutionStatus status =
      WorkspaceResolutionStatus::DiscoveryFailure;
  std::optional<ProjectWorkspace> workspace;
  SourceManager sources;
  std::vector<Diagnostic> diagnostics;

  [[nodiscard]] bool succeeded() const {
    return status == WorkspaceResolutionStatus::Success &&
           workspace.has_value();
  }
};

// One configuration policy shared by build plans and read-only project facts.
// Only the selected consumer's profile and target contribute scoped flags;
// dependency [build] flags have already been collected in packageFlags.
[[nodiscard]] ConfigurationFlags
composeProjectConfigurationFlags(ConfigurationFlags packageFlags,
                                 const ConfigurationFlags &profileFlags,
                                 const ConfigurationFlags &targetFlags = {},
                                 const ConfigurationFlags &commandFlags = {});

} // namespace lang::driver
