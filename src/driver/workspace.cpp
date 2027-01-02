#include "gti/driver/workspace.h"

#include "gti/driver/artifact.h"
#include "gti/driver/dependencies.h"
#include "gti/driver/registry.h"

#include <llvm/Support/JSON.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang::driver {
namespace {

constexpr std::string_view manifestFilename = "gti.toml";

Diagnostic workspaceDiagnostic(std::string code, SourceSpan span,
                               std::string message) {
  return makeDiagnostic(std::move(code), DiagnosticPhase::Driver,
                        std::move(span), std::move(message));
}

SourceSpan manifestSpan(const ProjectManifest &manifest) {
  if (!manifest.targets().empty()) {
    return manifest.targets().front().declaration;
  }
  return {manifest.path().string(), 0, 1, 1};
}

void mergeSources(SourceManager &destination, const SourceManager &source) {
  for (const std::string &name : source.names()) {
    if (const std::string *text = source.find(name)) {
      destination.set(name, *text);
    }
  }
}

int membershipRank(ProjectPackageMembership membership) {
  switch (membership) {
  case ProjectPackageMembership::Root:
    return 2;
  case ProjectPackageMembership::Member:
    return 1;
  case ProjectPackageMembership::Dependency:
    return 0;
  }
  return 0;
}

bool pathIsWithin(const std::filesystem::path &root,
                  const std::filesystem::path &candidate) {
  auto rootPart = root.begin();
  auto candidatePart = candidate.begin();
  for (; rootPart != root.end() && candidatePart != candidate.end();
       ++rootPart, ++candidatePart) {
    if (*rootPart != *candidatePart) {
      return false;
    }
  }
  return rootPart == root.end();
}

} // namespace

std::string ResolvedProjectPackage::identity() const {
  return manifest.package().name + "@" + manifest.package().version;
}

std::optional<std::string> ResolvedProjectPackage::sourceIdentity() const {
  if (registrySource) {
    const auto &source = *registrySource;
    return "registry+" + source.registry + ":" + source.package + "@" +
           source.version + "#" + source.checksum + "#" +
           source.metadataChecksum;
  }
  if (!gitSource) {
    return std::nullopt;
  }
  return "git+" + gitSource->url + "#" + gitSource->revision + "#" +
         gitChecksum;
}

bool ResolvedProjectPackage::selectable() const {
  return membership != ProjectPackageMembership::Dependency;
}

ProjectWorkspace::ProjectWorkspace(
    std::filesystem::path root, std::vector<ResolvedProjectPackage> packages,
    std::string selectedIdentity, bool declaredWorkspace,
    std::vector<ResolvedProjectPackage> buildOnly,
    ResolvedProjectSelection selection)
    : workspaceRoot(std::move(root)), resolvedPackages(std::move(packages)),
      buildOnlyResolvedPackages(std::move(buildOnly)),
      selectedPackageIdentity(std::move(selectedIdentity)),
      explicitWorkspace(declaredWorkspace),
      resolvedSelection(std::move(selection)) {}

const std::filesystem::path &ProjectWorkspace::root() const {
  return workspaceRoot;
}

bool ProjectWorkspace::declared() const { return explicitWorkspace; }

const ResolvedProjectSelection &ProjectWorkspace::selection() const {
  return resolvedSelection;
}

const std::vector<ResolvedProjectPackage> &ProjectWorkspace::packages() const {
  return resolvedPackages;
}

const std::vector<ResolvedProjectPackage> &
ProjectWorkspace::buildOnlyPackages() const {
  return buildOnlyResolvedPackages;
}

const ResolvedProjectPackage &ProjectWorkspace::selectedPackage() const {
  return *findPackage(selectedPackageIdentity);
}

const ResolvedProjectPackage *
ProjectWorkspace::findPackage(std::string_view identity) const {
  const auto found =
      std::find_if(resolvedPackages.begin(), resolvedPackages.end(),
                   [identity](const ResolvedProjectPackage &package) {
                     return package.identity() == identity;
                   });
  if (found != resolvedPackages.end())
    return &*found;
  const auto buildOnly = std::find_if(
      buildOnlyResolvedPackages.begin(), buildOnlyResolvedPackages.end(),
      [identity](const ResolvedProjectPackage &package) {
        return package.identity() == identity;
      });
  return buildOnly == buildOnlyResolvedPackages.end() ? nullptr : &*buildOnly;
}

ProjectWorkspace
ProjectWorkspace::buildViewFor(const ResolvedProjectPackage &selected) const {
  std::set<std::string> reachable;
  std::vector<const ResolvedProjectPackage *> pending{&selected};
  while (!pending.empty()) {
    const auto *package = pending.back();
    pending.pop_back();
    if (!reachable.insert(package->identity()).second)
      continue;
    for (const auto &edge : package->dependencies)
      if (const auto *child = findPackage(edge.targetIdentity))
        pending.push_back(child);
  }
  std::vector<ResolvedProjectPackage> packages;
  for (const auto &package : resolvedPackages)
    if (reachable.contains(package.identity()))
      packages.push_back(package);
  return ProjectWorkspace(workspaceRoot, std::move(packages),
                          selected.identity(), explicitWorkspace, {},
                          selected.identity() == selectedPackageIdentity
                              ? resolvedSelection
                              : ResolvedProjectSelection{});
}

std::optional<LockedBuildScriptRequest>
lockedBuildScriptRequest(const ProjectWorkspace &workspace,
                         const ResolvedProjectDependency &dependency) {
  const auto *root = workspace.findPackage(dependency.targetIdentity);
  if (!root || !root->registrySource)
    return std::nullopt;
  LockedBuildScriptRequest request{
      .approval = {
          .dependency = dependency.alias,
          .resolved = {root->identity() + " " + *root->sourceIdentity()}}};
  std::set<std::string> seen;
  std::map<std::string, std::string> scripts, helpers;
  std::vector<const ResolvedProjectPackage *> pending{root};
  while (!pending.empty()) {
    const auto *package = pending.back();
    pending.pop_back();
    if (!package->registrySource)
      return std::nullopt;
    if (!seen.insert(package->identity()).second)
      continue;
    if (package->manifest.package().buildScript) {
      scripts.emplace(package->identity(), *package->sourceIdentity());
      // The host executes imported code too. A compatible helper update must
      // invalidate review even when the script's own archive is unchanged.
      for (const auto *helper : workspace.buildDependencyClosure(*package)) {
        if (!helper->registrySource)
          return std::nullopt;
        helpers.emplace(helper->identity(), *helper->sourceIdentity());
      }
    }
    for (const auto &edge : package->dependencies) {
      const auto *child = workspace.findPackage(edge.targetIdentity);
      if (!child)
        return std::nullopt;
      pending.push_back(child);
    }
  }
  if (scripts.empty())
    return std::nullopt;
  for (const auto &[identity, source] : scripts) {
    request.approval.resolved.push_back(identity + " " + source);
    request.scriptPackages.push_back(identity);
  }
  for (const auto &[identity, source] : helpers)
    request.approval.resolved.push_back(identity + " " + source);
  return request;
}

bool buildScriptApprovalCovers(const TransitiveBuildScriptApproval &approval,
                               const TransitiveBuildScriptApproval &request) {
  return approval.dependency == request.dependency &&
         !approval.resolved.empty() && !request.resolved.empty() &&
         std::equal(
             std::next(approval.resolved.begin()), approval.resolved.end(),
             std::next(request.resolved.begin()), request.resolved.end());
}

namespace {
std::vector<PackageSourceRoot>
sourceRootsOf(const std::vector<const ResolvedProjectPackage *> &packages,
              const std::filesystem::path &workspaceRoot) {
  std::vector<PackageSourceRoot> roots;
  roots.reserve(packages.size());
  for (const ResolvedProjectPackage *owner : packages) {
    const ResolvedProjectPackage &package = *owner;
    PackageSourceRoot root{
        .identity = package.identity(),
        .name = package.manifest.package().name,
        .packageRoot = package.manifest.packageRoot(),
        .sourceRoot = package.manifest.package().sourceRoot,
        .modules = package.manifest.package().modules,
        .moduleImplementations =
            package.manifest.package().moduleImplementations,
        .moduleLookupPaths = package.manifest.package().moduleLookupPaths,
        .packageVersion = package.manifest.package().version};
    if (const auto &name = package.manifest.package().defaultLibrary) {
      const auto *library = package.manifest.findTarget(*name);
      if (!library->libraryModule.empty()) {
        root.defaultModule = library->libraryModule;
        const auto registered = std::find_if(
            root.modules.begin(), root.modules.end(), [&](const auto &module) {
              return module.first == root.defaultModule;
            });
        if (registered == root.modules.end())
          root.modules.emplace_back(root.defaultModule, library->root);
      }
    }
    root.dependencies.reserve(package.dependencies.size());
    for (const ResolvedProjectDependency &dependency : package.dependencies) {
      root.dependencies.push_back(
          {.alias = dependency.alias,
           .targetIdentity = dependency.targetIdentity});
    }
    std::vector<PackageSourceRoot> generated;
    for (const auto &import : package.manifest.bindgen()) {
      const auto directory =
          workspaceRoot / "build" / "gti" / "bindgen" /
          portableProjectNameKey(package.manifest.package().name) /
          import.alias;
      const auto identity = package.identity() + "/bindgen/" + import.alias;
      root.dependencies.push_back(
          {.alias = import.alias, .targetIdentity = identity});
      generated.push_back(
          {.identity = identity,
           .name = import.alias,
           .packageRoot = directory,
           .sourceRoot = directory,
           .modules = {{"bindings", directory / "bindings.gti"}},
           .kind = SourceOwnerKind::Generated});
    }
    roots.push_back(std::move(root));
    for (auto &owner : generated)
      roots.push_back(std::move(owner));
  }
  return roots;
}
} // namespace

std::vector<PackageSourceRoot> ProjectWorkspace::packageSourceRoots() const {
  std::vector<const ResolvedProjectPackage *> packages;
  packages.reserve(resolvedPackages.size());
  for (const ResolvedProjectPackage &package : resolvedPackages)
    packages.push_back(&package);
  return sourceRootsOf(packages, workspaceRoot);
}

std::vector<const ResolvedProjectPackage *>
ProjectWorkspace::buildDependencyClosure(
    const ResolvedProjectPackage &owner) const {
  std::set<std::string> reachable;
  std::vector<const ResolvedProjectPackage *> pending;
  for (const auto &edge : owner.buildDependencies)
    if (const auto *target = findPackage(edge.targetIdentity))
      pending.push_back(target);
  while (!pending.empty()) {
    const auto *package = pending.back();
    pending.pop_back();
    if (!reachable.insert(package->identity()).second)
      continue;
    for (const auto &edge : package->dependencies)
      if (const auto *child = findPackage(edge.targetIdentity))
        pending.push_back(child);
  }
  std::vector<const ResolvedProjectPackage *> closure;
  for (const auto *list : {&resolvedPackages, &buildOnlyResolvedPackages})
    for (const auto &package : *list)
      if (reachable.contains(package.identity()))
        closure.push_back(&package);
  return closure;
}

std::vector<PackageSourceRoot> ProjectWorkspace::buildProgramSourceRoots(
    const ResolvedProjectPackage &owner) const {
  PackageSourceRoot program{.identity = owner.identity(),
                            .name = owner.manifest.package().name,
                            .packageRoot = owner.manifest.packageRoot(),
                            .sourceRoot = owner.manifest.packageRoot(),
                            .packageVersion = owner.manifest.package().version};
  for (const auto &edge : owner.buildDependencies)
    program.dependencies.push_back(
        {.alias = edge.alias, .targetIdentity = edge.targetIdentity});
  std::vector<PackageSourceRoot> roots{std::move(program)};
  auto closure = sourceRootsOf(buildDependencyClosure(owner), workspaceRoot);
  roots.insert(roots.end(), std::make_move_iterator(closure.begin()),
               std::make_move_iterator(closure.end()));
  return roots;
}

ConfigurationFlags ProjectWorkspace::configurationFlags() const {
  ConfigurationFlags flags = resolvedSelection.defines;
  std::set<std::string> visited;
  std::vector<const ResolvedProjectPackage *> pending{&selectedPackage()};
  while (!pending.empty()) {
    const ResolvedProjectPackage &package = *pending.back();
    pending.pop_back();
    if (!visited.insert(package.identity()).second) {
      continue;
    }
    const ConfigurationFlags &declared = package.manifest.build().defines;
    flags.insert(flags.end(), declared.begin(), declared.end());
    for (const ResolvedProjectDependency &dependency : package.dependencies) {
      if (const ResolvedProjectPackage *target =
              findPackage(dependency.targetIdentity)) {
        pending.push_back(target);
      }
    }
  }
  normalizeConfigurationFlags(flags);
  return flags;
}

ConfigurationFlags ProjectWorkspace::declaredConfigurationFlags() const {
  ConfigurationFlags flags = configurationFlags();
  const auto &manifest = selectedPackage().manifest;
  for (const auto &feature : manifest.features()) {
    flags.insert(flags.end(), feature.defines.begin(), feature.defines.end());
  }
  for (const auto &profile : manifest.profiles()) {
    flags.insert(flags.end(), profile.defines.begin(), profile.defines.end());
  }
  for (const auto &target : manifest.targets()) {
    flags.insert(flags.end(), target.defines.begin(), target.defines.end());
  }
  normalizeConfigurationFlags(flags);
  return flags;
}

ConfigurationFlags
composeProjectConfigurationFlags(ConfigurationFlags packageFlags,
                                 const ConfigurationFlags &profileFlags,
                                 const ConfigurationFlags &targetFlags,
                                 const ConfigurationFlags &commandFlags) {
  for (const auto *flags : {&profileFlags, &targetFlags, &commandFlags}) {
    packageFlags.insert(packageFlags.end(), flags->begin(), flags->end());
  }
  normalizeConfigurationFlags(packageFlags);
  return packageFlags;
}

std::string ProjectWorkspace::modelIdentity() const {
  std::string identity = "gti-workspace-v1";
  for (const auto &feature : resolvedSelection.features)
    identity += "\nfeature:" + feature;
  const auto &manifest = selectedPackage().manifest;
  for (const auto &generator : manifest.declarationGenerators()) {
    identity += "\ndeclaration-generator:" + generator.name + ":" +
                generator.dependency + ":" + generator.module + ":" +
                generator.function;
    for (const auto &module : generator.sourceModules)
      identity += "\ngenerator-source-module:" + module;
    for (const auto &role : generator.roles)
      identity += "\ngenerator-role:" + role.target + ":" + role.role + ":" +
                  role.environment.value_or("");
    for (const auto &marker : generator.markers) {
      identity += "\ngenerator-marker:" + marker.module + ":" + marker.name;
      for (const auto &role : marker.producers)
        identity += "\ngenerator-producer:" + role;
      for (const auto &role : marker.providers)
        identity += "\ngenerator-provider:" + role;
    }
  }
  if (!manifest.declarationGenerators().empty()) {
    for (const auto &target : manifest.targets()) {
      const auto *policy =
          target.policy ? manifest.findPolicy(*target.policy) : nullptr;
      if (!policy)
        continue;
      identity +=
          "\ngenerator-target-policy:" + target.name + ":" + policy->name;
      for (const auto &label : policy->allowedCapabilities)
        identity +=
            "\ngenerator-policy-capability:" + std::to_string(label.size()) +
            ":" + label;
    }
  }
  for (const auto &output : manifest.trackedOutputs()) {
    identity += "\ntracked-output:" + output.name + ":" + output.module + "." +
                output.function;
    for (const auto &target : output.targets)
      identity += "\noutput-target:" + target;
    for (const auto &file : output.files)
      identity += "\noutput-file:" + file;
    for (const auto &module : output.sourceModules)
      identity += "\noutput-source-module:" + module;
    if (!output.markerModule.empty())
      identity +=
          "\noutput-marker:" + output.markerModule + ":" + output.markerName;
    if (output.declarationGenerator)
      identity +=
          "\noutput-declaration-generator:" + *output.declarationGenerator;
  }
  for (const ResolvedProjectPackage &package : resolvedPackages) {
    identity += "\npackage:" + package.identity();
    if (package.manifest.package().defaultLibrary)
      identity +=
          "\ndefault-library:" + *package.manifest.package().defaultLibrary;
    for (const auto &[name, path] : package.manifest.package().modules) {
      identity += "\nmodule:" + package.identity() + ":" + name + "=" +
                  path.lexically_relative(package.manifest.packageRoot())
                      .generic_string();
    }
    for (const auto &[name, paths] :
         package.manifest.package().moduleImplementations) {
      for (const auto &path : paths)
        identity += "\nimplementation:" + package.identity() + ":" + name +
                    "=" +
                    path.lexically_relative(package.manifest.packageRoot())
                        .generic_string();
    }
    if (const std::optional<std::string> source = package.sourceIdentity()) {
      // A git-sourced package's exact acquisition identity participates so
      // two revisions of one name@version can never share build state.
      identity += "@" + *source;
    }
    for (const ResolvedProjectDependency &dependency : package.dependencies) {
      identity += "\ndependency:" + package.identity() + ":" +
                  dependency.alias + "=" + dependency.targetIdentity;
    }
    for (const auto &import : package.manifest.bindgen()) {
      identity += "\nbindgen:" + package.identity() + ":" + import.alias + "=" +
                  import.declaredHeader + "|module=bindings";
      identity += "|namespace=" + import.namespaceName;
      for (const auto &directory : import.includeDirectories)
        identity += "|include=" +
                    directory.lexically_relative(package.manifest.packageRoot())
                        .generic_string();
      for (const auto &argument : import.macroArguments)
        identity += "|macro=" + argument;
      for (const auto &pattern : import.allowPatterns)
        identity += "|allow=" + pattern;
      for (const auto &pattern : import.denyPatterns)
        identity += "|deny=" + pattern;
      for (const auto &[from, to] : import.renames)
        identity += "|rename=" + from + ">" + to;
      for (const auto &[function, count] : import.arrayReturns)
        identity += "|array=" + function + ">" + count;
    }
  }
  return identity;
}

namespace {

struct ArtifactDependencyPath {
  const ResolvedProjectPackage *package;
  std::size_t parent;
  const ResolvedProjectDependency *incoming;
};

std::vector<ArtifactDependencyPath>
artifactDependencyPaths(const ProjectWorkspace &workspace) {
  const auto &root = workspace.selectedPackage();
  std::vector<ArtifactDependencyPath> paths{
      {.package = &root, .parent = 0, .incoming = nullptr}};
  std::unordered_map<std::string, const ResolvedProjectPackage *> byIdentity;
  for (const auto &package : workspace.packages())
    byIdentity.emplace(package.identity(), &package);
  std::set<std::string> visited{root.identity()};
  for (std::size_t index = 0; index < paths.size(); ++index) {
    std::vector<const ResolvedProjectDependency *> edges;
    for (const auto &edge : paths[index].package->dependencies)
      edges.push_back(&edge);
    std::ranges::sort(edges, [](const auto *left, const auto *right) {
      return std::tie(left->targetIdentity, left->alias) <
             std::tie(right->targetIdentity, right->alias);
    });
    for (const auto *edge : edges) {
      if (const auto target = byIdentity.find(edge->targetIdentity);
          target != byIdentity.end() &&
          visited.insert(edge->targetIdentity).second) {
        paths.push_back(
            {.package = target->second, .parent = index, .incoming = edge});
      }
    }
  }
  return paths;
}

llvm::json::Array jsonStrings(const std::vector<std::string> &strings) {
  llvm::json::Array value;
  for (const auto &string : strings)
    value.push_back(string);
  return value;
}

llvm::json::Value jsonOptionalString(const std::optional<std::string> &value) {
  if (value)
    return *value;
  return nullptr;
}

} // namespace

bool validateProjectDependencyPolicy(const ProjectWorkspace &workspace,
                                     const ProjectTarget &target,
                                     std::vector<Diagnostic> &diagnostics) {
  if (workspace.selection().metadataOnly) {
    diagnostics.push_back(workspaceDiagnostic(
        "GTI-B1609", target.declaration,
        "Manifest-only enumeration cannot provide a build plan."));
    return false;
  }
  if (!target.policy)
    return true;
  const auto *policy =
      workspace.selectedPackage().manifest.findPolicy(*target.policy);
  if (!policy) {
    diagnostics.push_back(workspaceDiagnostic(
        "GTI-B1610", target.policyDeclaration,
        "Target '" + target.name + "' names an unknown dependency policy."));
    return false;
  }
  const auto paths = artifactDependencyPaths(workspace);
  for (std::size_t index = 0; index < paths.size(); ++index) {
    const auto &package = paths[index].package->manifest.package();
    for (const auto &required : package.requiredCapabilities) {
      if (std::ranges::binary_search(policy->allowedCapabilities,
                                     required.name))
        continue;
      std::vector<std::size_t> chain{index};
      while (chain.back() != 0)
        chain.push_back(paths[chain.back()].parent);
      std::ranges::reverse(chain);
      std::string description;
      for (const auto step : chain) {
        if (step != 0)
          description += " -> ";
        description += paths[step].package->manifest.package().name;
      }
      auto diagnostic =
          workspaceDiagnostic("GTI-B1610", target.policyDeclaration,
                              "Target '" + target.name + "' (policy '" +
                                  policy->name + "') excludes capability '" +
                                  required.name + "': " + description + ".");
      for (const auto step : chain) {
        if (const auto *edge = paths[step].incoming) {
          diagnostic.related.push_back(
              {edge->declaration, "Dependency '" + edge->alias +
                                      "' resolves to " + edge->targetIdentity +
                                      "."});
        }
      }
      diagnostic.related.push_back(
          {required.declaration,
           "Package '" + package.name + "' declares this requirement."});
      diagnostic.hints.push_back("Remove the dependency path or review the "
                                 "target's dependency policy.");
      diagnostics.push_back(std::move(diagnostic));
      return false;
    }
  }
  return true;
}

std::string projectSelectionJson(const ProjectWorkspace &workspace,
                                 const ProjectTarget &target,
                                 std::string_view profile,
                                 const ConfigurationFlags &cliDefines,
                                 std::string_view platform) {
  using llvm::json::Array;
  using llvm::json::Object;
  const auto &selection = workspace.selection();
  const auto &manifest = workspace.selectedPackage().manifest;
  const auto *profileConfig = manifest.findProfile(profile);
  ConfigurationFlags flags;
  std::map<std::string, std::vector<std::string>> origins;
  const auto addDefines = [&](const ConfigurationFlags &defines,
                              const std::string &origin) {
    for (const auto &name : defines)
      origins[name].push_back(origin);
  };
  if (profileConfig)
    addDefines(profileConfig->defines, "profile:" + std::string(profile));
  addDefines(target.defines, "target:" + target.name);
  addDefines(cliDefines, "command");
  for (const auto &name : selection.features) {
    if (const auto *feature = manifest.findFeature(name))
      addDefines(feature->defines, "feature:" + name);
  }

  Array packages;
  Array hostEdges;
  std::set<std::string> inspectedHostOwners;
  std::set<std::string> inspectedHostPackages;
  const auto recordHostEdges = [&](const ResolvedProjectPackage &owner) {
    if (!inspectedHostOwners.insert(owner.identity()).second)
      return;
    for (const auto &edge : owner.buildDependencies) {
      hostEdges.push_back(Object{{"owner", owner.identity()},
                                 {"alias", edge.alias},
                                 {"target", edge.targetIdentity},
                                 {"kind", "build_dependency"}});
    }
  };
  for (const auto &path : artifactDependencyPaths(workspace)) {
    const auto &package = *path.package;
    addDefines(package.manifest.build().defines,
               "package:" + package.identity());
    Array edges;
    for (const auto &edge : package.dependencies) {
      edges.push_back(
          Object{{"alias", edge.alias}, {"target", edge.targetIdentity}});
    }
    Array requirements;
    for (const auto &entry : package.manifest.package().requiredCapabilities)
      requirements.push_back(entry.name);
    packages.push_back(
        Object{{"identity", package.identity()},
               {"dependencies", std::move(edges)},
               {"requires_capabilities", std::move(requirements)}});
    recordHostEdges(package);
    for (const auto *host : workspace.buildDependencyClosure(package)) {
      recordHostEdges(*host);
      if (!inspectedHostPackages.insert(host->identity()).second)
        continue;
      for (const auto &edge : host->dependencies) {
        hostEdges.push_back(Object{{"owner", host->identity()},
                                   {"alias", edge.alias},
                                   {"target", edge.targetIdentity},
                                   {"kind", "host_dependency"}});
      }
    }
  }

  Object flagOrigins;
  for (auto &[flag, provenance] : origins) {
    flags.push_back(flag);
    std::ranges::sort(provenance);
    provenance.erase(std::unique(provenance.begin(), provenance.end()),
                     provenance.end());
    flagOrigins[flag] = jsonStrings(provenance);
  }
  const auto *policy =
      target.policy ? manifest.findPolicy(*target.policy) : nullptr;
  llvm::json::Value policyValue = nullptr;
  if (policy) {
    policyValue = Object{{"name", policy->name},
                         {"allow", jsonStrings(policy->allowedCapabilities)}};
  }

  Array command{"gti",
                "build",
                target.name,
                "--package",
                manifest.package().name,
                "--profile",
                std::string(profile)};
  if (!platform.empty()) {
    command.push_back("--target");
    command.push_back(std::string(platform));
  }
  for (const auto &name : selection.features) {
    command.push_back("--feature");
    command.push_back(name);
  }
  for (const auto &define : cliDefines) {
    command.push_back("-D");
    command.push_back(define);
  }
  Object plan{{"version", 1},
              {"package", manifest.package().name},
              {"target", target.name},
              {"environment", jsonOptionalString(target.environment)},
              {"platform", std::string(platform)},
              {"profile", std::string(profile)},
              {"preset", jsonOptionalString(selection.preset)},
              {"features", jsonStrings(selection.features)},
              {"defines", jsonStrings(flags)},
              {"define_origins", std::move(flagOrigins)},
              {"policy", std::move(policyValue)},
              {"packages", std::move(packages)},
              {"host_dependencies", std::move(hostEdges)},
              {"expanded_command", std::move(command)}};
  Array generators;
  for (const auto &generator : manifest.declarationGenerators()) {
    const auto role = std::ranges::find(generator.roles, target.name,
                                        &ProjectGeneratorRole::target);
    if (role == generator.roles.end())
      continue;
    Array roles;
    for (const auto &peer : generator.roles)
      roles.push_back(
          Object{{"target", peer.target},
                 {"role", peer.role},
                 {"environment", jsonOptionalString(peer.environment)}});
    Array markers;
    for (const auto &marker : generator.markers)
      markers.push_back(Object{{"module", marker.module},
                               {"name", marker.name},
                               {"producers", jsonStrings(marker.producers)},
                               {"provide", jsonStrings(marker.providers)}});
    generators.push_back(
        Object{{"name", generator.name},
               {"role", role->role},
               {"dependency", generator.dependency},
               {"module", generator.module},
               {"function", generator.function},
               {"source_modules", jsonStrings(generator.sourceModules)},
               {"roles", std::move(roles)},
               {"markers", std::move(markers)}});
  }
  if (!generators.empty())
    plan["declaration_generators"] = std::move(generators);
  Array outputs;
  for (const auto &registration : manifest.trackedOutputs()) {
    if (std::ranges::find(registration.targets, target.name) ==
        registration.targets.end())
      continue;
    Object output{
        {"name", registration.name},
        {"producer", registration.module + "." + registration.function},
        {"files", jsonStrings(registration.files)}};
    if (registration.declarationGenerator)
      output["declaration_generator"] = *registration.declarationGenerator;
    if (!registration.sourceModules.empty()) {
      output["source_modules"] = jsonStrings(registration.sourceModules);
      output["marker"] =
          registration.markerModule + ":" + registration.markerName;
    }
    outputs.push_back(std::move(output));
  }
  if (!outputs.empty())
    plan["outputs"] = std::move(outputs);
  std::string text;
  llvm::raw_string_ostream output(text);
  output << llvm::json::Value(std::move(plan)) << '\n';
  return text;
}

WorkspaceResolutionResult
resolveProjectWorkspace(const std::filesystem::path &startDirectory,
                        const std::optional<std::string> &requestedPackage,
                        const WorkspaceDependencyPolicy &dependencyPolicy,
                        const std::optional<WorkspaceManifestOverlay> &overlay,
                        ManifestFeaturePolicy manifestFeatures,
                        const ProjectSelection &selection) {
  WorkspaceResolutionResult result;
  const auto load = [&](const std::filesystem::path &path) {
    return loadProjectManifest(path,
                               overlay &&
                                       artifactPathsAlias(path, overlay->path)
                                   ? std::optional<std::string>(overlay->text)
                                   : std::nullopt,
                               manifestFeatures);
  };
  ManifestDiscoveryResult discovery = discoverProjectManifest(startDirectory);
  if (!discovery.succeeded()) {
    result.status = WorkspaceResolutionStatus::DiscoveryFailure;
    result.diagnostics = std::move(discovery.diagnostics);
    return result;
  }

  ManifestLoadResult nearestLoad = load(*discovery.path);
  mergeSources(result.sources, nearestLoad.sources);
  if (!nearestLoad.succeeded()) {
    result.status = WorkspaceResolutionStatus::ManifestFailure;
    result.diagnostics = std::move(nearestLoad.diagnostics);
    return result;
  }
  const std::filesystem::path nearestRoot = nearestLoad.manifest->packageRoot();

  std::filesystem::path workspaceManifest = nearestLoad.manifest->path();
  bool declaredWorkspace = nearestLoad.manifest->workspace().has_value();
  std::filesystem::path parent = nearestRoot.parent_path();
  while (!parent.empty() && parent != parent.parent_path()) {
    const std::filesystem::path candidate = parent / manifestFilename;
    std::error_code error;
    if (std::filesystem::is_regular_file(candidate, error) && !error) {
      ManifestLoadResult candidateLoad = load(candidate);
      if (candidateLoad.succeeded() && candidateLoad.manifest->workspace()) {
        const auto &members = candidateLoad.manifest->workspace()->members;
        if (std::find(members.begin(), members.end(), nearestRoot) !=
            members.end()) {
          workspaceManifest = candidateLoad.manifest->path();
          declaredWorkspace = true;
          break;
        }
      }
    }
    parent = parent.parent_path();
  }

  std::vector<ResolvedProjectPackage> packages;
  std::unordered_map<std::string, std::size_t> packageByRoot;
  const auto addLoadedManifest =
      [&](ManifestLoadResult loaded, ProjectPackageMembership membership,
          const std::optional<std::filesystem::path> &declaredRoot,
          const std::optional<SourceSpan> &declaration,
          std::string_view relationship) -> std::optional<std::size_t> {
    mergeSources(result.sources, loaded.sources);
    if (!loaded.succeeded()) {
      result.diagnostics.insert(result.diagnostics.end(),
                                loaded.diagnostics.begin(),
                                loaded.diagnostics.end());
      return std::nullopt;
    }
    if (declaredRoot && loaded.manifest->packageRoot() != *declaredRoot) {
      Diagnostic diagnostic = workspaceDiagnostic(
          "GTI-B1608", declaration.value_or(manifestSpan(*loaded.manifest)),
          std::string(relationship) + " manifest resolves to package root '" +
              loaded.manifest->packageRoot().string() +
              "', which differs from its declared package directory '" +
              declaredRoot->string() + "'.");
      diagnostic.related.push_back(
          {manifestSpan(*loaded.manifest),
           "The redirected package manifest is located here."});
      diagnostic.hints.push_back(
          "Keep gti.toml within the declared package directory; a manifest "
          "symbolic link cannot redirect package ownership.");
      result.diagnostics.push_back(std::move(diagnostic));
      return std::nullopt;
    }
    const std::string loadedRoot = loaded.manifest->packageRoot().string();
    if (const auto existing = packageByRoot.find(loadedRoot);
        existing != packageByRoot.end()) {
      ResolvedProjectPackage &package = packages[existing->second];
      if (membershipRank(membership) > membershipRank(package.membership)) {
        package.membership = membership;
      }
      return existing->second;
    }
    const std::size_t index = packages.size();
    packageByRoot.emplace(loadedRoot, index);
    packages.push_back(
        {.manifest = std::move(*loaded.manifest), .membership = membership});
    return index;
  };

  ManifestLoadResult workspaceLoad =
      workspaceManifest == nearestLoad.manifest->path()
          ? std::move(nearestLoad)
          : load(workspaceManifest);
  const std::optional<std::size_t> rootIndex = addLoadedManifest(
      std::move(workspaceLoad), ProjectPackageMembership::Root, std::nullopt,
      std::nullopt, "Workspace root");
  if (!rootIndex) {
    result.status = WorkspaceResolutionStatus::ManifestFailure;
    return result;
  }
  const std::filesystem::path workspaceRoot =
      packages[*rootIndex].manifest.packageRoot();

  if (declaredWorkspace) {
    // Loading a member appends to `packages` and may reallocate it. Retain an
    // owned manifest value so member iteration never refers into that vector.
    const ProjectWorkspaceManifest workspace =
        *packages[*rootIndex].manifest.workspace();
    for (std::size_t index = 0; index < workspace.members.size(); ++index) {
      const std::filesystem::path &memberRoot = workspace.members[index];
      if (!addLoadedManifest(load(memberRoot / manifestFilename),
                             ProjectPackageMembership::Member, memberRoot,
                             workspace.memberDeclarations[index],
                             "Workspace member")) {
        result.status = WorkspaceResolutionStatus::ManifestFailure;
        return result;
      }
    }
  }

  std::optional<std::size_t> selectedIndex;
  if (requestedPackage) {
    std::string available;
    for (std::size_t index = 0; index < packages.size(); ++index) {
      const auto &package = packages[index];
      if (package.manifest.package().name == *requestedPackage) {
        selectedIndex = index;
        break;
      }
      if (!available.empty())
        available += ", ";
      available += package.manifest.package().name;
    }
    if (!selectedIndex) {
      Diagnostic diagnostic = workspaceDiagnostic(
          "GTI-B1607", manifestSpan(packages[*rootIndex].manifest),
          "Unknown workspace package '" + *requestedPackage + "'.");
      diagnostic.hints.push_back("Available packages: " + available + ".");
      result.diagnostics.push_back(std::move(diagnostic));
      result.status = WorkspaceResolutionStatus::SelectionFailure;
      return result;
    }
  } else {
    const auto nearest = packageByRoot.find(nearestRoot.string());
    selectedIndex =
        nearest == packageByRoot.end() ? *rootIndex : nearest->second;
  }

  const std::string selectedIdentity = packages[*selectedIndex].identity();
  const auto &selectedManifest = packages[*selectedIndex].manifest;
  ResolvedProjectSelection expanded{.target = selection.target,
                                    .features = selection.features,
                                    .preset = selection.environment,
                                    .metadataOnly = selection.enumerateOnly};
  const auto selectionError = [&](std::string message) {
    result.diagnostics.push_back(workspaceDiagnostic(
        "GTI-B1609", manifestSpan(selectedManifest), std::move(message)));
    result.status = WorkspaceResolutionStatus::SelectionFailure;
  };
  if (selection.environment) {
    if (selection.target) {
      selectionError("An environment preset cannot be combined with an "
                     "explicit target selection.");
      return result;
    }
    const auto *preset =
        selectedManifest.findEnvironment(*selection.environment);
    if (!preset) {
      selectionError("Unknown environment preset '" + *selection.environment +
                     "'.");
      return result;
    }
    expanded.target = preset->target;
    expanded.features.insert(expanded.features.end(), preset->features.begin(),
                             preset->features.end());
  }
  std::ranges::sort(expanded.features);
  expanded.features.erase(
      std::unique(expanded.features.begin(), expanded.features.end()),
      expanded.features.end());
  std::set<std::string> selectedAliases;
  for (const auto &name : expanded.features) {
    const auto *feature = selectedManifest.findFeature(name);
    if (!feature) {
      selectionError("Unknown feature '" + name + "' in package '" +
                     selectedManifest.package().name + "'.");
      return result;
    }
    selectedAliases.insert(feature->dependencies.begin(),
                           feature->dependencies.end());
    expanded.defines.insert(expanded.defines.end(), feature->defines.begin(),
                            feature->defines.end());
  }
  normalizeConfigurationFlags(expanded.defines);
  if (selection.enumerateOnly) {
    result.workspace =
        ProjectWorkspace(workspaceRoot, std::move(packages), selectedIdentity,
                         declaredWorkspace, {}, std::move(expanded));
    result.status = WorkspaceResolutionStatus::Success;
    return result;
  }

  // Pinned git dependencies materialize through the verified store. The lock
  // is loaded once on first use and its parse diagnostics are reported once.
  std::optional<DependencyLockLoadResult> lockLoad;
  bool lockDiagnosticsReported = false;
  std::string gitExecutable;
  // `build` marks a `[build-dependencies]` edge.
  struct RegistryRequest {
    std::size_t parent;
    ProjectDependency dependency;
    bool build = false;
  };
  std::vector<RegistryRequest> registryRequests;
  const auto dependencyLock = [&]() -> const DependencyLockLoadResult & {
    if (!lockLoad) {
      lockLoad = loadDependencyLock(workspaceRoot);
    }
    return *lockLoad;
  };

  // Regular metadata keeps the workspace's required graphs. An explicitly
  // configured build can resolve just its selected artifact and host inputs.
  const bool selectedClosure =
      (expanded.target || !expanded.features.empty()) &&
      (!selectedManifest.features().empty() ||
       !selectedManifest.environments().empty() ||
       std::ranges::any_of(selectedManifest.targets(),
                           [](const auto &target) {
                             return target.environment.has_value() ||
                                    target.policy.has_value();
                           })) &&
      !dependencyPolicy.includeOptionalDependencies;
  const auto activeDependency = [&](std::size_t index,
                                    const ProjectDependency &dependency) {
    return !dependency.optional ||
           dependencyPolicy.includeOptionalDependencies ||
           (index == *selectedIndex &&
            selectedAliases.contains(dependency.alias));
  };
  std::deque<std::size_t> pendingPackages;
  if (selectedClosure) {
    pendingPackages.push_back(*selectedIndex);
  } else {
    for (std::size_t index = 0; index < packages.size(); ++index)
      pendingPackages.push_back(index);
  }
  std::set<std::size_t> expandedPackages;
  while (!pendingPackages.empty()) {
    const std::size_t packageIndex = pendingPackages.front();
    pendingPackages.pop_front();
    if (!expandedPackages.insert(packageIndex).second)
      continue;
    if (packageIndex != *rootIndex &&
        packages[packageIndex].manifest.workspace()) {
      result.diagnostics.push_back(workspaceDiagnostic(
          "GTI-B1600", packages[packageIndex].manifest.workspace()->declaration,
          "Nested workspace declarations are not supported; only the root "
          "gti.toml may declare [workspace]."));
      continue;
    }

    for (const bool build : {false, true}) {
      std::set<std::string> dependencyRoots;
      const std::vector<ProjectDependency> dependencies =
          build ? packages[packageIndex].manifest.buildDependencies()
                : packages[packageIndex].manifest.dependencies();
      for (const ProjectDependency &dependency : dependencies) {
        if (!activeDependency(packageIndex, dependency))
          continue;
        if (dependency.registry) {
          registryRequests.push_back({packageIndex, dependency, build});
          continue;
        }
        std::filesystem::path targetRoot = dependency.packageRoot;
        if (dependency.optional && !dependency.git) {
          std::error_code error;
          targetRoot = std::filesystem::canonical(targetRoot, error);
          if (error || !std::filesystem::is_regular_file(
                           targetRoot / manifestFilename, error)) {
            result.diagnostics.push_back(workspaceDiagnostic(
                "GTI-B1103", dependency.pathDeclaration,
                "Selected optional dependency '" + dependency.alias +
                    "' does not contain a regular gti.toml at '" +
                    dependency.packageRoot.string() + "'."));
            continue;
          }
        }
        std::optional<GitSourceKey> gitSource;
        std::string gitChecksum;
        const LockedGitPackage *locked = nullptr;
        if (dependency.git) {
          const GitSourceKey key{.url = dependency.git->url,
                                 .revision = dependency.git->revision};
          if (!dependencyRoots.insert("git+" + key.url + "#" + key.revision)
                   .second) {
            result.diagnostics.push_back(workspaceDiagnostic(
                "GTI-B1602", dependency.pathDeclaration,
                "Dependency alias '" + dependency.alias +
                    "' resolves to a package already declared by this "
                    "package."));
            continue;
          }

          if (dependencyPolicy.requireLock) {
            const DependencyLockLoadResult &lock = dependencyLock();
            if (lock.status == DependencyLockLoadStatus::Missing) {
              Diagnostic diagnostic = workspaceDiagnostic(
                  "GTI-B1701", dependency.pathDeclaration,
                  "Git dependency '" + dependency.alias +
                      "' is declared, but the workspace has no gti.lock.");
              diagnostic.hints.push_back(
                  "Run `gti fetch` to acquire pinned git dependencies and "
                  "write gti.lock.");
              result.diagnostics.push_back(std::move(diagnostic));
              continue;
            }
            if (!lock.succeeded()) {
              if (!lockDiagnosticsReported) {
                result.diagnostics.insert(result.diagnostics.end(),
                                          lock.diagnostics.begin(),
                                          lock.diagnostics.end());
                lockDiagnosticsReported = true;
              }
              continue;
            }
            locked = lock.lock.find(key);
            if (locked == nullptr) {
              Diagnostic diagnostic = workspaceDiagnostic(
                  "GTI-B1701", dependency.pathDeclaration,
                  "gti.lock does not record git dependency '" +
                      dependency.alias + "' at " + key.url + "#" +
                      key.revision + ".");
              diagnostic.hints.push_back(
                  "The manifest changed after the last `gti fetch`; run it "
                  "again to update gti.lock.");
              result.diagnostics.push_back(std::move(diagnostic));
              continue;
            }
          }

          const std::filesystem::path checkout =
              gitCheckoutPath(workspaceRoot, key);
          std::string checksum;
          std::error_code checkoutError;
          if (!dependencyPolicy.requireLock) {
            // Fetch mode re-derives truth from the immutable object database
            // even for materialized checkouts, so a locally modified tree can
            // never launder its content into a freshly written lock.
            if (gitExecutable.empty()) {
              gitExecutable = discoverGitExecutable();
            }
            const GitFetchResult fetched =
                fetchGitSource(workspaceRoot, key, gitExecutable,
                               !dependencyPolicy.allowAcquisition);
            if (!fetched.succeeded()) {
              result.diagnostics.push_back(workspaceDiagnostic(
                  "GTI-B1705", dependency.pathDeclaration,
                  "Cannot acquire git dependency '" + dependency.alias +
                      "' from " + key.url + ": " + fetched.detail + "."));
              continue;
            }
            checksum = fetched.checksum;
          } else if (std::filesystem::is_directory(checkout, checkoutError) &&
                     !checkoutError) {
            std::string checksumError;
            const std::optional<std::string> verified =
                checkoutChecksum(checkout, checksumError);
            if (!verified) {
              result.diagnostics.push_back(workspaceDiagnostic(
                  "GTI-B1704", dependency.pathDeclaration,
                  "Cannot verify the stored checkout for git dependency '" +
                      dependency.alias + "': " + checksumError + "."));
              continue;
            }
            checksum = *verified;
          } else if (!dependencyPolicy.allowAcquisition) {
            Diagnostic diagnostic = workspaceDiagnostic(
                "GTI-B1703", dependency.pathDeclaration,
                "Git dependency '" + dependency.alias + "' at " + key.url +
                    "#" + key.revision +
                    " is not materialized, and this command does not acquire "
                    "dependencies.");
            diagnostic.hints.push_back(
                "Run `gti fetch` first, or rerun without --offline/--locked.");
            result.diagnostics.push_back(std::move(diagnostic));
            continue;
          } else {
            if (gitExecutable.empty()) {
              gitExecutable = discoverGitExecutable();
            }
            const GitFetchResult fetched =
                fetchGitSource(workspaceRoot, key, gitExecutable);
            if (!fetched.succeeded()) {
              result.diagnostics.push_back(workspaceDiagnostic(
                  "GTI-B1705", dependency.pathDeclaration,
                  "Cannot acquire git dependency '" + dependency.alias +
                      "' from " + key.url + ": " + fetched.detail + "."));
              continue;
            }
            checksum = fetched.checksum;
          }

          if (locked != nullptr && checksum != locked->checksum) {
            Diagnostic diagnostic = workspaceDiagnostic(
                "GTI-B1704", dependency.pathDeclaration,
                "Git dependency '" + dependency.alias +
                    "' does not match its gti.lock checksum; refusing to load "
                    "unverified source.");
            diagnostic.hints.push_back(
                "Delete build/gti/deps and run `gti fetch` to re-acquire, or "
                "investigate how the stored tree changed.");
            result.diagnostics.push_back(std::move(diagnostic));
            continue;
          }
          targetRoot = checkout;
          gitSource = key;
          gitChecksum = checksum;
        } else if (!dependencyRoots.insert(targetRoot.string()).second) {
          result.diagnostics.push_back(workspaceDiagnostic(
              "GTI-B1602", dependency.pathDeclaration,
              "Dependency alias '" + dependency.alias +
                  "' resolves to a package already declared by this package."));
          continue;
        }

        // A fetched package's own path dependencies must stay inside its
        // verified checkout; escaping the store would load unlocked source.
        if (!dependency.git && packages[packageIndex].gitSource &&
            !pathIsWithin(packages[packageIndex].manifest.packageRoot(),
                          targetRoot)) {
          Diagnostic diagnostic = workspaceDiagnostic(
              "GTI-B1707", dependency.pathDeclaration,
              "Path dependency '" + dependency.alias +
                  "' of a git-sourced package escapes its own checkout.");
          diagnostic.hints.push_back(
              "A fetched package may only use path dependencies contained in "
              "its repository; declare external packages as git dependencies "
              "with pinned revisions.");
          result.diagnostics.push_back(std::move(diagnostic));
          continue;
        }

        std::optional<std::size_t> dependencyIndex;
        if (const auto existing = packageByRoot.find(targetRoot.string());
            existing != packageByRoot.end()) {
          dependencyIndex = existing->second;
        } else {
          dependencyIndex = addLoadedManifest(
              load(targetRoot / manifestFilename),
              ProjectPackageMembership::Dependency, targetRoot,
              dependency.pathDeclaration,
              dependency.git ? "Git dependency" : "Path dependency");
        }
        if (!dependencyIndex) {
          continue;
        }
        pendingPackages.push_back(*dependencyIndex);
        const ProjectManifest &target = packages[*dependencyIndex].manifest;
        if (locked != nullptr &&
            (target.package().name != locked->name ||
             target.package().version != locked->version)) {
          Diagnostic diagnostic = workspaceDiagnostic(
              "GTI-B1704", dependency.pathDeclaration,
              "Git dependency '" + dependency.alias + "' resolves to package " +
                  target.package().name + "@" + target.package().version +
                  ", but gti.lock records " + locked->name + "@" +
                  locked->version + ".");
          diagnostic.hints.push_back(
              "Run `gti fetch` to update gti.lock for the pinned revision's "
              "actual package identity.");
          result.diagnostics.push_back(std::move(diagnostic));
          continue;
        }
        if (gitSource) {
          packages[*dependencyIndex].gitSource = std::move(gitSource);
          packages[*dependencyIndex].gitChecksum = std::move(gitChecksum);
        }
        std::error_code error;
        if (!std::filesystem::is_directory(target.package().sourceRoot,
                                           error) ||
            error) {
          result.diagnostics.push_back(workspaceDiagnostic(
              "GTI-B1601", dependency.pathDeclaration,
              "Dependency package '" + target.package().name +
                  "' has no existing source root at '" +
                  target.package().sourceRoot.string() + "'."));
        }
        (build ? packages[packageIndex].buildDependencies
               : packages[packageIndex].dependencies)
            .push_back({.alias = dependency.alias,
                        .targetIdentity = packages[*dependencyIndex].identity(),
                        .targetRoot = targetRoot,
                        .declaration = dependency.pathDeclaration});
      }
    }
  }

  auto preferred = dependencyPolicy.preferLatestRegistryPackage;
  if (!dependencyPolicy.fetchDependency.empty() && result.diagnostics.empty()) {
    for (const auto &request : registryRequests) {
      const auto &dep = request.dependency;
      if (packages[request.parent].manifest.packageRoot() == nearestRoot &&
          dep.alias == dependencyPolicy.fetchDependency) {
        preferred =
            RegistryPackageKey{dep.registry->registry, dep.registry->package};
        break;
      }
    }
    if (!preferred) {
      result.diagnostics.push_back(
          workspaceDiagnostic("GTI-B1710", {},
                              "No direct registry dependency named '" +
                                  dependencyPolicy.fetchDependency + "'."));
    }
  }
  if (!registryRequests.empty() && result.diagnostics.empty()) {
    const auto &loadedLock = dependencyLock();
    if (loadedLock.status != DependencyLockLoadStatus::Missing &&
        !loadedLock.succeeded()) {
      result.diagnostics.insert(result.diagnostics.end(),
                                loadedLock.diagnostics.begin(),
                                loadedLock.diagnostics.end());
    } else {
      try {
        std::vector<RegistryDependency> roots;
        for (const auto &[parent, dependency, build] : registryRequests) {
          const auto &source = *dependency.registry;
          roots.push_back({dependency.alias,
                           {source.registry, source.package},
                           source.requirement});
        }
        auto registries = configuredRegistries();
        std::vector<std::string> reservedNames;
        for (const auto &package : packages) {
          reservedNames.push_back(package.manifest.package().name);
        }
        const auto selection = resolveRegistryPackages(
            roots, loadedLock.lock, *registries, dependencyPolicy.requireLock,
            !dependencyPolicy.acquireRegistry, preferred, reservedNames,
            dependencyPolicy.includeOptionalDependencies);
        std::map<RegistryPackageKey, std::size_t> selectedIndices;
        for (const auto &[key, chosen] : selection) {
          const auto *pinned =
              loadedLock.lock.findRegistry(key.registry, key.package);
          if (pinned && pinned->version != chosen.metadata.version) {
            // An explicitly resolved upgrade is a different immutable version,
            // not a mutation of the previously locked archive.
            pinned = nullptr;
          }
          auto source = materializeRegistryPackage(
              chosen, *registries,
              {.allowAcquisition = dependencyPolicy.acquireRegistry,
               .allowMaterialization = dependencyPolicy.materializeRegistry},
              pinned);
          source.tags = chosen.tags;
          for (const auto &dependency : chosen.metadata.dependencies) {
            if (const auto found = selection.find(dependency.key);
                found != selection.end()) {
              source.dependencies.push_back(dependency.key.identity() + "@" +
                                            found->second.metadata.version);
            } else if (const auto *pin = loadedLock.lock.findRegistry(
                           dependency.key.registry, dependency.key.package)) {
              source.dependencies.push_back(dependency.key.identity() + "@" +
                                            pin->version);
            }
          }
          std::sort(source.dependencies.begin(), source.dependencies.end());
          const auto directory = registryPackageSource(source);
          const auto index = addLoadedManifest(
              loadProjectManifest(directory / manifestFilename),
              ProjectPackageMembership::Dependency, directory,
              roots.empty()
                  ? std::nullopt
                  : std::optional<SourceSpan>(
                        registryRequests.front().dependency.pathDeclaration),
              "Registry dependency");
          if (!index) {
            continue;
          }
          packages[*index].registrySource = std::move(source);
          selectedIndices.emplace(key, *index);
          for (const auto &dep : packages[*index].manifest.buildDependencies())
            registryRequests.push_back({*index, dep, true});
          for (const auto &dep : packages[*index].manifest.dependencies()) {
            if (activeDependency(*index, dep))
              registryRequests.push_back({*index, dep});
          }
        }
        for (const auto &[parent, dependency, build] : registryRequests) {
          const auto &source = *dependency.registry;
          const auto found =
              selectedIndices.find({source.registry, source.package});
          if (found == selectedIndices.end()) {
            continue;
          }
          const auto &target = packages[found->second];
          auto &edges = build ? packages[parent].buildDependencies
                              : packages[parent].dependencies;
          if (std::any_of(edges.begin(), edges.end(), [&](const auto &edge) {
                return edge.targetIdentity == target.identity();
              })) {
            result.diagnostics.push_back(workspaceDiagnostic(
                "GTI-B1602", dependency.pathDeclaration,
                "Dependency aliases resolve to the same registry package; "
                "declare it once per package."));
          } else {
            edges.push_back({dependency.alias, target.identity(),
                             target.manifest.packageRoot(),
                             dependency.pathDeclaration});
          }
        }
      } catch (const RegistryError &error) {
        auto span = registryRequests.front().dependency.pathDeclaration;
        if (error.package) {
          for (const auto &request : registryRequests) {
            const auto &source = *request.dependency.registry;
            if (source.registry == error.package->registry &&
                source.package == error.package->package) {
              span = request.dependency.pathDeclaration;
              break;
            }
          }
        }
        auto diagnostic =
            workspaceDiagnostic(error.code, std::move(span), error.what());
        if (!error.hint.empty()) {
          diagnostic.hints.push_back(error.hint);
        } else if (error.code == "GTI-B1713") {
          diagnostic.hints.push_back(
              "Use `gti registry login <registry>` on macOS or set the "
              "configured token-env variable to a package-read "
              "token (GTI_REGISTRY_TOKEN for the default official "
              "registry); anonymous reads depend on server policy.");
        } else {
          diagnostic.hints.push_back(
              "Use `gti fetch` to resolve/acquire declared packages; "
              "ordinary registry builds and editor analysis are offline "
              "and read-only.");
        }
        result.diagnostics.push_back(std::move(diagnostic));
      } catch (const std::filesystem::filesystem_error &) {
        result.diagnostics.push_back(workspaceDiagnostic(
            "GTI-B1722", registryRequests.front().dependency.pathDeclaration,
            "Cannot safely access the registry package cache."));
      }
    }
  }

  std::unordered_map<std::string, std::size_t> packageByName;
  for (std::size_t index = 0; index < packages.size(); ++index) {
    const std::string &name = packages[index].manifest.package().name;
    const auto [found, inserted] =
        packageByName.emplace(portableProjectNameKey(name), index);
    if (!inserted && packages[found->second].manifest.packageRoot() !=
                         packages[index].manifest.packageRoot()) {
      Diagnostic diagnostic = workspaceDiagnostic(
          "GTI-B1604", manifestSpan(packages[index].manifest),
          "Package name '" + name +
              "' collides with another package under portable "
              "case-insensitive identity.");
      diagnostic.related.push_back(
          {manifestSpan(packages[found->second].manifest),
           "The first package with this name is declared here."});
      diagnostic.hints.push_back(
          "Workspace package names must be unique so selection and import "
          "identity remain deterministic.");
      result.diagnostics.push_back(std::move(diagnostic));
    }
  }

  if (!result.diagnostics.empty()) {
    result.status = WorkspaceResolutionStatus::GraphFailure;
    return result;
  }

  std::unordered_map<std::string, std::size_t> packageByIdentity;
  for (std::size_t index = 0; index < packages.size(); ++index) {
    packageByIdentity.emplace(packages[index].identity(), index);
  }
  std::vector<int> colors(packages.size(), 0);
  std::vector<std::size_t> stack;
  std::function<void(std::size_t)> visit = [&](std::size_t index) {
    colors[index] = 1;
    stack.push_back(index);
    // A build program's imports join the cycle check: a package cannot be
    // needed to build itself.
    std::vector<ResolvedProjectDependency> edges = packages[index].dependencies;
    edges.insert(edges.end(), packages[index].buildDependencies.begin(),
                 packages[index].buildDependencies.end());
    for (const ResolvedProjectDependency &dependency : edges) {
      const auto target = packageByIdentity.find(dependency.targetIdentity);
      if (target == packageByIdentity.end()) {
        continue;
      }
      if (colors[target->second] == 0) {
        visit(target->second);
      } else if (colors[target->second] == 1) {
        Diagnostic diagnostic = workspaceDiagnostic(
            "GTI-B1603", dependency.declaration,
            "Package dependency cycle closes at '" +
                packages[target->second].manifest.package().name + "'.");
        const auto cycleStart =
            std::find(stack.begin(), stack.end(), target->second);
        for (auto current = cycleStart; current != stack.end(); ++current) {
          diagnostic.related.push_back(
              {manifestSpan(packages[*current].manifest),
               "Package '" + packages[*current].manifest.package().name +
                   "' participates in this cycle."});
        }
        result.diagnostics.push_back(std::move(diagnostic));
      }
    }
    stack.pop_back();
    colors[index] = 2;
  };
  for (std::size_t index = 0; index < packages.size(); ++index) {
    if (colors[index] == 0) {
      visit(index);
    }
  }

  if (!result.diagnostics.empty()) {
    result.status = WorkspaceResolutionStatus::GraphFailure;
    return result;
  }

  std::sort(
      packages.begin(), packages.end(),
      [](const ResolvedProjectPackage &left,
         const ResolvedProjectPackage &right) {
        if (left.manifest.package().name != right.manifest.package().name) {
          return left.manifest.package().name < right.manifest.package().name;
        }
        return left.manifest.packageRoot() < right.manifest.packageRoot();
      });
  // Packages no root or member reaches through ordinary edges serve only
  // build programs; keep them out of every program graph.
  std::set<std::string> programPackages;
  {
    std::unordered_map<std::string, const ResolvedProjectPackage *> byIdentity;
    std::vector<const ResolvedProjectPackage *> pending;
    for (const auto &package : packages) {
      byIdentity.emplace(package.identity(), &package);
      if (package.selectable())
        pending.push_back(&package);
    }
    while (!pending.empty()) {
      const auto *package = pending.back();
      pending.pop_back();
      if (!programPackages.insert(package->identity()).second)
        continue;
      for (const auto &edge : package->dependencies)
        if (const auto found = byIdentity.find(edge.targetIdentity);
            found != byIdentity.end())
          pending.push_back(found->second);
    }
  }
  std::vector<ResolvedProjectPackage> buildOnly;
  for (auto iterator = packages.begin(); iterator != packages.end();) {
    if (programPackages.contains(iterator->identity())) {
      ++iterator;
      continue;
    }
    buildOnly.push_back(std::move(*iterator));
    iterator = packages.erase(iterator);
  }
  result.workspace = ProjectWorkspace(
      workspaceRoot, std::move(packages), selectedIdentity, declaredWorkspace,
      std::move(buildOnly), std::move(expanded));
  if (const auto &targetName = result.workspace->selection().target) {
    const auto *target =
        result.workspace->selectedPackage().manifest.findTarget(*targetName);
    if (target && !validateProjectDependencyPolicy(*result.workspace, *target,
                                                   result.diagnostics)) {
      result.workspace.reset();
      result.status = WorkspaceResolutionStatus::GraphFailure;
      return result;
    }
  }
  result.status = WorkspaceResolutionStatus::Success;
  return result;
}

DependencyLock lockFromWorkspace(const ProjectWorkspace &workspace) {
  DependencyLock lock;
  std::vector<const ResolvedProjectPackage *> packages;
  for (const auto *list :
       {&workspace.packages(), &workspace.buildOnlyPackages()})
    for (const auto &package : *list)
      packages.push_back(&package);
  for (const ResolvedProjectPackage *entry : packages) {
    const ResolvedProjectPackage &package = *entry;
    if (package.registrySource) {
      lock.registryPackages.push_back(*package.registrySource);
      continue;
    }
    if (!package.gitSource) {
      continue;
    }
    LockedGitPackage locked{.name = package.manifest.package().name,
                            .version = package.manifest.package().version,
                            .url = package.gitSource->url,
                            .revision = package.gitSource->revision,
                            .checksum = package.gitChecksum,
                            .dependencies = {}};
    for (const ResolvedProjectDependency &dependency : package.dependencies) {
      const std::string &identity = dependency.targetIdentity;
      locked.dependencies.push_back(identity.substr(0, identity.find('@')));
    }
    std::sort(locked.dependencies.begin(), locked.dependencies.end());
    locked.dependencies.erase(
        std::unique(locked.dependencies.begin(), locked.dependencies.end()),
        locked.dependencies.end());
    lock.packages.push_back(std::move(locked));
  }
  std::sort(lock.packages.begin(), lock.packages.end(),
            [](const LockedGitPackage &left, const LockedGitPackage &right) {
              return left.name < right.name;
            });
  return lock;
}

} // namespace lang::driver
