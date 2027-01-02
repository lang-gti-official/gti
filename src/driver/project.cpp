#include "gti/driver/project.h"
#include "../compiler/verified_macro_unit.h"
#include "gti/backend.h"
#include "gti/driver/artifact.h"
#include "gti/driver/compilation.h"
#include "gti/driver/declaration_generation.h"

#include "gti/driver/process.h"
#include "gti/driver/project_facts.h"
#include "gti/format_config.h"
#include "gti/formatter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace lang::driver {
namespace {

Diagnostic projectDiagnostic(std::string code, SourceSpan span,
                             std::string message) {
  return makeDiagnostic(std::move(code), DiagnosticPhase::Driver,
                        std::move(span), std::move(message));
}

std::size_t editDistance(std::string_view left, std::string_view right) {
  std::vector<std::size_t> previous(right.size() + 1);
  std::vector<std::size_t> current(right.size() + 1);
  for (std::size_t index = 0; index <= right.size(); ++index) {
    previous[index] = index;
  }
  for (std::size_t leftIndex = 0; leftIndex < left.size(); ++leftIndex) {
    current[0] = leftIndex + 1;
    for (std::size_t rightIndex = 0; rightIndex < right.size(); ++rightIndex) {
      current[rightIndex + 1] =
          std::min({current[rightIndex] + 1, previous[rightIndex + 1] + 1,
                    previous[rightIndex] +
                        (left[leftIndex] == right[rightIndex] ? 0U : 1U)});
    }
    previous.swap(current);
  }
  return previous.back();
}

template <typename Value, typename Name>
std::optional<std::string_view> nearestName(std::string_view requested,
                                            const std::vector<Value> &values,
                                            Name name) {
  std::optional<std::string_view> nearest;
  std::size_t distance = std::numeric_limits<std::size_t>::max();
  for (const Value &value : values) {
    const std::string_view candidate = name(value);
    const std::size_t candidateDistance = editDistance(requested, candidate);
    if (candidateDistance < distance) {
      nearest = candidate;
      distance = candidateDistance;
    }
  }
  return distance <= 3 ? nearest : std::nullopt;
}

SourceSpan manifestSpan(const ProjectManifest &manifest) {
  if (!manifest.targets().empty()) {
    return manifest.targets().front().declaration;
  }
  return {manifest.path().string(), 0, 1, 1};
}

std::string outputComponent(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (const char character : value) {
    const bool alphabetic = (character >= 'A' && character <= 'Z') ||
                            (character >= 'a' && character <= 'z');
    const bool digit = character >= '0' && character <= '9';
    result.push_back(alphabetic || digit || character == '_' || character == '-'
                         ? character
                         : '_');
  }
  return result.empty() ? "unknown" : result;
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

template <typename Value>
void append(std::vector<Value> &destination, const std::vector<Value> &source) {
  destination.insert(destination.end(), source.begin(), source.end());
}

bool matches(const ProjectNativePlatform &platform, const TargetInfo &target) {
  return (!platform.os || *platform.os == target.os) &&
         (!platform.vendor || *platform.vendor == target.vendor) &&
         (!platform.arch || *platform.arch == target.arch);
}

template <typename Fragment>
bool validateNativeFragment(const Fragment &fragment, const TargetInfo &target,
                            std::vector<Diagnostic> &diagnostics) {
  bool valid = true;
  const auto spanAt = [&fragment](const std::vector<SourceSpan> &spans,
                                  std::size_t index) {
    return index < spans.size() ? spans[index] : fragment.declaration;
  };
  const auto validatePaths =
      [&](const std::vector<std::filesystem::path> &paths,
          const std::vector<SourceSpan> &spans, bool directory,
          std::string_view kind) {
        for (std::size_t index = 0; index < paths.size(); ++index) {
          std::error_code error;
          const bool exists = std::filesystem::exists(paths[index], error);
          const bool rightKind =
              !error && exists &&
              (directory
                   ? std::filesystem::is_directory(paths[index], error)
                   : std::filesystem::is_regular_file(paths[index], error));
          if (error || !rightKind) {
            diagnostics.push_back(projectDiagnostic(
                "GTI-B1103", spanAt(spans, index),
                "Selected native " + std::string(kind) +
                    " does not name an existing " +
                    (directory ? "directory: " : "regular file: ") +
                    paths[index].string() + "."));
            valid = false;
          }
        }
      };

  validatePaths(fragment.inputs.includeDirectories,
                fragment.includeDirectoryDeclarations, true, "directory");
  validatePaths(fragment.inputs.cSources, fragment.cSourceDeclarations, false,
                "C source");
  validatePaths(fragment.inputs.cppSources, fragment.cppSourceDeclarations,
                false, "C++ source");
  if (target.os != "macos") {
    for (std::size_t index = 0; index < fragment.inputs.cppSources.size();
         ++index) {
      if (fragment.inputs.cppSources[index].extension() == ".mm") {
        diagnostics.push_back(projectDiagnostic(
            "GTI-B1401", spanAt(fragment.cppSourceDeclarations, index),
            "Objective-C++ '.mm' sources require a target whose os is 'macos'; "
            "selected os is '" +
                target.os + "'."));
        valid = false;
      }
    }
  }
  validatePaths(fragment.inputs.libraryDirectories,
                fragment.libraryDirectoryDeclarations, true, "directory");
  validatePaths(fragment.inputs.libraryFiles, fragment.libraryFileDeclarations,
                false, "link file");
  if (target.os != "macos" && !fragment.inputs.frameworks.empty()) {
    diagnostics.push_back(projectDiagnostic(
        "GTI-B1400", spanAt(fragment.frameworkDeclarations, 0),
        "Native frameworks require a target whose os is 'macos'; selected os "
        "is '" +
            target.os + "'."));
    valid = false;
  }
  return valid;
}

bool validateNativeSettings(const ProjectNativeSettings &settings,
                            const TargetInfo &target,
                            std::vector<Diagnostic> &diagnostics) {
  bool valid = validateNativeFragment(settings, target, diagnostics);
  for (const ProjectNativePlatform &platform : settings.platforms) {
    if (matches(platform, target)) {
      valid = validateNativeFragment(platform, target, diagnostics) && valid;
    }
  }
  return valid;
}

void appendOrderedLinkOperands(NativeInputs &destination,
                               const NativeInputs &source) {
  // A manifest fragment has a fixed category order; TOML key order does not
  // interleave categories. More-specific fragments are ordered by the caller.
  for (const std::filesystem::path &file : source.libraryFiles) {
    destination.orderedLinkOperands.push_back(
        {NativeLinkOperandKind::File, file.string()});
  }
  for (const std::string &library : source.libraries) {
    destination.orderedLinkOperands.push_back(
        {NativeLinkOperandKind::Library, library});
  }
  for (const std::string &framework : source.frameworks) {
    destination.orderedLinkOperands.push_back(
        {NativeLinkOperandKind::Framework, framework});
  }
}

void appendSearchPathsAndLinkOperands(NativeInputs &destination,
                                      const ProjectNativeSettings &settings,
                                      const TargetInfo &target) {
  for (const ProjectNativePlatform &platform : settings.platforms) {
    if (!matches(platform, target)) {
      continue;
    }
    append(destination.includeDirectories, platform.inputs.includeDirectories);
    append(destination.cSources, platform.inputs.cSources);
    append(destination.cppSources, platform.inputs.cppSources);
    append(destination.libraryDirectories, platform.inputs.libraryDirectories);
    append(destination.libraryFiles, platform.inputs.libraryFiles);
    append(destination.libraries, platform.inputs.libraries);
    append(destination.frameworks, platform.inputs.frameworks);
    appendOrderedLinkOperands(destination, platform.inputs);
  }
  append(destination.includeDirectories, settings.inputs.includeDirectories);
  append(destination.cSources, settings.inputs.cSources);
  append(destination.cppSources, settings.inputs.cppSources);
  append(destination.libraryDirectories, settings.inputs.libraryDirectories);
  append(destination.libraryFiles, settings.inputs.libraryFiles);
  append(destination.libraries, settings.inputs.libraries);
  append(destination.frameworks, settings.inputs.frameworks);
  appendOrderedLinkOperands(destination, settings.inputs);
}

void appendNativeArguments(NativeInputs &destination,
                           const NativeInputs &source) {
  append(destination.compilerArguments, source.compilerArguments);
  append(destination.cCompilerArguments, source.cCompilerArguments);
  append(destination.linkerArguments, source.linkerArguments);
  append(destination.trailingArguments, source.trailingArguments);
}

void appendArguments(NativeInputs &destination,
                     const ProjectNativeSettings &settings,
                     const TargetInfo &target) {
  appendNativeArguments(destination, settings.inputs);
  for (const ProjectNativePlatform &platform : settings.platforms) {
    if (matches(platform, target)) {
      appendNativeArguments(destination, platform.inputs);
    }
  }
}

std::optional<NativeInputs> resolveNativeInputs(
    const ProjectManifest &manifest, const ProjectTarget &selectedTarget,
    const ProjectProfile &selectedProfile, const TargetInfo &target,
    std::vector<Diagnostic> &diagnostics) {
  const bool validPackage =
      validateNativeSettings(manifest.package().native, target, diagnostics);
  const bool validProfile =
      validateNativeSettings(selectedProfile.native, target, diagnostics);
  const bool validTarget =
      validateNativeSettings(selectedTarget.native, target, diagnostics);
  if (!validPackage || !validProfile || !validTarget) {
    return std::nullopt;
  }

  NativeInputs inputs;
  // Search order is most-specific first so a target-local header or library
  // directory can shadow a broader profile or package directory.
  appendSearchPathsAndLinkOperands(inputs, selectedTarget.native, target);
  appendSearchPathsAndLinkOperands(inputs, selectedProfile.native, target);
  appendSearchPathsAndLinkOperands(inputs, manifest.package().native, target);

  // Compiler/linker arguments are least-specific first.
  // Higher-priority scopes therefore retain conventional last-argument-wins
  // behavior. Link operands use the opposite order above so a more-specific
  // library may depend on symbols supplied by a broader package library.
  appendArguments(inputs, manifest.package().native, target);
  appendArguments(inputs, selectedProfile.native, target);
  appendArguments(inputs, selectedTarget.native, target);
  inputs.cStandard = CStandard::C17;
  if (manifest.package().native.inputs.cStandard) {
    inputs.cStandard = manifest.package().native.inputs.cStandard;
  }
  if (selectedProfile.native.inputs.cStandard) {
    inputs.cStandard = selectedProfile.native.inputs.cStandard;
  }
  if (selectedTarget.native.inputs.cStandard) {
    inputs.cStandard = selectedTarget.native.inputs.cStandard;
  }
  return inputs;
}

// The only opaque-argument form a dependency may contribute to its own
// sources: one exact `-D<name>[=<value>]` or `-U<name>` argv element. A
// macro definition cannot introduce undeclared inputs, change compilation
// modes, or alter driver-owned policy, and values stay one exact argument.
bool composableMacroDefinition(std::string_view argument) {
  if (argument.size() < 3 ||
      (!argument.starts_with("-D") && !argument.starts_with("-U"))) {
    return false;
  }
  const std::string_view name = argument.substr(2);
  const std::size_t nameEnd = argument.starts_with("-U")
                                  ? name.size()
                                  : std::min(name.find('='), name.size());
  if (nameEnd == 0) {
    return false;
  }
  for (std::size_t index = 0; index < nameEnd; ++index) {
    const char character = name[index];
    const bool wordCharacter = (character >= 'A' && character <= 'Z') ||
                               (character >= 'a' && character <= 'z') ||
                               (character >= '0' && character <= '9') ||
                               character == '_';
    if (!wordCharacter ||
        (index == 0 && character >= '0' && character <= '9')) {
      return false;
    }
  }
  if (argument.starts_with("-U") && name.find('=') != std::string_view::npos) {
    return false;
  }
  return std::none_of(name.begin(), name.end(), [](const char character) {
    return static_cast<unsigned char>(character) < 0x20U;
  });
}

// Composes the selected package's transitive dependency closure into
// per-package native groups, dependents before dependencies. The trust
// boundary the manifest design reserved: structured, package-contained
// inputs and name-resolved libraries compose; opaque argument vectors do
// not, except the exact macro-definition subset above, and linker/raw
// argument vectors never compose.
std::optional<std::vector<NativeDependencyGroup>> composeDependencyNativeGroups(
    const ProjectWorkspace &workspace, const ResolvedProjectPackage &selected,
    const TargetInfo &target, std::vector<Diagnostic> &diagnostics) {
  std::vector<const ResolvedProjectPackage *> postorder;
  std::set<std::string> visited{selected.identity()};
  const std::function<void(const ResolvedProjectPackage &)> visit =
      [&](const ResolvedProjectPackage &package) {
        for (const ResolvedProjectDependency &dependency :
             package.dependencies) {
          if (!visited.insert(dependency.targetIdentity).second) {
            continue;
          }
          const ResolvedProjectPackage *targetPackage =
              workspace.findPackage(dependency.targetIdentity);
          if (targetPackage == nullptr) {
            continue;
          }
          visit(*targetPackage);
          postorder.push_back(targetPackage);
        }
      };
  visit(selected);

  std::vector<NativeDependencyGroup> groups;
  bool valid = true;
  const auto reject = [&](const SourceSpan &span, std::string message,
                          std::string hint) {
    Diagnostic diagnostic =
        projectDiagnostic("GTI-B1606", span, std::move(message));
    diagnostic.hints.push_back(std::move(hint));
    diagnostics.push_back(std::move(diagnostic));
    valid = false;
  };
  // Reverse postorder is a topological dependents-before-dependencies order
  // over dependent -> dependency edges.
  for (auto package = postorder.rbegin(); package != postorder.rend();
       ++package) {
    const ProjectNativeSettings &settings =
        (*package)->manifest.package().native;
    NativeInputs scratch;
    appendSearchPathsAndLinkOperands(scratch, settings, target);
    appendArguments(scratch, settings, target);
    const bool declaresAnything =
        !scratch.includeDirectories.empty() || !scratch.cSources.empty() ||
        !scratch.cppSources.empty() || !scratch.libraryDirectories.empty() ||
        !scratch.orderedLinkOperands.empty() ||
        !scratch.compilerArguments.empty() ||
        !scratch.cCompilerArguments.empty() ||
        !scratch.linkerArguments.empty() || !scratch.trailingArguments.empty();
    if (!declaresAnything && !(*package)->manifest.package().buildScript) {
      continue;
    }
    const std::string identity = (*package)->identity();
    if (!validateNativeSettings(settings, target, diagnostics)) {
      valid = false;
      continue;
    }
    if (!scratch.linkerArguments.empty() ||
        !scratch.trailingArguments.empty()) {
      reject(settings.declaration,
             "Dependency package '" + identity +
                 "' declares native linker or raw argument vectors, which "
                 "cannot be composed across package boundaries.",
             "Linker and raw arguments are global to the final link; declare "
             "them in the selected application package instead.");
      continue;
    }
    bool argumentsComposable = true;
    const auto requireMacros = [&](const std::vector<std::string> &arguments,
                                   std::string_view field) {
      for (const std::string &argument : arguments) {
        if (!composableMacroDefinition(argument)) {
          reject(settings.declaration,
                 "Dependency package '" + identity + "' declares " +
                     std::string(field) + " argument '" + argument +
                     "', which cannot be composed across package boundaries.",
                 "Only exact -D<name>[=<value>] and -U<name> macro "
                 "definitions compose from a dependency; other compiler "
                 "arguments belong to the selected application package.");
          argumentsComposable = false;
        }
      }
    };
    requireMacros(scratch.cCompilerArguments, "a C compiler");
    requireMacros(scratch.compilerArguments, "a compiler");
    if (!argumentsComposable) {
      continue;
    }

    NativeDependencyGroup group{
        .packageIdentity = identity,
        .includeDirectories = std::move(scratch.includeDirectories),
        .cMacroDefinitions = std::move(scratch.cCompilerArguments),
        .cppMacroDefinitions = std::move(scratch.compilerArguments),
        .cSources = std::move(scratch.cSources),
        .cStandard = settings.inputs.cStandard.value_or(CStandard::C17),
        .cppSources = std::move(scratch.cppSources),
        .libraryDirectories = std::move(scratch.libraryDirectories),
        .linkOperands = std::move(scratch.orderedLinkOperands)};
    groups.push_back(std::move(group));
  }
  if (!valid) {
    return std::nullopt;
  }
  return groups;
}

// What a package's build program may import. The packages are compiled from
// source for the build host and linked into that program alone, so for now
// none may need native code, generated bindings or a build program of its
// own: nothing would build those for the host.
std::optional<std::vector<PackageSourceRoot>> buildProgramSources(
    const ProjectWorkspace &workspace, const ResolvedProjectPackage &package,
    const ProjectBuildScript &script, std::vector<Diagnostic> &diagnostics) {
  if (package.buildDependencies.empty())
    return script.source ? workspace.buildProgramSourceRoots(package)
                         : std::vector<PackageSourceRoot>{};
  const SourceSpan declared = package.buildDependencies.front().declaration;
  if (!script.source) {
    diagnostics.push_back(projectDiagnostic(
        "GTI-B2006", declared,
        "Package '" + package.identity() +
            "' declares [build-dependencies], but its build script is a "
            "command; only a GTI build program (`source`) can import them."));
    return std::nullopt;
  }
  bool valid = true;
  for (const ResolvedProjectPackage *dependency :
       workspace.buildDependencyClosure(package)) {
    const auto &manifest = dependency->manifest;
    const auto &native = manifest.package().native;
    const auto &inputs = native.inputs;
    std::string_view reason;
    if (manifest.package().buildScript)
      reason = "has a build script of its own";
    else if (!manifest.bindgen().empty())
      reason = "generates C bindings";
    else if (!inputs.cSources.empty() || !inputs.cppSources.empty() ||
             !inputs.libraryFiles.empty() || !inputs.libraries.empty() ||
             !inputs.frameworks.empty() ||
             !inputs.orderedLinkOperands.empty() || !native.platforms.empty())
      reason = "contributes native code";
    if (reason.empty())
      continue;
    Diagnostic diagnostic = projectDiagnostic(
        "GTI-B2006", declared,
        "Build dependency package '" + dependency->identity() + "' " +
            std::string(reason) + ", which a build program cannot use yet.");
    diagnostic.hints.push_back(
        "A build dependency and the packages it depends on must be plain GTI "
        "source; move the code the build program needs into such a package.");
    diagnostics.push_back(std::move(diagnostic));
    valid = false;
  }
  if (!valid)
    return std::nullopt;
  return workspace.buildProgramSourceRoots(package);
}

std::optional<std::vector<BuildScriptPlan>>
composeBuildScriptPlans(const ProjectWorkspace &workspace,
                        const ResolvedProjectPackage &selected,
                        const TargetInfo &target, std::string_view profile,
                        std::vector<Diagnostic> &diagnostics) {
  std::vector<const ResolvedProjectPackage *> ordered;
  std::set<std::string> visited;
  const std::function<void(const ResolvedProjectPackage &)> visit =
      [&](const ResolvedProjectPackage &package) {
        if (!visited.insert(package.identity()).second) {
          return;
        }
        for (const ResolvedProjectDependency &dependency :
             package.dependencies) {
          if (const ResolvedProjectPackage *targetPackage =
                  workspace.findPackage(dependency.targetIdentity)) {
            visit(*targetPackage);
          }
        }
        ordered.push_back(&package);
      };
  visit(selected);

  const std::vector<std::string> &allowed =
      selected.manifest.build().allowedBuildScripts;
  std::set<std::string> delegated;
  std::map<std::string, std::string> reviewAliases;
  const auto &approvals =
      selected.manifest.build().transitiveBuildScriptApprovals;
  if (std::any_of(ordered.begin(), ordered.end(), [&](const auto *package) {
        return package != &selected && package->manifest.package().buildScript;
      })) {
    for (const auto &dependency : selected.dependencies) {
      const auto request = lockedBuildScriptRequest(workspace, dependency);
      if (!request)
        continue;
      if (std::any_of(
              approvals.begin(), approvals.end(), [&](const auto &approval) {
                return buildScriptApprovalCovers(approval, request->approval);
              })) {
        delegated.insert(request->scriptPackages.begin(),
                         request->scriptPackages.end());
      } else {
        for (const auto &script : request->scriptPackages)
          reviewAliases.try_emplace(script, dependency.alias);
      }
    }
  }
  std::vector<BuildScriptPlan> plans;
  bool valid = true;
  for (const ResolvedProjectPackage *package : ordered) {
    const std::optional<ProjectBuildScript> &script =
        package->manifest.package().buildScript;
    if (!script) {
      continue;
    }
    const bool isSelected = package->identity() == selected.identity();
    if (!isSelected && !delegated.contains(package->identity()) &&
        std::find(allowed.begin(), allowed.end(), package->identity()) ==
            allowed.end()) {
      Diagnostic diagnostic = projectDiagnostic(
          "GTI-B2002", script->declaration,
          "Dependency package '" + package->identity() +
              "' declares a host build script that the selected package has "
              "not approved.");
      diagnostic.hints.push_back(
          "Add '" + package->identity() +
          "' to [build].allow-build-scripts after reviewing the pinned "
          "dependency and its build command.");
      if (const auto review = reviewAliases.find(package->identity());
          review != reviewAliases.end()) {
        const auto declared =
            std::find_if(selected.manifest.dependencies().begin(),
                         selected.manifest.dependencies().end(),
                         [&](const auto &dependency) {
                           return dependency.alias == review->second;
                         });
        if (declared != selected.manifest.dependencies().end() &&
            declared->registry)
          diagnostic.hints.push_back(
              "In a terminal, run `gti fetch` or `gti add " +
              declared->registry->package + " --registry " +
              declared->registry->registry +
              "` to review the currently resolved scripts requested through '" +
              review->second + "'.");
      }
      diagnostics.push_back(std::move(diagnostic));
      valid = false;
      continue;
    }

    auto programSources =
        buildProgramSources(workspace, *package, *script, diagnostics);
    if (!programSources) {
      valid = false;
      continue;
    }
    std::filesystem::path output =
        workspace.root() / "build" / "gti" / "build-scripts" /
        portableProjectNameKey(package->manifest.package().name) /
        package->manifest.package().version / targetTriple(target) /
        std::string(profile);
    plans.push_back({.packageIdentity = package->identity(),
                     .packageRoot = package->manifest.packageRoot(),
                     .command = script->command,
                     .source = script->source,
                     .inputs = script->inputs,
                     .declaredInputs = script->declaredInputs,
                     .outputDirectory = std::move(output),
                     .declaration = script->declaration,
                     .selectedPackage = isSelected,
                     .packageName = package->manifest.package().name,
                     .packageVersion = package->manifest.package().version,
                     .programSources = std::move(*programSources)});
  }
  if (!valid) {
    return std::nullopt;
  }
  return plans;
}

const ProjectProfile *
selectProfile(const ProjectManifest &manifest, std::string_view requested,
              std::vector<Diagnostic> &diagnostics,
              const ProjectBuildOverrides &overrides = {}) {
  const ProjectProfile *profile = manifest.findProfile(requested);
  if (profile != nullptr) {
    if (overrides.backend.value_or(
            profile->backend.value_or(BackendKind::Cpp)) == BackendKind::Llvm &&
        (overrides.cppStandard ||
         overrides.keepCpp.value_or(profile->keepCpp))) {
      diagnostics.push_back(projectDiagnostic(
          "GTI-B1005", profile->declaration,
          "LLVM project builds cannot use C++ backend retention or --std; "
          "select backend 'cpp' or disable keep-cpp and remove --std."));
      return nullptr;
    }
    // An explicit backend wins; otherwise --std and keep-cpp select C++.
    const std::optional<BackendKind> explicitBackend =
        overrides.backend ? overrides.backend : profile->backend;
    const bool selectsCpp =
        explicitBackend ? *explicitBackend == BackendKind::Cpp
                        : overrides.cppStandard.has_value() ||
                              overrides.keepCpp.value_or(profile->keepCpp);
    if (selectsCpp && !cppBackendAvailable()) {
      diagnostics.push_back(projectDiagnostic(
          "GTI-B1005", profile->declaration,
          "Profile '" + profile->name + "' selects the C++ backend: " +
              std::string(cppBackendUnavailableMessage())));
      return nullptr;
    }
    return profile;
  }

  Diagnostic diagnostic = projectDiagnostic("GTI-B1202", manifestSpan(manifest),
                                            "Unknown build profile '" +
                                                std::string(requested) + "'.");
  if (const std::optional<std::string_view> nearest =
          nearestName(requested, manifest.profiles(),
                      [](const ProjectProfile &candidate) -> std::string_view {
                        return candidate.name;
                      })) {
    diagnostic.hints.push_back("Did you mean '" + std::string(*nearest) + "'?");
  }
  diagnostics.push_back(std::move(diagnostic));
  return nullptr;
}

// Finds the `[toolchains.<triple>]` entry configuring `target`. The selected
// package owns the declaration; a workspace member falls back to the
// workspace root package, which is where a workspace-wide cross toolchain
// naturally belongs.
const ProjectToolchain *findDeclaredToolchain(const ProjectWorkspace &workspace,
                                              const ProjectManifest &manifest,
                                              const TargetInfo &target) {
  if (const ProjectToolchain *declared = manifest.findToolchain(target)) {
    return declared;
  }
  for (const ResolvedProjectPackage &package : workspace.packages()) {
    if (package.membership != ProjectPackageMembership::Root) {
      continue;
    }
    return package.manifest.findToolchain(target);
  }
  return nullptr;
}

// Resolves the native toolchain a plan builds with, and fails closed when a
// command that produces a native artifact selected a target that is not the
// build host and no manifest declares how to build for it. Falling back to
// host tools there would silently publish an executable for the wrong
// target, which no later stage can detect.
std::optional<ResolvedProjectToolchain>
resolveBuildToolchain(const ProjectWorkspace &workspace,
                      const ProjectManifest &manifest, const TargetInfo &target,
                      ToolchainSelectionPolicy policy,
                      std::vector<Diagnostic> &diagnostics) {
  ResolvedProjectToolchain resolved;
  const std::string selected = targetTriple(target);
  const std::string host = targetTriple(TargetInfo::host());
  const ProjectToolchain *declared =
      findDeclaredToolchain(workspace, manifest, target);
  if (declared == nullptr) {
    if (selected != host &&
        policy == ToolchainSelectionPolicy::DeclaredForNonHostTarget) {
      Diagnostic diagnostic = projectDiagnostic(
          "GTI-B1904", manifestSpan(manifest),
          "No [toolchains." + selected +
              "] table declares a native toolchain for target '" + selected +
              "'.");
      diagnostic.hints.push_back("Declare [toolchains." + selected +
                                 "] with at least a 'cxx' compiler.");
      diagnostic.hints.push_back(
          "The build host is '" + host +
          "'; host compilers are never reused for another target, because "
          "the published executable would be built for the wrong one.");
      diagnostics.push_back(std::move(diagnostic));
      return std::nullopt;
    }
    return resolved;
  }
  resolved.triple = declared->declaredTriple;
  resolved.cxx = declared->cxx;
  resolved.cc = declared->cc;
  resolved.sysroot = declared->sysroot;
  resolved.declaredSysroot = declared->declaredSysroot;
  resolved.nativeTarget = declared->nativeTarget;
  resolved.declaration = declared->declaration;
  return resolved;
}

// A declared toolchain that names no C compiler cannot build a package with
// C sources: host `cc` discovery would produce host objects for a cross
// link. Only a build that actually compiles C is rejected, so a pure-GTI
// cross build needs no `cc`.
bool checkToolchainCCoverage(const ResolvedProjectToolchain &toolchain,
                             const NativeInputs &inputs,
                             ToolchainSelectionPolicy policy,
                             bool hasCCompilerOverride,
                             std::vector<Diagnostic> &diagnostics) {
  if (policy == ToolchainSelectionPolicy::HostTools || hasCCompilerOverride ||
      !toolchain.declared() || !toolchain.cc.empty()) {
    return true;
  }
  const bool compilesC = !inputs.cSources.empty() ||
                         std::any_of(inputs.dependencyGroups.begin(),
                                     inputs.dependencyGroups.end(),
                                     [](const NativeDependencyGroup &group) {
                                       return !group.cSources.empty();
                                     });
  if (!compilesC) {
    return true;
  }
  Diagnostic diagnostic = projectDiagnostic(
      "GTI-B1905", toolchain.declaration,
      "Toolchain '" + toolchain.triple +
          "' declares no 'cc', but this build compiles native C sources.");
  diagnostic.hints.push_back(
      "Declare cc = \"<c-compiler>\" beside cxx for that target.");
  diagnostics.push_back(std::move(diagnostic));
  return false;
}

ProjectBuildPlan makeBuildPlan(
    const ProjectWorkspace &workspace, const ProjectWorkspace &sourceWorkspace,
    const ProjectManifest &manifest, const ProjectTarget &selectedTarget,
    const ProjectProfile &selectedProfile, const TargetInfo &target,
    NativeInputs nativeInputs, std::vector<BuildScriptPlan> buildScripts,
    const ProjectBuildOverrides &overrides, RuntimeProfile runtimeProfile,
    ResolvedProjectToolchain toolchain,
    const std::vector<CompiledLibraryImport> &sourceSelections,
    bool testBuild) {
  for (BuildScriptPlan &script : buildScripts) {
    script.outputDirectory /= portableProjectNameKey(selectedTarget.name);
  }
  const OptimizationLevel optimization =
      overrides.optimization.value_or(selectedProfile.optimization);
  const CppStandard cppStandard =
      overrides.cppStandard.value_or(selectedProfile.cppStandard);
  const bool keepCpp = overrides.keepCpp.value_or(selectedProfile.keepCpp);
  // An explicit backend wins; otherwise C++-only options keep the C++ backend
  // they configure and every other build uses the target's default.
  const auto compiledImports = normalizeCompiledLibraryImports(
      selectedTarget.compiledImport, selectedTarget.compiledImports);
  const BackendKind backend =
      overrides.backend                  ? *overrides.backend
      : selectedProfile.backend          ? *selectedProfile.backend
      : overrides.cppStandard || keepCpp ? BackendKind::Cpp
      : selectedTarget.kind == ProjectTargetKind::CompiledLibrary ||
              !compiledImports.empty()
          ? BackendKind::Llvm
          : defaultBackend(target);
  const bool debugInfo =
      overrides.debugInfo.value_or(selectedProfile.debugInfo);
  const RawPointerAuditMode rawPointerAudit =
      overrides.rawPointerAudit.value_or(selectedProfile.rawPointerAudit);
  const bool rawPointerAuditLibraryFindings =
      overrides.rawPointerAuditLibraryFindings.value_or(
          selectedProfile.rawPointerAuditLibraryFindings);
  ConfigurationFlags configurationFlags = composeProjectConfigurationFlags(
      workspace.configurationFlags(), selectedProfile.defines,
      selectedTarget.defines, overrides.configurationFlags);
  std::vector<std::string> disabledWarnings =
      selectedProfile.warningPolicy.disabledGroups();
  disabledWarnings.insert(disabledWarnings.end(),
                          overrides.warningPolicy.disabledGroups().begin(),
                          overrides.warningPolicy.disabledGroups().end());
  WarningPolicy warningPolicy(std::move(disabledWarnings));
  std::vector<std::string> dependencyWarningIdentities;
  const std::string selectedPackageIdentity =
      workspace.selectedPackage().identity();
  for (const ResolvedProjectPackage &package : workspace.packages()) {
    if (package.identity() != selectedPackageIdentity) {
      dependencyWarningIdentities.push_back(package.identity());
    }
  }
  PackageWarningPolicy packageWarningPolicy(
      selectedProfile.dependencyWarnings, selectedPackageIdentity,
      std::move(dependencyWarningIdentities));
  auto configuredTarget = target;
  configuredTarget.build = {selectedProfile.name,
                            static_cast<unsigned>(optimization), debugInfo,
                            testBuild};
  // Resolve the allowlist in the owning package only. This also covers
  // sources contributed by that package's build program after planning.
  const auto forward =
      [&](auto &c, auto &cpp,
          std::initializer_list<const ProjectNativeSettings *> scopes) {
        ConfigurationFlags names;
        for (const auto *scope : scopes) {
          append(names, scope->forwardDefines);
          for (const auto &platform : scope->platforms)
            if (matches(platform, target))
              append(names, platform.forwardDefines);
        }
        normalizeConfigurationFlags(names);
        for (const auto &name : names)
          if (std::binary_search(configurationFlags.begin(),
                                 configurationFlags.end(), name)) {
            c.push_back("-D" + name + "=1");
            cpp.push_back("-D" + name + "=1");
          }
      };
  forward(nativeInputs.cCompilerArguments, nativeInputs.compilerArguments,
          {&manifest.package().native, &selectedProfile.native,
           &selectedTarget.native});
  for (auto &group : nativeInputs.dependencyGroups)
    if (const auto *owner = workspace.findPackage(group.packageIdentity))
      forward(group.cMacroDefinitions, group.cppMacroDefinitions,
              {&owner->manifest.package().native});
  const AnalysisConfiguration configuration(
      configuredTarget,
      overrides.executionProfile.value_or(selectedProfile.executionProfile),
      runtimeProfile, std::move(configurationFlags),
      workspace.declaredConfigurationFlags());
  const TargetInfo &resolvedTarget = configuration.target();
  std::filesystem::path outputDirectory = workspace.root() / "build" / "gti";
  if (workspace.declared() ||
      manifest.path() != workspace.selectedPackage().manifest.path()) {
    outputDirectory /= "packages";
    outputDirectory /= manifest.package().name;
  }
  outputDirectory /= selectedProfile.name;
  outputDirectory /= targetTriple(resolvedTarget);
  const auto role =
      targetEnvironment(workspace.selectedPackage().manifest, selectedTarget);
  // Preset spelling is provenance. Explicit and named selections with the
  // same effective inputs must publish the same artifact.
  std::string variant;
  if (!role.selected.empty())
    variant += "\nrole:" + role.selected;
  for (const auto &feature : workspace.selection().features)
    variant += "\nfeature:" + feature;
  if (!variant.empty())
    outputDirectory /= "selection-" + std::to_string(sourceTextDigest(variant));
  std::string executableName = selectedTarget.name;
  if (selectedTarget.kind == ProjectTargetKind::CompiledLibrary) {
    executableName += ".gtilib";
  } else if (selectedTarget.kind == ProjectTargetKind::Library) {
    if (resolvedTarget.os == "windows") {
      executableName += ".dll";
    } else if (resolvedTarget.os == "macos") {
      executableName = "lib" + executableName + ".dylib";
    } else {
      executableName = "lib" + executableName + ".so";
    }
  }
#if defined(_WIN32)
  if (selectedTarget.kind != ProjectTargetKind::Library &&
      selectedTarget.kind != ProjectTargetKind::CompiledLibrary) {
    executableName += ".exe";
  }
#endif
  // A host may retain a loaded generation while a later build is published.
  // This path is output location, not a compiler/cache identity input.
  const std::filesystem::path generation =
      selectedTarget.kind == ProjectTargetKind::Library
          ? outputDirectory /
                temporaryArtifactPath(selectedTarget.name, ".generation")
                    .filename()
          : outputDirectory;
  const std::filesystem::path output = generation / executableName;
  const std::filesystem::path generatedSource =
      outputDirectory / ".gti-intermediate" /
      (selectedTarget.name +
       (backend == BackendKind::Cpp ? ".gti.cpp" : ".gti.o"));
  // The selected target and the toolchain realizing it are model facts. A
  // host build and a cross build must never share a cache entry, and
  // changing the declared compiler, sysroot, or native triple must
  // invalidate one.
  nativeInputs.targetPolicy = {.triple = toolchain.nativeTarget,
                               .sysroot = toolchain.sysroot};
  std::string modelIdentity = workspace.modelIdentity();
  if (!role.selected.empty())
    modelIdentity += "\nrole:" + role.selected;
  for (const auto &name : role.vocabulary)
    modelIdentity += "\nrole-name:" + name;
  if (backend != BackendKind::Cpp)
    modelIdentity += "\nbackend:" + std::string(backendKindName(backend));
  modelIdentity += "\nraw-pointer-audit:" +
                   std::string(rawPointerAuditModeName(rawPointerAudit));
  modelIdentity += rawPointerAuditLibraryFindings
                       ? "\nraw-pointer-audit-library-findings:true"
                       : "\nraw-pointer-audit-library-findings:false";
  modelIdentity += selectedProfile.dependencyWarnings
                       ? "\ndependency-warnings:true"
                       : "\ndependency-warnings:false";
  // Like a C++ per-compilation flag, only the root (selected) package's
  // [limits] table applies; dependency manifests never impose theirs.
  const CompileLimits compileLimits =
      resolveCompileLimits(workspace.selectedPackage().manifest.limits().values,
                           overrides.compileLimits);
  modelIdentity += "\ncompile-limits:" + compileLimitsIdentity(compileLimits);
  // One engine's expansions never stand in for the other's.
  modelIdentity += "\nmacro-engine:" + std::string(proceduralEngine());
  if (debugInfo)
    modelIdentity += "\ndebug-info:true";
  modelIdentity += "\ntarget:" + targetTriple(resolvedTarget);
  if (toolchain.declared()) {
    modelIdentity +=
        "\ntoolchain:" + toolchain.triple + "|cxx=" + toolchain.cxx;
    if (!toolchain.cc.empty()) {
      modelIdentity += "|cc=" + toolchain.cc;
    }
    if (!toolchain.declaredSysroot.empty()) {
      modelIdentity += "|sysroot=" + toolchain.declaredSysroot;
    }
    if (!toolchain.nativeTarget.empty()) {
      modelIdentity += "|native-target=" + toolchain.nativeTarget;
    }
  }
  for (const std::string &flag : configuration.configurationFlags()) {
    modelIdentity += "\nconfiguration-flag:" + flag;
  }
  for (const auto &flag : configuration.declaredConfigurationFlags()) {
    modelIdentity += "\ndeclared-configuration-flag:" + flag;
  }
  if (selectedTarget.kind == ProjectTargetKind::Library) {
    modelIdentity += "\nprogram-kind:library";
    modelIdentity +=
        "\nlinkage:" +
        std::string(projectTargetLinkageName(selectedTarget.linkage));
    std::vector<ProjectExport> canonicalExports = selectedTarget.exports;
    std::sort(canonicalExports.begin(), canonicalExports.end(),
              [](const ProjectExport &left, const ProjectExport &right) {
                if (left.symbol != right.symbol)
                  return left.symbol < right.symbol;
                return left.function < right.function;
              });
    for (const ProjectExport &selected : canonicalExports)
      modelIdentity += "\nexport:" + selected.symbol + '=' + selected.function;
  }
  if (selectedTarget.kind == ProjectTargetKind::CompiledLibrary) {
    modelIdentity +=
        selectedTarget.packageCode ? "\ngti-package-library" : "\ngti-library";
    for (const auto &name : selectedTarget.compiledFunctions)
      modelIdentity += "\nfunction:" + name;
  }
  for (const auto &library : compiledImports) {
    modelIdentity +=
        "\ncompiled-import:" + library.package + ':' + library.target;
    modelIdentity += "\nartifact:" + library.artifact.generic_string();
    modelIdentity += "\ninterface:" + library.interfacePath.generic_string();
    modelIdentity += "\nmodule:" + library.moduleName;
    modelIdentity += library.interfaceRequired ? "\nfacade" : "\nobject-only";
    modelIdentity += library.directDependency ? "\ndirect" : "\ntransitive";
  }
  for (const BuildScriptPlan &script : buildScripts) {
    modelIdentity += "\nbuild-script:" + script.packageIdentity;
    if (script.source) {
      modelIdentity += "|source=" + std::filesystem::relative(
                                        *script.source, script.packageRoot)
                                        .generic_string();
    }
    for (const std::string &argument : script.command) {
      modelIdentity += "|argv=" + argument;
    }
    for (const std::string &input : script.declaredInputs) {
      modelIdentity += "|input=" + input;
    }
  }

  // Bindgen imports become synthetic package source roots: the generated
  // directory is an ordinary alias edge of the declaring package, so
  // `import alias.bindings;` resolves through the existing dependency
  // mechanism and stays invisible to every other package. The declared
  // (relative) header spelling and options join the model identity; the
  // generated unit's content participates in cache identity as ordinary
  // loaded source.
  std::vector<PackageSourceRoot> packageSourceRoots =
      sourceWorkspace.packageSourceRoots();
  const auto selectModule = [&](const CompiledLibraryImport &library,
                                bool compiled) {
    if (library.moduleName.empty())
      return;
    auto owner = std::find_if(packageSourceRoots.begin(),
                              packageSourceRoots.end(), [&](const auto &root) {
                                return root.kind == SourceOwnerKind::Package &&
                                       root.name == library.package;
                              });
    if (owner == packageSourceRoots.end())
      return;
    const auto matches = [&](const auto &member) {
      return member.first == library.moduleName;
    };
    std::erase_if(owner->modules, matches);
    std::erase_if(owner->moduleLookupPaths, matches);
    if (compiled)
      std::erase_if(owner->moduleImplementations, matches);
    owner->modules.emplace_back(library.moduleName, library.interfacePath);
    if (library.directDependency &&
        owner->defaultModule != library.moduleName) {
      for (auto &consumer : packageSourceRoots)
        if (consumer.packageRoot == manifest.packageRoot())
          for (auto &edge : consumer.dependencies)
            if (edge.targetIdentity == owner->identity)
              edge.defaultModule = library.moduleName;
    }
  };
  for (const auto &library : compiledImports)
    selectModule(library, true);
  for (const auto &library : sourceSelections)
    selectModule(library, false);
  std::vector<BindgenImportPlan> bindgenImports;
  for (const ResolvedProjectPackage &resolved : sourceWorkspace.packages()) {
    for (const ProjectBindgenImport &import : resolved.manifest.bindgen()) {
      const std::string syntheticIdentity =
          resolved.identity() + "/bindgen/" + import.alias;
      const auto generatedOwner =
          std::find_if(packageSourceRoots.begin(), packageSourceRoots.end(),
                       [&](const auto &owner) {
                         return owner.identity == syntheticIdentity;
                       });
      // Shared workspace projection supplies the same roots to read-only
      // editor facts and executable build plans; only this path generates them.
      if (generatedOwner == packageSourceRoots.end())
        continue;
      std::filesystem::path importDirectory = generatedOwner->packageRoot;
      bindgenImports.push_back({.packageName = resolved.manifest.package().name,
                                .alias = import.alias,
                                .header = import.header,
                                .declaredHeader = import.declaredHeader,
                                .namespaceName = import.namespaceName,
                                .includeDirectories = import.includeDirectories,
                                .macroArguments = import.macroArguments,
                                .allowPatterns = import.allowPatterns,
                                .denyPatterns = import.denyPatterns,
                                .renames = import.renames,
                                .arrayReturns = import.arrayReturns,
                                .outputDirectory = std::move(importDirectory),
                                .manifestPath = resolved.manifest.path(),
                                .declaration = import.declaration});
    }
  }

  return ProjectBuildPlan(
             manifest.path(), manifest.packageRoot(), workspace.root(),
             manifest.package().name, manifest.package().version,
             selectedTarget.name, selectedTarget.kind, selectedProfile.name,
             selectedTarget.root, output, generatedSource, resolvedTarget,
             optimization, cppStandard, keepCpp, std::move(nativeInputs),
             std::move(packageSourceRoots), configuration.configurationFlags(),
             std::move(warningPolicy), std::move(modelIdentity),
             std::move(bindgenImports), std::move(buildScripts),
             std::move(toolchain), debugInfo, std::move(packageWarningPolicy),
             rawPointerAudit, selectedTarget.linkage, selectedTarget.exports,
             configuration.declaredConfigurationFlags(),
             rawPointerAuditLibraryFindings, backend,
             selectedTarget.compiledFunctions, std::nullopt, compiledImports,
             selectedTarget.macosBundle, selectedTarget.packageCode)
      .withCompileLimits(compileLimits)
      .withEnvironment(role, workspace.selection().features)
      .withDeclarationGeneration(projectGenerationPlan(workspace));
}

std::optional<ProjectBuildPlan> makeCompiledBuildPlan(
    const ProjectWorkspace &workspace, const ProjectTarget &selected,
    const ProjectProfile &profile, const TargetInfo &target,
    NativeInputs rootNative, std::vector<BuildScriptPlan> scripts,
    const ProjectBuildOverrides &overrides, RuntimeProfile runtimeProfile,
    const ResolvedProjectToolchain &toolchain,
    std::vector<Diagnostic> &diagnostics) {
  std::map<std::string, ProjectBuildPlan> completed;
  std::vector<ProjectBuildPlan> ordered;
  std::vector<std::string> active;
  const auto fail = [&](const SourceSpan &span, std::string message) {
    diagnostics.push_back(
        projectDiagnostic("GTI-B1005", span, std::move(message)));
  };
  const auto &rootPackage = workspace.selectedPackage();
  std::map<std::string, ProjectWorkspace> sourceViews;
  std::function<std::optional<ProjectBuildPlan>(const ResolvedProjectPackage &,
                                                const ProjectTarget &)>
      visit;
  visit = [&](const ResolvedProjectPackage &owner,
              const ProjectTarget &node) -> std::optional<ProjectBuildPlan> {
    const bool root = &owner == &rootPackage && node.name == selected.name;
    const std::string key = owner.identity() + "/" + node.name;
    if (const auto found = completed.find(key); found != completed.end())
      return found->second;
    if (completed.size() + active.size() >= 65) {
      fail(node.declaration,
           "Compiled dependency graph exceeds 64 library targets.");
      return std::nullopt;
    }
    if (std::find(active.begin(), active.end(), key) != active.end()) {
      std::string chain;
      for (const auto &name : active)
        chain += name + " -> ";
      fail(node.declaration, "Compiled dependency cycle: " + chain + key + ".");
      return std::nullopt;
    }
    active.push_back(key);
    ProjectTarget expanded = node;
    expanded.compiledImports = normalizeCompiledLibraryImports(
        node.compiledImport, node.compiledImports);
    expanded.compiledImport.reset();
    const auto add = [&](CompiledLibraryImport input, const SourceSpan &span) {
      for (auto &existing : expanded.compiledImports) {
        if (existing.package == input.package &&
            existing.target == input.target) {
          if (existing.artifact != input.artifact ||
              (existing.directDependency && input.directDependency)) {
            fail(span, "Conflicting compiled dependency selections for '" +
                           input.package + "/" + input.target + "'.");
            return false;
          }
          const bool automatic = input.automatic && existing.automatic;
          if (input.directDependency)
            existing = std::move(input);
          existing.automatic = automatic;
          return true;
        }
      }
      expanded.compiledImports.push_back(std::move(input));
      return true;
    };
    std::vector<CompiledLibraryImport> sourceSelections;
    auto edges = node.compiledDependencies;
    const auto addDefault = [&](const ResolvedProjectPackage &producer,
                                std::optional<std::string> alias) {
      const auto &name = producer.manifest.package().defaultLibrary;
      if (!name || !overrides.automaticLibraries ||
          overrides.debugInfo.value_or(profile.debugInfo) ||
          overrides.keepCpp.value_or(profile.keepCpp) ||
          std::find(overrides.sourceOnlyLibraries.begin(),
                    overrides.sourceOnlyLibraries.end(),
                    producer.manifest.path()) !=
              overrides.sourceOnlyLibraries.end() ||
          std::any_of(edges.begin(), edges.end(), [&](const auto &edge) {
            return edge.packageAlias == alias;
          }))
        return;
      if (std::any_of(expanded.compiledImports.begin(),
                      expanded.compiledImports.end(), [&](const auto &input) {
                        return input.package ==
                               producer.manifest.package().name;
                      }))
        return;
      edges.push_back({std::move(alias), *name, {}, node.declaration, true});
    };
    if (node.kind == ProjectTargetKind::Executable ||
        node.kind == ProjectTargetKind::CompiledLibrary) {
      if (node.kind == ProjectTargetKind::Executable)
        addDefault(owner, std::nullopt);
      for (const auto &dep : owner.dependencies)
        if (const auto *producer = workspace.findPackage(dep.targetIdentity))
          addDefault(*producer, dep.alias);
    }
    for (const auto &edge : edges) {
      const auto *producer = &owner;
      if (edge.packageAlias) {
        const auto found = std::find_if(
            owner.dependencies.begin(), owner.dependencies.end(),
            [&](const auto &dep) { return dep.alias == *edge.packageAlias; });
        if (found == owner.dependencies.end() ||
            !(producer = workspace.findPackage(found->targetIdentity))) {
          fail(edge.declaration,
               "Compiled dependency package '" + *edge.packageAlias +
                   "' must be a direct dependency alias of '" +
                   owner.manifest.package().name + "'.");
          return std::nullopt;
        }
      }
      const auto *dependency = producer->manifest.findTarget(edge.target);
      if (!dependency ||
          dependency->kind != ProjectTargetKind::CompiledLibrary) {
        fail(edge.declaration,
             "Compiled dependency '" + edge.target +
                 "' must name a gti-library target in package '" +
                 producer->manifest.package().name + "'.");
        return std::nullopt;
      }
      const auto &package = producer->manifest.package();
      CompiledLibraryImport input{
          package.name, edge.target, {}, edge.interfacePath};
      input.automatic = edge.automatic && dependency->compiledFunctions.empty();
      input.packageCode = dependency->packageCode;
      if (edge.interfacePath.empty()) {
        if (dependency->libraryModule.empty()) {
          fail(edge.declaration,
               "A named library dependency requires a root module interface.");
          return std::nullopt;
        }
        input.moduleName = dependency->libraryModule;
        input.interfacePath = dependency->root;
        if (!overrides.automaticLibraries &&
            dependency->compiledFunctions.empty()) {
          sourceSelections.push_back(std::move(input));
          continue;
        }
      }
      auto child = visit(*producer, *dependency);
      if (!child)
        return std::nullopt;
      input.artifact = child->output();
      if (!add(std::move(input), edge.declaration))
        return std::nullopt;
      for (auto input : child->compiledImports()) {
        input.interfaceRequired = false;
        input.directDependency = false;
        if (input.moduleName.empty())
          input.interfacePath.clear();
        if (!add(std::move(input), edge.declaration))
          return std::nullopt;
      }
    }
    if (expanded.compiledImports.size() > 64) {
      fail(node.declaration,
           "Compiled dependency closure exceeds 64 libraries.");
      return std::nullopt;
    }
    std::set<std::filesystem::path> facades;
    for (const auto &input : expanded.compiledImports)
      if (input.interfaceRequired &&
          !facades.insert(input.interfacePath).second) {
        fail(node.declaration,
             "Compiled dependency interface paths must be unique.");
        return std::nullopt;
      }
    const ProjectWorkspace *sources = &workspace;
    std::vector<BuildScriptPlan> producerScripts = scripts;
    auto native = root ? std::optional<NativeInputs>(rootNative)
                       : resolveNativeInputs(owner.manifest, node, profile,
                                             target, diagnostics);
    if (!native)
      return std::nullopt;
    if (&owner != &rootPackage) {
      auto view = sourceViews.find(owner.identity());
      if (view == sourceViews.end())
        view =
            sourceViews.emplace(owner.identity(), workspace.buildViewFor(owner))
                .first;
      sources = &view->second;
      auto groups =
          composeDependencyNativeGroups(*sources, owner, target, diagnostics);
      if (!groups)
        return std::nullopt;
      native->dependencyGroups = std::move(*groups);
      std::erase_if(producerScripts, [&](const auto &script) {
        return !sources->findPackage(script.packageIdentity);
      });
    } else if (!root) {
      native->dependencyGroups = rootNative.dependencyGroups;
    }
    // A graph uses the root's build profile, CLI configuration and target
    // flags. Producer-local flags still participate in bundle compatibility.
    if (!root) {
      expanded.defines.insert(expanded.defines.end(), selected.defines.begin(),
                              selected.defines.end());
    }
    auto plan =
        makeBuildPlan(workspace, *sources, owner.manifest, expanded, profile,
                      target, std::move(*native), std::move(producerScripts),
                      overrides, runtimeProfile, toolchain, sourceSelections,
                      selected.kind == ProjectTargetKind::Test);
    active.pop_back();
    completed.emplace(key, plan);
    if (!root)
      ordered.push_back(plan);
    return plan;
  };
  auto root = visit(rootPackage, selected);
  if (!root)
    return std::nullopt;
  return root->withCompiledBuildDependencies(std::move(ordered));
}

Diagnostic cleanDiagnostic(const std::filesystem::path &manifest,
                           std::string code, std::string message) {
  return projectDiagnostic(std::move(code), {manifest.string(), 0, 1, 1},
                           std::move(message));
}

enum class ScaffoldEntryKind {
  Missing,
  File,
  Directory,
  Other,
  Failure,
};

ScaffoldEntryKind inspectScaffoldEntry(const std::filesystem::path &path,
                                       std::error_code &error) {
  error.clear();
  const std::filesystem::file_status status =
      std::filesystem::symlink_status(path, error);
  if (error == std::errc::no_such_file_or_directory) {
    error.clear();
    return ScaffoldEntryKind::Missing;
  }
  if (error) {
    return ScaffoldEntryKind::Failure;
  }
  if (!std::filesystem::exists(status)) {
    return ScaffoldEntryKind::Missing;
  }
  if (std::filesystem::is_regular_file(status)) {
    return ScaffoldEntryKind::File;
  }
  if (std::filesystem::is_directory(status)) {
    return ScaffoldEntryKind::Directory;
  }
  return ScaffoldEntryKind::Other;
}

bool writeScaffoldFile(const std::filesystem::path &path,
                       std::string_view contents) {
  std::ofstream output(path, std::ios::binary);
  if (!output) {
    return false;
  }
  output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  output.close();
  return static_cast<bool>(output);
}

std::string processFailureDetail(const ProcessResult &process) {
  constexpr std::size_t limit = 400;
  std::string detail = process.driverDiagnostic.value_or("");
  if (!process.output.empty()) {
    if (!detail.empty()) {
      detail += "; ";
    }
    detail += process.output.size() > limit
                  ? "..." + process.output.substr(process.output.size() - limit)
                  : process.output;
  }
  while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r')) {
    detail.pop_back();
  }
  return detail.empty() ? "Git returned a nonzero status" : detail;
}

Diagnostic scaffoldDiagnostic(const std::filesystem::path &path,
                              std::string code, std::string message) {
  return projectDiagnostic(std::move(code), {path.string(), 0, 1, 1},
                           std::move(message));
}

std::string scaffoldManifest(std::string_view packageName) {
  return "manifest-version = 1\n\n"
         "[package]\n"
         "name = \"" +
         std::string(packageName) +
         "\"\n"
         "version = \"0.1.0\"\n\n"
         "[targets." +
         std::string(packageName) +
         "]\n"
         "kind = \"executable\"\n"
         "root = \"src/main.gti\"\n";
}

constexpr std::string_view scaffoldMainSource = R"(import std.string;
import std.vector;

int main(int argc, std::vector<std::string> argv) {
  std::println("Hello, GTI!");
  return 0;
}
)";

constexpr std::string_view scaffoldGitIgnore = R"(# GTI build output
/build/
)";

} // namespace

ProjectBuildRequest::ProjectBuildRequest(
    std::filesystem::path startDirectory, std::optional<std::string> targetName,
    std::string profileName, TargetInfo target, ProjectBuildOverrides overrides,
    std::optional<std::string> packageName,
    WorkspaceDependencyPolicy dependencyPolicy, RuntimeProfile runtimeProfile,
    ToolchainSelectionPolicy toolchainPolicy,
    ProjectToolchainOverrides toolchainOverrides,
    ManifestFeaturePolicy manifestFeatures)
    : discoveryStart(std::move(startDirectory)),
      selectedTarget(std::move(targetName)),
      selectedProfile(std::move(profileName)), targetInfo(std::move(target)),
      cliOverrides(std::move(overrides)),
      selectedPackage(std::move(packageName)),
      workspaceDependencyPolicy(dependencyPolicy),
      selectedRuntimeProfile(runtimeProfile),
      selectedToolchainPolicy(toolchainPolicy),
      nativeToolchainOverrides(toolchainOverrides),
      enabledManifestFeatures(manifestFeatures) {}

const WorkspaceDependencyPolicy &ProjectBuildRequest::dependencyPolicy() const {
  return workspaceDependencyPolicy;
}

RuntimeProfile ProjectBuildRequest::runtimeProfile() const {
  return selectedRuntimeProfile;
}

ToolchainSelectionPolicy ProjectBuildRequest::toolchainPolicy() const {
  return selectedToolchainPolicy;
}

const ProjectToolchainOverrides &
ProjectBuildRequest::toolchainOverrides() const {
  return nativeToolchainOverrides;
}

ManifestFeaturePolicy ProjectBuildRequest::manifestFeatures() const {
  return enabledManifestFeatures;
}

const std::filesystem::path &ProjectBuildRequest::startDirectory() const {
  return discoveryStart;
}

const std::optional<std::string> &ProjectBuildRequest::targetName() const {
  return selectedTarget;
}

const std::string &ProjectBuildRequest::profileName() const {
  return selectedProfile;
}

const TargetInfo &ProjectBuildRequest::target() const { return targetInfo; }

const ProjectBuildOverrides &ProjectBuildRequest::overrides() const {
  return cliOverrides;
}

const std::optional<std::string> &ProjectBuildRequest::packageName() const {
  return selectedPackage;
}

ProjectBuildPlan::ProjectBuildPlan(
    std::filesystem::path manifestPath, std::filesystem::path packageRoot,
    std::filesystem::path workspaceRoot, std::string packageName,
    std::string packageVersion, std::string targetName,
    ProjectTargetKind targetKind, std::string profileName,
    std::filesystem::path entry, std::filesystem::path output,
    std::filesystem::path generatedSource, TargetInfo target,
    OptimizationLevel optimization, CppStandard cppStandard, bool keepCpp,
    NativeInputs nativeInputs,
    std::vector<PackageSourceRoot> packageSourceRoots,
    ConfigurationFlags configurationFlags, WarningPolicy warningPolicy,
    std::string projectModelIdentity,
    std::vector<BindgenImportPlan> bindgenImports,
    std::vector<BuildScriptPlan> buildScripts,
    ResolvedProjectToolchain toolchain, bool debugInfo,
    PackageWarningPolicy packageWarnings, RawPointerAuditMode rawPointerAudit,
    ProjectTargetLinkage targetLinkage, std::vector<ProjectExport> exports,
    ConfigurationFlags declaredConfigurationFlags,
    bool rawPointerAuditLibraryFindings, BackendKind backend,
    std::vector<std::string> compiledFunctions,
    std::optional<CompiledLibraryImport> compiledImport,
    std::vector<CompiledLibraryImport> compiledImports,
    std::optional<MacosBundleSettings> bundle, bool packageCode)
    : projectManifestPath(std::move(manifestPath)),
      projectRoot(std::move(packageRoot)),
      projectWorkspaceRoot(std::move(workspaceRoot)),
      projectPackageName(std::move(packageName)),
      projectPackageVersion(std::move(packageVersion)),
      projectTargetName(std::move(targetName)), projectTargetKind(targetKind),
      projectTargetLinkage(targetLinkage),
      buildProfileName(std::move(profileName)), entryPath(std::move(entry)),
      outputPath(std::move(output)),
      generatedSourcePath(std::move(generatedSource)),
      targetInfo(std::move(target)), optimizationLevel(optimization),
      backendStandard(cppStandard), selectedBackend(backend),
      retainGeneratedSource(keepCpp),
      resolvedNativeInputs(std::move(nativeInputs)),
      resolvedPackageSources(std::move(packageSourceRoots)),
      resolvedConfigurationFlags(std::move(configurationFlags)),
      resolvedDeclaredConfigurationFlags(std::move(declaredConfigurationFlags)),
      resolvedWarningPolicy(std::move(warningPolicy)),
      resolvedPackageWarningPolicy(std::move(packageWarnings)),
      resolvedProjectModelIdentity(std::move(projectModelIdentity)),
      resolvedBindgenImports(std::move(bindgenImports)),
      resolvedBuildScripts(std::move(buildScripts)),
      resolvedToolchain(std::move(toolchain)),
      resolvedExports(std::move(exports)),
      resolvedCompiledFunctions(std::move(compiledFunctions)),
      packageCode(packageCode),
      resolvedCompiledImports(normalizeCompiledLibraryImports(
          std::move(compiledImport), std::move(compiledImports))),
      sourceDebugInfo(debugInfo), rawPointerAuditMode(rawPointerAudit),
      reportLibraryAuditFindings(rawPointerAuditLibraryFindings) {
  bundleSettings = std::move(bundle);
  if (resolvedCompiledImports.size() == 1)
    resolvedCompiledImport = resolvedCompiledImports.front();
}

ProjectBuildPlan ProjectBuildPlan::withCompiledBuildDependencies(
    std::vector<ProjectBuildPlan> plans) const {
  if (plans.size() > 64)
    throw std::invalid_argument(
        "compiled dependency graph exceeds 64 libraries");
  auto result = *this;
  result.compiledBuildPlans = std::move(plans);
  return result;
}

ProjectBuildPlan
ProjectBuildPlan::withEnvironment(EnvironmentSelection role,
                                  std::vector<std::string> features) && {
  selectedFeatures = std::move(features);
  environment = std::move(role);
  return std::move(*this);
}

ProjectBuildPlan ProjectBuildPlan::withDeclarationGeneration(
    std::shared_ptr<const ProjectGenerationPlan> generation) && {
  if (generation && generation->appliesTo(projectTargetName))
    resolvedGenerationPlan = std::move(generation);
  return std::move(*this);
}

ProjectBuildPlan
ProjectBuildPlan::withCompileLimits(CompileLimits limits) const {
  auto result = *this;
  result.resolvedCompileLimits = limits;
  return result;
}

const std::filesystem::path &ProjectBuildPlan::manifestPath() const {
  return projectManifestPath;
}

const std::filesystem::path &ProjectBuildPlan::packageRoot() const {
  return projectRoot;
}

const std::filesystem::path &ProjectBuildPlan::workspaceRoot() const {
  return projectWorkspaceRoot;
}

const std::string &ProjectBuildPlan::packageName() const {
  return projectPackageName;
}

const std::string &ProjectBuildPlan::packageVersion() const {
  return projectPackageVersion;
}

const std::string &ProjectBuildPlan::targetName() const {
  return projectTargetName;
}

ProjectTargetKind ProjectBuildPlan::targetKind() const {
  return projectTargetKind;
}

ProjectTargetLinkage ProjectBuildPlan::targetLinkage() const {
  return projectTargetLinkage;
}

const std::vector<ProjectExport> &ProjectBuildPlan::exports() const {
  return resolvedExports;
}

std::optional<CompiledLibraryTarget> ProjectBuildPlan::compiledLibrary() const {
  if (projectTargetKind != ProjectTargetKind::CompiledLibrary)
    return std::nullopt;
  return CompiledLibraryTarget{projectPackageName, projectTargetName,
                               resolvedCompiledFunctions, packageCode};
}
const std::optional<CompiledLibraryImport> &
ProjectBuildPlan::compiledImport() const {
  if (resolvedCompiledImports.size() > 1)
    throw std::logic_error(
        "use compiledImports() for multiple compiled libraries");
  return resolvedCompiledImport;
}

ProgramRequest ProjectBuildPlan::programRequest() const {
  ProgramRequest request;
  request.environment = environment;
  request.testSuite = projectTargetKind == ProjectTargetKind::Test;
  request.kind = projectTargetKind == ProjectTargetKind::Library
                     ? ProgramKind::Library
                     : ProgramKind::Executable;
  request.exports.reserve(resolvedExports.size());
  for (const ProjectExport &selected : resolvedExports) {
    request.exports.push_back(
        {.function = selected.function,
         .symbol = selected.symbol,
         .declaration = selected.declaration,
         .functionDeclaration = selected.functionDeclaration,
         .symbolDeclaration = selected.symbolDeclaration});
  }
  return request;
}

const std::string &ProjectBuildPlan::profileName() const {
  return buildProfileName;
}

const std::filesystem::path &ProjectBuildPlan::entry() const {
  return entryPath;
}

const std::filesystem::path &ProjectBuildPlan::output() const {
  return outputPath;
}

const std::filesystem::path &ProjectBuildPlan::generatedSource() const {
  return generatedSourcePath;
}

const TargetInfo &ProjectBuildPlan::target() const { return targetInfo; }

OptimizationLevel ProjectBuildPlan::optimization() const {
  return optimizationLevel;
}

CppStandard ProjectBuildPlan::cppStandard() const { return backendStandard; }

BackendKind ProjectBuildPlan::backend() const { return selectedBackend; }

bool ProjectBuildPlan::keepCpp() const { return retainGeneratedSource; }

bool ProjectBuildPlan::debugInfo() const { return sourceDebugInfo; }

RawPointerAuditMode ProjectBuildPlan::rawPointerAudit() const {
  return rawPointerAuditMode;
}

bool ProjectBuildPlan::rawPointerAuditLibraryFindings() const {
  return reportLibraryAuditFindings;
}

const NativeInputs &ProjectBuildPlan::nativeInputs() const {
  return resolvedNativeInputs;
}

const std::vector<PackageSourceRoot> &ProjectBuildPlan::packageSources() const {
  return resolvedPackageSources;
}

const ConfigurationFlags &ProjectBuildPlan::configurationFlags() const {
  return resolvedConfigurationFlags;
}

const ConfigurationFlags &ProjectBuildPlan::declaredConfigurationFlags() const {
  return resolvedDeclaredConfigurationFlags;
}

const WarningPolicy &ProjectBuildPlan::warnings() const {
  return resolvedWarningPolicy;
}

const PackageWarningPolicy &ProjectBuildPlan::packageWarnings() const {
  return resolvedPackageWarningPolicy;
}

const ResolvedProjectToolchain &ProjectBuildPlan::toolchain() const {
  return resolvedToolchain;
}

const std::string &ProjectBuildPlan::projectModelIdentity() const {
  return resolvedProjectModelIdentity;
}

const std::vector<BindgenImportPlan> &ProjectBuildPlan::bindgenImports() const {
  return resolvedBindgenImports;
}

const std::vector<BuildScriptPlan> &ProjectBuildPlan::buildScripts() const {
  return resolvedBuildScripts;
}

ProjectMetadata::ProjectMetadata(ProjectWorkspace workspace, TargetInfo target,
                                 std::vector<ProjectBuildPlan> plans)
    : projectWorkspace(std::move(workspace)), targetInfo(std::move(target)),
      buildPlans(std::move(plans)) {}

const ProjectManifest &ProjectMetadata::manifest() const {
  return projectWorkspace.selectedPackage().manifest;
}

const ProjectWorkspace &ProjectMetadata::workspace() const {
  return projectWorkspace;
}

const TargetInfo &ProjectMetadata::target() const { return targetInfo; }

const std::vector<ProjectBuildPlan> &ProjectMetadata::plans() const {
  return buildPlans;
}

ProjectScaffoldRequest::ProjectScaffoldRequest(
    ProjectScaffoldMode mode, std::filesystem::path destination,
    std::optional<std::string> packageName,
    std::optional<ProjectScaffoldGit> git)
    : scaffoldMode(mode), destinationPath(std::move(destination)),
      requestedPackageName(std::move(packageName)),
      requestedGit(std::move(git)) {}

ProjectScaffoldMode ProjectScaffoldRequest::mode() const {
  return scaffoldMode;
}

const std::filesystem::path &ProjectScaffoldRequest::destination() const {
  return destinationPath;
}

const std::optional<std::string> &ProjectScaffoldRequest::packageName() const {
  return requestedPackageName;
}

const std::optional<ProjectScaffoldGit> &ProjectScaffoldRequest::git() const {
  return requestedGit;
}

std::string targetTriple(const TargetInfo &target) {
  return outputComponent(target.arch) + "-" + outputComponent(target.vendor) +
         "-" + outputComponent(target.os);
}

ProjectResolutionResult
resolveProjectBuild(const ProjectBuildRequest &request) {
  ProjectResolutionResult result;
  ProjectSelection selection = request.overrides().selection;
  selection.target = request.targetName();
  WorkspaceResolutionResult resolvedWorkspace =
      resolveProjectWorkspace(request.startDirectory(), request.packageName(),
                              request.dependencyPolicy(), std::nullopt,
                              request.manifestFeatures(), selection);
  result.sources = std::move(resolvedWorkspace.sources);
  if (!resolvedWorkspace.succeeded()) {
    switch (resolvedWorkspace.status) {
    case WorkspaceResolutionStatus::DiscoveryFailure:
      result.status = ProjectResolutionStatus::DiscoveryFailure;
      break;
    case WorkspaceResolutionStatus::ManifestFailure:
      result.status = ProjectResolutionStatus::ManifestFailure;
      break;
    case WorkspaceResolutionStatus::GraphFailure:
      result.status = ProjectResolutionStatus::GraphFailure;
      break;
    case WorkspaceResolutionStatus::SelectionFailure:
      result.status = ProjectResolutionStatus::SelectionFailure;
      break;
    case WorkspaceResolutionStatus::Success:
      result.status = ProjectResolutionStatus::GraphFailure;
      break;
    }
    result.diagnostics = std::move(resolvedWorkspace.diagnostics);
    return result;
  }

  const ProjectWorkspace &workspace = *resolvedWorkspace.workspace;
  const ProjectManifest &manifest = workspace.selectedPackage().manifest;
  const ProjectTarget *selectedTarget = nullptr;
  if (workspace.selection().target) {
    selectedTarget = manifest.findTarget(*workspace.selection().target);
    if (selectedTarget == nullptr) {
      Diagnostic diagnostic = projectDiagnostic(
          "GTI-B1200", manifestSpan(manifest),
          "Unknown target '" + *workspace.selection().target + "'.");
      if (const std::optional<std::string_view> nearest =
              nearestName(*workspace.selection().target, manifest.targets(),
                          [](const ProjectTarget &target) -> std::string_view {
                            return target.name;
                          })) {
        diagnostic.hints.push_back("Did you mean '" + std::string(*nearest) +
                                   "'?");
      } else if (manifest.findProfile(*workspace.selection().target) !=
                 nullptr) {
        diagnostic.hints.push_back("'" + *workspace.selection().target +
                                   "' is a profile; select it with --profile " +
                                   *workspace.selection().target +
                                   (*workspace.selection().target == "release"
                                        ? " or --release."
                                        : "."));
      }
      result.diagnostics.push_back(std::move(diagnostic));
    }
  } else if (manifest.targets().size() == 1) {
    selectedTarget = &manifest.targets().front();
  } else if (manifest.targets().empty()) {
    Diagnostic diagnostic = projectDiagnostic(
        "GTI-B1201", manifestSpan(manifest),
        "Package '" + manifest.package().name +
            "' is source-only and declares no build targets.");
    diagnostic.hints.push_back(
        "Select a workspace package with a target using --package, or declare "
        "a [targets.<name>] table.");
    result.diagnostics.push_back(std::move(diagnostic));
  } else {
    for (const ProjectTarget &target : manifest.targets()) {
      if (target.kind != ProjectTargetKind::Executable) {
        continue;
      }
      if (selectedTarget != nullptr) {
        selectedTarget = nullptr;
        break;
      }
      selectedTarget = &target;
    }
    if (!selectedTarget && manifest.package().defaultLibrary &&
        std::none_of(manifest.targets().begin(), manifest.targets().end(),
                     [](const auto &target) {
                       return target.kind == ProjectTargetKind::Executable;
                     }))
      selectedTarget = manifest.findTarget(*manifest.package().defaultLibrary);
    if (selectedTarget == nullptr) {
      Diagnostic diagnostic = projectDiagnostic(
          "GTI-B1201", manifestSpan(manifest),
          "The manifest declares multiple targets; select one explicitly.");
      std::string names;
      for (const ProjectTarget &target : manifest.targets()) {
        if (!names.empty()) {
          names += ", ";
        }
        names += target.name;
      }
      diagnostic.hints.push_back("Available targets: " + names + ".");
      result.diagnostics.push_back(std::move(diagnostic));
    }
  }

  const ProjectProfile *selectedProfile = selectProfile(
      manifest, request.profileName(), result.diagnostics, request.overrides());

  if (!result.diagnostics.empty() || selectedTarget == nullptr ||
      selectedProfile == nullptr) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }

  if (!validateProjectDependencyPolicy(workspace, *selectedTarget,
                                       result.diagnostics)) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }
  if (request.overrides().inspectSelection)
    result.selectionJson = projectSelectionJson(
        workspace, *selectedTarget, selectedProfile->name,
        request.overrides().configurationFlags, targetTriple(request.target()));

  const std::optional<ResolvedProjectToolchain> toolchain =
      resolveBuildToolchain(workspace, manifest, request.target(),
                            request.toolchainPolicy(), result.diagnostics);
  if (!toolchain) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }

  std::optional<NativeInputs> nativeInputs =
      resolveNativeInputs(manifest, *selectedTarget, *selectedProfile,
                          request.target(), result.diagnostics);
  if (nativeInputs) {
    std::optional<std::vector<NativeDependencyGroup>> composed =
        composeDependencyNativeGroups(workspace, workspace.selectedPackage(),
                                      request.target(), result.diagnostics);
    if (composed) {
      nativeInputs->dependencyGroups = std::move(*composed);
    } else {
      nativeInputs.reset();
    }
  }
  if (!nativeInputs ||
      !checkToolchainCCoverage(
          *toolchain, *nativeInputs, request.toolchainPolicy(),
          request.toolchainOverrides().cCompiler, result.diagnostics)) {
    result.status = ProjectResolutionStatus::ManifestFailure;
    return result;
  }
  std::optional<std::vector<BuildScriptPlan>> buildScripts =
      composeBuildScriptPlans(workspace, workspace.selectedPackage(),
                              request.target(), selectedProfile->name,
                              result.diagnostics);
  if (!buildScripts) {
    result.status = ProjectResolutionStatus::ManifestFailure;
    return result;
  }

  result.status = ProjectResolutionStatus::Success;
  result.plan = makeCompiledBuildPlan(
      workspace, *selectedTarget, *selectedProfile, request.target(),
      std::move(*nativeInputs), std::move(*buildScripts), request.overrides(),
      request.runtimeProfile(), *toolchain, result.diagnostics);
  if (!result.plan)
    result.status = ProjectResolutionStatus::GraphFailure;
  return result;
}

ProjectTestResolutionResult
resolveProjectTests(const ProjectBuildRequest &request) {
  ProjectTestResolutionResult result;
  ProjectSelection selection = request.overrides().selection;
  selection.target = request.targetName();
  WorkspaceResolutionResult resolvedWorkspace =
      resolveProjectWorkspace(request.startDirectory(), request.packageName(),
                              request.dependencyPolicy(), std::nullopt,
                              request.manifestFeatures(), selection);
  result.sources = std::move(resolvedWorkspace.sources);
  if (!resolvedWorkspace.succeeded()) {
    switch (resolvedWorkspace.status) {
    case WorkspaceResolutionStatus::DiscoveryFailure:
      result.status = ProjectResolutionStatus::DiscoveryFailure;
      break;
    case WorkspaceResolutionStatus::ManifestFailure:
      result.status = ProjectResolutionStatus::ManifestFailure;
      break;
    case WorkspaceResolutionStatus::GraphFailure:
      result.status = ProjectResolutionStatus::GraphFailure;
      break;
    case WorkspaceResolutionStatus::SelectionFailure:
      result.status = ProjectResolutionStatus::SelectionFailure;
      break;
    case WorkspaceResolutionStatus::Success:
      result.status = ProjectResolutionStatus::GraphFailure;
      break;
    }
    result.diagnostics = std::move(resolvedWorkspace.diagnostics);
    return result;
  }

  const ProjectWorkspace &workspace = *resolvedWorkspace.workspace;
  const ProjectManifest &manifest = workspace.selectedPackage().manifest;
  std::vector<const ProjectTarget *> selectedTargets;
  if (workspace.selection().target) {
    const ProjectTarget *selected =
        manifest.findTarget(*workspace.selection().target);
    if (selected == nullptr) {
      Diagnostic diagnostic = projectDiagnostic(
          "GTI-B1200", manifestSpan(manifest),
          "Unknown test target '" + *workspace.selection().target + "'.");
      std::vector<const ProjectTarget *> testTargets;
      for (const ProjectTarget &target : manifest.targets()) {
        if (target.kind == ProjectTargetKind::Test) {
          testTargets.push_back(&target);
        }
      }
      if (const std::optional<std::string_view> nearest =
              nearestName(*workspace.selection().target, testTargets,
                          [](const ProjectTarget *target) -> std::string_view {
                            return target->name;
                          })) {
        diagnostic.hints.push_back("Did you mean '" + std::string(*nearest) +
                                   "'?");
      }
      result.diagnostics.push_back(std::move(diagnostic));
    } else if (selected->kind != ProjectTargetKind::Test) {
      Diagnostic diagnostic = projectDiagnostic(
          "GTI-B1204", selected->declaration,
          "Target '" + selected->name + "' is not a test target.");
      diagnostic.hints.push_back(
          "Select a target whose manifest kind is 'test'.");
      result.diagnostics.push_back(std::move(diagnostic));
    } else {
      selectedTargets.push_back(selected);
    }
  } else {
    for (const ProjectTarget &target : manifest.targets()) {
      if (target.kind == ProjectTargetKind::Test) {
        selectedTargets.push_back(&target);
      }
    }
    if (selectedTargets.empty()) {
      Diagnostic diagnostic =
          projectDiagnostic("GTI-B1203", manifestSpan(manifest),
                            "The manifest declares no test targets.");
      diagnostic.hints.push_back(
          "Declare a target with kind = \"test\" before running gti test.");
      result.diagnostics.push_back(std::move(diagnostic));
    }
  }

  const ProjectProfile *selectedProfile = selectProfile(
      manifest, request.profileName(), result.diagnostics, request.overrides());

  if (!result.diagnostics.empty() || selectedProfile == nullptr) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }

  for (const auto *candidate : selectedTargets)
    if (!validateProjectDependencyPolicy(workspace, *candidate,
                                         result.diagnostics)) {
      result.status = ProjectResolutionStatus::SelectionFailure;
      return result;
    }

  const std::optional<ResolvedProjectToolchain> toolchain =
      resolveBuildToolchain(workspace, manifest, request.target(),
                            request.toolchainPolicy(), result.diagnostics);
  if (!toolchain) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }

  std::optional<std::vector<NativeDependencyGroup>> composed =
      composeDependencyNativeGroups(workspace, workspace.selectedPackage(),
                                    request.target(), result.diagnostics);
  if (!composed) {
    result.status = ProjectResolutionStatus::ManifestFailure;
    return result;
  }
  std::optional<std::vector<BuildScriptPlan>> buildScripts =
      composeBuildScriptPlans(workspace, workspace.selectedPackage(),
                              request.target(), selectedProfile->name,
                              result.diagnostics);
  if (!buildScripts) {
    result.status = ProjectResolutionStatus::ManifestFailure;
    return result;
  }

  result.plans.reserve(selectedTargets.size());
  for (const ProjectTarget *selectedTarget : selectedTargets) {
    std::optional<NativeInputs> nativeInputs =
        resolveNativeInputs(manifest, *selectedTarget, *selectedProfile,
                            request.target(), result.diagnostics);
    if (!nativeInputs) {
      result.status = ProjectResolutionStatus::ManifestFailure;
      result.plans.clear();
      return result;
    }
    nativeInputs->dependencyGroups = *composed;
    if (!checkToolchainCCoverage(
            *toolchain, *nativeInputs, request.toolchainPolicy(),
            request.toolchainOverrides().cCompiler, result.diagnostics)) {
      result.status = ProjectResolutionStatus::ManifestFailure;
      result.plans.clear();
      return result;
    }
    auto plan = makeCompiledBuildPlan(
        workspace, *selectedTarget, *selectedProfile, request.target(),
        std::move(*nativeInputs), *buildScripts, request.overrides(),
        request.runtimeProfile(), *toolchain, result.diagnostics);
    if (!plan) {
      result.plans.clear();
      result.status = ProjectResolutionStatus::GraphFailure;
      return result;
    }
    result.plans.push_back(std::move(*plan));
  }

  result.status = ProjectResolutionStatus::Success;
  return result;
}

ProjectTargetSetResolutionResult
resolveAllProjectTargets(const ProjectBuildRequest &request) {
  ProjectTargetSetResolutionResult result;
  if (request.targetName()) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    result.diagnostics.push_back(projectDiagnostic(
        "GTI-B1205", {request.startDirectory().string(), 0, 1, 1},
        "Building every target does not accept a target selection."));
    return result;
  }

  ProjectSelection selection = request.overrides().selection;
  selection.target = request.targetName();
  WorkspaceResolutionResult resolvedWorkspace =
      resolveProjectWorkspace(request.startDirectory(), request.packageName(),
                              request.dependencyPolicy(), std::nullopt,
                              request.manifestFeatures(), selection);
  result.sources = std::move(resolvedWorkspace.sources);
  if (!resolvedWorkspace.succeeded()) {
    switch (resolvedWorkspace.status) {
    case WorkspaceResolutionStatus::DiscoveryFailure:
      result.status = ProjectResolutionStatus::DiscoveryFailure;
      break;
    case WorkspaceResolutionStatus::ManifestFailure:
      result.status = ProjectResolutionStatus::ManifestFailure;
      break;
    case WorkspaceResolutionStatus::GraphFailure:
      result.status = ProjectResolutionStatus::GraphFailure;
      break;
    case WorkspaceResolutionStatus::SelectionFailure:
      result.status = ProjectResolutionStatus::SelectionFailure;
      break;
    case WorkspaceResolutionStatus::Success:
      result.status = ProjectResolutionStatus::GraphFailure;
      break;
    }
    result.diagnostics = std::move(resolvedWorkspace.diagnostics);
    return result;
  }

  const ProjectWorkspace &workspace = *resolvedWorkspace.workspace;
  const ProjectManifest &manifest = workspace.selectedPackage().manifest;
  if (manifest.targets().empty()) {
    Diagnostic diagnostic = projectDiagnostic(
        "GTI-B1201", manifestSpan(manifest),
        "Package '" + manifest.package().name +
            "' is source-only and declares no build targets.");
    diagnostic.hints.push_back(
        "Select a workspace package with a target using --package, or declare "
        "a [targets.<name>] table.");
    result.diagnostics.push_back(std::move(diagnostic));
  }

  const ProjectProfile *selectedProfile = selectProfile(
      manifest, request.profileName(), result.diagnostics, request.overrides());
  if (!result.diagnostics.empty() || selectedProfile == nullptr) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }

  for (const auto &candidate : manifest.targets())
    if (!validateProjectDependencyPolicy(workspace, candidate,
                                         result.diagnostics)) {
      result.status = ProjectResolutionStatus::SelectionFailure;
      return result;
    }

  const std::optional<ResolvedProjectToolchain> toolchain =
      resolveBuildToolchain(workspace, manifest, request.target(),
                            request.toolchainPolicy(), result.diagnostics);
  if (!toolchain) {
    result.status = ProjectResolutionStatus::SelectionFailure;
    return result;
  }

  result.plans.reserve(manifest.targets().size());
  std::optional<std::vector<BuildScriptPlan>> buildScripts =
      composeBuildScriptPlans(workspace, workspace.selectedPackage(),
                              request.target(), selectedProfile->name,
                              result.diagnostics);
  if (!buildScripts) {
    result.status = ProjectResolutionStatus::ManifestFailure;
    return result;
  }
  std::optional<std::vector<NativeDependencyGroup>> composed =
      composeDependencyNativeGroups(workspace, workspace.selectedPackage(),
                                    request.target(), result.diagnostics);
  if (!composed) {
    result.status = ProjectResolutionStatus::ManifestFailure;
    return result;
  }
  for (const ProjectTarget &target : manifest.targets()) {
    std::optional<NativeInputs> nativeInputs =
        resolveNativeInputs(manifest, target, *selectedProfile,
                            request.target(), result.diagnostics);
    if (nativeInputs) {
      nativeInputs->dependencyGroups = *composed;
    }
    if (!nativeInputs ||
        !checkToolchainCCoverage(
            *toolchain, *nativeInputs, request.toolchainPolicy(),
            request.toolchainOverrides().cCompiler, result.diagnostics)) {
      result.status = ProjectResolutionStatus::ManifestFailure;
      result.plans.clear();
      return result;
    }
    auto plan = makeCompiledBuildPlan(
        workspace, target, *selectedProfile, request.target(),
        std::move(*nativeInputs), *buildScripts, request.overrides(),
        request.runtimeProfile(), *toolchain, result.diagnostics);
    if (!plan) {
      result.plans.clear();
      result.status = ProjectResolutionStatus::GraphFailure;
      return result;
    }
    result.plans.push_back(std::move(*plan));
  }

  result.status = ProjectResolutionStatus::Success;
  return result;
}

ProjectMetadataResult resolveProjectMetadata(
    const std::filesystem::path &startDirectory, TargetInfo target,
    std::optional<std::string> packageName, RuntimeProfile runtimeProfile,
    ManifestFeaturePolicy manifestFeatures) {
  ProjectMetadataResult result;
  WorkspaceResolutionResult resolvedWorkspace = resolveProjectWorkspace(
      startDirectory, packageName, {.allowAcquisition = false}, std::nullopt,
      manifestFeatures);
  result.sources = std::move(resolvedWorkspace.sources);
  if (!resolvedWorkspace.succeeded()) {
    switch (resolvedWorkspace.status) {
    case WorkspaceResolutionStatus::DiscoveryFailure:
      result.status = ProjectMetadataStatus::DiscoveryFailure;
      break;
    case WorkspaceResolutionStatus::ManifestFailure:
      result.status = ProjectMetadataStatus::ManifestFailure;
      break;
    case WorkspaceResolutionStatus::GraphFailure:
      result.status = ProjectMetadataStatus::GraphFailure;
      break;
    case WorkspaceResolutionStatus::SelectionFailure:
      result.status = ProjectMetadataStatus::SelectionFailure;
      break;
    case WorkspaceResolutionStatus::Success:
      result.status = ProjectMetadataStatus::GraphFailure;
      break;
    }
    result.diagnostics = std::move(resolvedWorkspace.diagnostics);
    return result;
  }

  std::vector<ProjectBuildPlan> plans;
  ProjectWorkspace &workspace = *resolvedWorkspace.workspace;
  const ProjectManifest &manifest = workspace.selectedPackage().manifest;
  // Metadata is read-only and never compiles: it reports whatever toolchain
  // the manifest declares for the requested target and never requires one.
  const ResolvedProjectToolchain metadataToolchain =
      resolveBuildToolchain(workspace, manifest, target,
                            ToolchainSelectionPolicy::HostTools,
                            result.diagnostics)
          .value_or(ResolvedProjectToolchain{});
  std::optional<std::vector<NativeDependencyGroup>> composed =
      composeDependencyNativeGroups(workspace, workspace.selectedPackage(),
                                    target, result.diagnostics);
  if (!composed) {
    result.status = ProjectMetadataStatus::ManifestFailure;
    return result;
  }
  plans.reserve(manifest.targets().size() * manifest.profiles().size());
  for (const ProjectTarget &projectTarget : manifest.targets()) {
    for (const ProjectProfile &profile : manifest.profiles()) {
      std::optional<std::vector<BuildScriptPlan>> buildScripts =
          composeBuildScriptPlans(workspace, workspace.selectedPackage(),
                                  target, profile.name, result.diagnostics);
      if (!buildScripts) {
        result.status = ProjectMetadataStatus::ManifestFailure;
        return result;
      }
      std::optional<NativeInputs> nativeInputs = resolveNativeInputs(
          manifest, projectTarget, profile, target, result.diagnostics);
      if (!nativeInputs) {
        result.status = ProjectMetadataStatus::ManifestFailure;
        return result;
      }
      nativeInputs->dependencyGroups = *composed;
      auto plan = makeCompiledBuildPlan(
          workspace, projectTarget, profile, target, std::move(*nativeInputs),
          std::move(*buildScripts), {}, runtimeProfile, metadataToolchain,
          result.diagnostics);
      if (!plan) {
        result.status = ProjectMetadataStatus::ManifestFailure;
        return result;
      }
      plans.push_back(std::move(*plan));
    }
  }

  const AnalysisConfiguration metadataConfiguration(
      std::move(target), ExecutionProfile::SingleThreaded, runtimeProfile);
  result.status = ProjectMetadataStatus::Success;
  result.metadata.emplace(std::move(workspace), metadataConfiguration.target(),
                          std::move(plans));
  return result;
}

ProjectCleanResult cleanProject(const std::filesystem::path &startDirectory) {
  ProjectCleanResult result;
  ManifestDiscoveryResult discovery = discoverProjectManifest(startDirectory);
  if (!discovery.succeeded()) {
    result.status = ProjectCleanStatus::DiscoveryFailure;
    result.diagnostics = std::move(discovery.diagnostics);
    return result;
  }

  std::filesystem::path manifest = *discovery.path;
  std::filesystem::path packageRoot = manifest.parent_path();
  WorkspaceResolutionResult resolvedWorkspace = resolveProjectWorkspace(
      startDirectory, std::nullopt, {.allowAcquisition = false});
  if (resolvedWorkspace.succeeded()) {
    packageRoot = resolvedWorkspace.workspace->root();
    manifest = packageRoot / "gti.toml";
  }
  const std::filesystem::path buildParent = packageRoot / "build";
  result.buildRoot = buildParent / "gti";

  if (packageRoot.empty() || packageRoot == packageRoot.root_path() ||
      result.buildRoot.filename() != "gti" ||
      result.buildRoot.parent_path().filename() != "build" ||
      !pathIsWithin(packageRoot, result.buildRoot) ||
      result.buildRoot == packageRoot) {
    result.status = ProjectCleanStatus::UnsafePath;
    result.diagnostics.push_back(
        cleanDiagnostic(manifest, "GTI-B1300",
                        "Refusing to clean an unsafe project build path."));
    return result;
  }

  std::error_code error;
  const std::filesystem::file_status buildStatus =
      std::filesystem::symlink_status(buildParent, error);
  if (error && error != std::errc::no_such_file_or_directory) {
    result.status = ProjectCleanStatus::FilesystemFailure;
    result.diagnostics.push_back(cleanDiagnostic(
        manifest, "GTI-B1301",
        "Failed to inspect the project build directory: " + error.message() +
            "."));
    return result;
  }
  error.clear();
  const std::filesystem::file_status rootStatus =
      std::filesystem::symlink_status(result.buildRoot, error);
  if (error && error != std::errc::no_such_file_or_directory) {
    result.status = ProjectCleanStatus::FilesystemFailure;
    result.diagnostics.push_back(cleanDiagnostic(
        manifest, "GTI-B1301",
        "Failed to inspect the GTI build directory: " + error.message() + "."));
    return result;
  }
  if (std::filesystem::is_symlink(buildStatus) ||
      std::filesystem::is_symlink(rootStatus)) {
    result.status = ProjectCleanStatus::UnsafePath;
    result.diagnostics.push_back(cleanDiagnostic(
        manifest, "GTI-B1300",
        "Refusing to clean through a symbolic-link build path."));
    return result;
  }

  error.clear();
  const bool exists = std::filesystem::exists(result.buildRoot, error);
  if (error) {
    result.status = ProjectCleanStatus::FilesystemFailure;
    result.diagnostics.push_back(cleanDiagnostic(
        manifest, "GTI-B1301",
        "Failed to inspect the GTI build directory: " + error.message() + "."));
    return result;
  }
  if (!exists) {
    result.status = ProjectCleanStatus::Success;
    return result;
  }
  if (!std::filesystem::is_directory(result.buildRoot, error) || error) {
    result.status = ProjectCleanStatus::UnsafePath;
    result.diagnostics.push_back(cleanDiagnostic(
        manifest, "GTI-B1300",
        "Refusing to clean because the GTI build path is not a directory."));
    return result;
  }

  result.removedEntries = std::filesystem::remove_all(result.buildRoot, error);
  if (error) {
    result.status = ProjectCleanStatus::FilesystemFailure;
    result.diagnostics.push_back(cleanDiagnostic(
        manifest, "GTI-B1301",
        "Failed to clean the GTI build directory: " + error.message() + "."));
    return result;
  }
  result.status = ProjectCleanStatus::Success;
  return result;
}

ProjectScaffoldResult scaffoldProject(const ProjectScaffoldRequest &request) {
  ProjectScaffoldResult result;
  if (request.destination().empty()) {
    result.status = ProjectScaffoldStatus::InvalidRequest;
    result.diagnostics.push_back(scaffoldDiagnostic(
        {}, "GTI-B1500", "A project destination path is required."));
    return result;
  }
  if (request.git() &&
      request.mode() != ProjectScaffoldMode::ExistingDirectory) {
    result.status = ProjectScaffoldStatus::InvalidRequest;
    result.diagnostics.push_back(scaffoldDiagnostic(
        request.destination(), "GTI-B1500",
        "Git initialization is supported only by existing-directory project "
        "scaffolding."));
    return result;
  }
  if (request.git() && request.git()->executable.empty()) {
    result.status = ProjectScaffoldStatus::InvalidRequest;
    result.diagnostics.push_back(scaffoldDiagnostic(
        request.destination(), "GTI-B1500",
        "Git initialization requires a non-empty Git executable."));
    return result;
  }
  if (request.git()) {
    // Git repository-local environment overrides take precedence over -C.
    // Refuse them before creating any scaffold output: otherwise `git init`
    // could mutate external metadata which local rollback cannot restore.
    for (const char *variable :
         {"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE",
          "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
          "GIT_IMPLICIT_WORK_TREE"}) {
      if (std::getenv(variable) != nullptr) {
        result.status = ProjectScaffoldStatus::InvalidRequest;
        result.diagnostics.push_back(scaffoldDiagnostic(
            request.destination(), "GTI-B1500",
            "Cannot initialize a standalone Git repository while '" +
                std::string(variable) +
                "' is set; unset that environment variable and retry."));
        return result;
      }
    }
  }

  std::error_code error;
  result.packageRoot = std::filesystem::absolute(request.destination(), error)
                           .lexically_normal();
  if (error) {
    result.status = ProjectScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        request.destination(), "GTI-B1504",
        "Failed to resolve the project destination: " + error.message() + "."));
    return result;
  }
  if (result.packageRoot.filename().empty() &&
      result.packageRoot != result.packageRoot.root_path()) {
    result.packageRoot = result.packageRoot.parent_path();
  }
  if (result.packageRoot.empty() ||
      result.packageRoot == result.packageRoot.root_path()) {
    result.status = ProjectScaffoldStatus::InvalidRequest;
    result.diagnostics.push_back(scaffoldDiagnostic(
        result.packageRoot, "GTI-B1500",
        "Refusing to scaffold a package at a filesystem root."));
    return result;
  }

  result.packageName =
      request.packageName().value_or(result.packageRoot.filename().string());
  if (!isPortableProjectName(result.packageName)) {
    result.status = ProjectScaffoldStatus::InvalidRequest;
    result.diagnostics.push_back(scaffoldDiagnostic(
        result.packageRoot, "GTI-B1500",
        "Package names must match [A-Za-z][A-Za-z0-9_-]* and cannot use a "
        "reserved portable device name; use --name to select another "
        "portable package name."));
    return result;
  }

  const ScaffoldEntryKind rootKind =
      inspectScaffoldEntry(result.packageRoot, error);
  if (rootKind == ScaffoldEntryKind::Failure) {
    result.status = ProjectScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        result.packageRoot, "GTI-B1504",
        "Failed to inspect the project destination: " + error.message() + "."));
    return result;
  }
  if (request.mode() == ProjectScaffoldMode::NewPackage &&
      rootKind != ScaffoldEntryKind::Missing) {
    result.status = ProjectScaffoldStatus::Conflict;
    result.diagnostics.push_back(scaffoldDiagnostic(
        result.packageRoot, "GTI-B1501",
        "Cannot create a new package because the destination already "
        "exists."));
    return result;
  }
  if (request.mode() == ProjectScaffoldMode::ExistingDirectory &&
      rootKind != ScaffoldEntryKind::Directory) {
    result.status = ProjectScaffoldStatus::Conflict;
    result.diagnostics.push_back(scaffoldDiagnostic(
        result.packageRoot, "GTI-B1502",
        rootKind == ScaffoldEntryKind::Missing
            ? "Cannot initialize a package because the destination does not "
              "exist."
            : "Cannot initialize a package because the destination is not a "
              "directory."));
    return result;
  }

  const std::filesystem::path manifest = result.packageRoot / "gti.toml";
  const std::filesystem::path sourceDirectory = result.packageRoot / "src";
  const std::filesystem::path source = sourceDirectory / "main.gti";
  const std::filesystem::path gitMetadata = result.packageRoot / ".git";
  const std::filesystem::path gitIgnore = result.packageRoot / ".gitignore";
  const ScaffoldEntryKind manifestKind = inspectScaffoldEntry(manifest, error);
  if (manifestKind == ScaffoldEntryKind::Failure) {
    result.status = ProjectScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        manifest, "GTI-B1504",
        "Failed to inspect the project manifest path: " + error.message() +
            "."));
    return result;
  }
  if (manifestKind != ScaffoldEntryKind::Missing) {
    result.status = ProjectScaffoldStatus::Conflict;
    result.diagnostics.push_back(scaffoldDiagnostic(
        manifest, "GTI-B1503", "A project manifest already exists."));
    return result;
  }

  if (request.git()) {
    const ScaffoldEntryKind gitMetadataKind =
        inspectScaffoldEntry(gitMetadata, error);
    if (gitMetadataKind == ScaffoldEntryKind::Failure) {
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitMetadata, "GTI-B1504",
          "Failed to inspect the Git metadata path: " + error.message() + "."));
      return result;
    }
    if (gitMetadataKind != ScaffoldEntryKind::Missing) {
      result.status = ProjectScaffoldStatus::Conflict;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitMetadata, "GTI-B1503",
          "Cannot initialize Git because a '.git' entry already exists."));
      return result;
    }

    const ScaffoldEntryKind gitIgnoreKind =
        inspectScaffoldEntry(gitIgnore, error);
    if (gitIgnoreKind == ScaffoldEntryKind::Failure) {
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitIgnore, "GTI-B1504",
          "Failed to inspect the Git ignore path: " + error.message() + "."));
      return result;
    }
    if (gitIgnoreKind != ScaffoldEntryKind::Missing) {
      result.status = ProjectScaffoldStatus::Conflict;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitIgnore, "GTI-B1503",
          "Cannot create the canonical GTI '.gitignore' because that entry "
          "already exists."));
      return result;
    }
  }

  const ScaffoldEntryKind sourceDirectoryKind =
      inspectScaffoldEntry(sourceDirectory, error);
  if (sourceDirectoryKind == ScaffoldEntryKind::Failure) {
    result.status = ProjectScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        sourceDirectory, "GTI-B1504",
        "Failed to inspect the source directory: " + error.message() + "."));
    return result;
  }
  if (sourceDirectoryKind != ScaffoldEntryKind::Missing &&
      sourceDirectoryKind != ScaffoldEntryKind::Directory) {
    result.status = ProjectScaffoldStatus::Conflict;
    result.diagnostics.push_back(scaffoldDiagnostic(
        sourceDirectory, "GTI-B1503",
        "Cannot scaffold the package because 'src' is not a directory."));
    return result;
  }

  ScaffoldEntryKind sourceKind = ScaffoldEntryKind::Missing;
  if (sourceDirectoryKind == ScaffoldEntryKind::Directory) {
    sourceKind = inspectScaffoldEntry(source, error);
    if (sourceKind == ScaffoldEntryKind::Failure) {
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          source, "GTI-B1504",
          "Failed to inspect the entry source: " + error.message() + "."));
      return result;
    }
    if (sourceKind != ScaffoldEntryKind::Missing &&
        sourceKind != ScaffoldEntryKind::File) {
      result.status = ProjectScaffoldStatus::Conflict;
      result.diagnostics.push_back(scaffoldDiagnostic(
          source, "GTI-B1503",
          "Cannot scaffold the package because 'src/main.gti' is not a "
          "regular file."));
      return result;
    }
  }

  const bool createdRoot = request.mode() == ProjectScaffoldMode::NewPackage;
  const bool createSourceDirectory =
      sourceDirectoryKind == ScaffoldEntryKind::Missing;
  if (createdRoot) {
    std::filesystem::create_directories(result.packageRoot, error);
    if (error) {
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          result.packageRoot, "GTI-B1504",
          "Failed to create the package directory: " + error.message() + "."));
      return result;
    }
  }
  if (createSourceDirectory) {
    std::filesystem::create_directory(sourceDirectory, error);
    if (error) {
      if (createdRoot) {
        std::error_code rollbackError;
        std::filesystem::remove_all(result.packageRoot, rollbackError);
      }
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          sourceDirectory, "GTI-B1504",
          "Failed to create the source directory: " + error.message() + "."));
      return result;
    }
  }

  bool manifestWriteAttempted = false;
  bool gitIgnoreWriteAttempted = false;
  bool createdGitMetadata = false;
  const auto rollback = [&] {
    std::error_code rollbackError;
    if (createdGitMetadata) {
      std::filesystem::remove_all(gitMetadata, rollbackError);
    }
    if (gitIgnoreWriteAttempted) {
      rollbackError.clear();
      std::filesystem::remove(gitIgnore, rollbackError);
    }
    if (manifestWriteAttempted) {
      rollbackError.clear();
      std::filesystem::remove(manifest, rollbackError);
    }
    if (createdRoot) {
      rollbackError.clear();
      std::filesystem::remove_all(result.packageRoot, rollbackError);
      return;
    }
    if (result.createdSource) {
      rollbackError.clear();
      std::filesystem::remove(source, rollbackError);
    }
    if (createSourceDirectory) {
      rollbackError.clear();
      std::filesystem::remove(sourceDirectory, rollbackError);
    }
  };

  if (sourceKind == ScaffoldEntryKind::Missing) {
    result.createdSource = true;
    if (!writeScaffoldFile(source, scaffoldMainSource)) {
      rollback();
      result.createdSource = false;
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          source, "GTI-B1504", "Failed to write the package entry source."));
      return result;
    }
  }

  manifestWriteAttempted = true;
  if (!writeScaffoldFile(manifest, scaffoldManifest(result.packageName))) {
    rollback();
    result.createdSource = false;
    result.status = ProjectScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        manifest, "GTI-B1504", "Failed to write the project manifest."));
    return result;
  }

  if (request.git()) {
    gitIgnoreWriteAttempted = true;
    if (!writeScaffoldFile(gitIgnore, scaffoldGitIgnore)) {
      rollback();
      result.createdSource = false;
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitIgnore, "GTI-B1504",
          "Failed to write the canonical GTI '.gitignore'."));
      return result;
    }
    result.createdGitIgnore = true;

    // Reserve the exact metadata directory before starting Git. A missing
    // entry observed during preflight is not ownership: another process may
    // have created it since, and rollback must never delete that entry.
    createdGitMetadata = std::filesystem::create_directory(gitMetadata, error);
    if (!createdGitMetadata) {
      const std::error_code reservationError = error;
      rollback();
      result.createdSource = false;
      result.createdGitIgnore = false;
      result.status = reservationError
                          ? ProjectScaffoldStatus::FilesystemFailure
                          : ProjectScaffoldStatus::Conflict;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitMetadata, reservationError ? "GTI-B1504" : "GTI-B1503",
          reservationError ? "Failed to reserve the Git metadata directory: " +
                                 reservationError.message() + "."
                           : "Cannot initialize Git because a '.git' entry "
                             "already exists."));
      return result;
    }
    const ProcessResult git =
        invokeProcess({request.git()->executable, "-C",
                       result.packageRoot.string(), "init", "--quiet"},
                      {.outputMode = ProcessOutputMode::Capture,
                       .captureSuccessfulOutput = false,
                       .description = "Git initialization"});
    if (!git.succeeded()) {
      rollback();
      result.createdSource = false;
      result.createdGitIgnore = false;
      result.status = ProjectScaffoldStatus::ToolFailure;
      result.diagnostics.push_back(
          scaffoldDiagnostic(result.packageRoot, "GTI-B1504",
                             "Failed to initialize the Git repository: " +
                                 processFailureDetail(git) + "."));
      return result;
    }

    const ScaffoldEntryKind initializedGitKind =
        inspectScaffoldEntry(gitMetadata, error);
    if (initializedGitKind == ScaffoldEntryKind::Failure) {
      rollback();
      result.createdSource = false;
      result.createdGitIgnore = false;
      result.status = ProjectScaffoldStatus::FilesystemFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitMetadata, "GTI-B1504",
          "Failed to inspect the initialized Git repository: " +
              error.message() + "."));
      return result;
    }
    if (initializedGitKind != ScaffoldEntryKind::Directory) {
      rollback();
      result.createdSource = false;
      result.createdGitIgnore = false;
      result.status = ProjectScaffoldStatus::ToolFailure;
      result.diagnostics.push_back(scaffoldDiagnostic(
          gitMetadata, "GTI-B1504",
          "Git reported success without creating repository metadata."));
      return result;
    }
    result.initializedGit = true;
  }

  result.status = ProjectScaffoldStatus::Success;
  return result;
}

FormatConfigScaffoldResult
scaffoldFormatConfig(const std::filesystem::path &destinationDirectory) {
  FormatConfigScaffoldResult result;
  if (destinationDirectory.empty()) {
    result.diagnostics.push_back(scaffoldDiagnostic(
        {}, "GTI-B1500", "A format configuration destination is required."));
    return result;
  }

  std::error_code error;
  std::filesystem::path destination =
      std::filesystem::absolute(destinationDirectory, error).lexically_normal();
  if (error) {
    result.status = FormatConfigScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        destinationDirectory, "GTI-B1504",
        "Failed to resolve the format configuration destination: " +
            error.message() + "."));
    return result;
  }
  if (destination.filename().empty() &&
      destination != destination.root_path()) {
    destination = destination.parent_path();
  }
  if (destination.empty() || destination == destination.root_path()) {
    result.status = FormatConfigScaffoldStatus::InvalidRequest;
    result.diagnostics.push_back(scaffoldDiagnostic(
        destination, "GTI-B1500",
        "Refusing to initialize format configuration at a filesystem root."));
    return result;
  }

  const ScaffoldEntryKind destinationKind =
      inspectScaffoldEntry(destination, error);
  if (destinationKind == ScaffoldEntryKind::Failure) {
    result.status = FormatConfigScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        destination, "GTI-B1504",
        "Failed to inspect the format configuration destination: " +
            error.message() + "."));
    return result;
  }
  if (destinationKind != ScaffoldEntryKind::Directory) {
    result.status = FormatConfigScaffoldStatus::Conflict;
    result.diagnostics.push_back(scaffoldDiagnostic(
        destination, "GTI-B1502",
        destinationKind == ScaffoldEntryKind::Missing
            ? "Cannot initialize format configuration because the destination "
              "does not exist."
            : "Cannot initialize format configuration because the destination "
              "is not a directory."));
    return result;
  }

  result.configPath = destination / ".gti-format";
  const ScaffoldEntryKind configKind =
      inspectScaffoldEntry(result.configPath, error);
  if (configKind == ScaffoldEntryKind::Failure) {
    result.status = FormatConfigScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(scaffoldDiagnostic(
        result.configPath, "GTI-B1504",
        "Failed to inspect the format configuration path: " + error.message() +
            "."));
    return result;
  }
  if (configKind != ScaffoldEntryKind::Missing) {
    result.status = FormatConfigScaffoldStatus::Conflict;
    result.diagnostics.push_back(
        scaffoldDiagnostic(result.configPath, "GTI-B1503",
                           "A .gti-format configuration already exists."));
    return result;
  }

  if (!writeScaffoldFile(result.configPath, defaultFormatConfig())) {
    std::error_code rollbackError;
    std::filesystem::remove(result.configPath, rollbackError);
    result.status = FormatConfigScaffoldStatus::FilesystemFailure;
    result.diagnostics.push_back(
        scaffoldDiagnostic(result.configPath, "GTI-B1504",
                           "Failed to write the format configuration."));
    return result;
  }

  result.status = FormatConfigScaffoldStatus::Success;
  return result;
}

namespace {

Diagnostic sourceFormatDiagnostic(const std::filesystem::path &path,
                                  std::string code, std::string message) {
  return projectDiagnostic(std::move(code), {path.string(), 0, 1, 1},
                           std::move(message));
}

// A directory walk formats `.gti` files and skips what a project does not
// own as source: hidden directories (version control, `.gti-toolchain`) and
// `build` output.
bool skippedFormatDirectory(const std::filesystem::path &directory) {
  const std::string name = directory.filename().string();
  return name.starts_with('.') || name == "build";
}

class SourceFormatRun {
public:
  explicit SourceFormatRun(SourceFormatMode mode) : mode(mode) {}

  void addPath(const std::filesystem::path &path) {
    std::error_code error;
    const std::filesystem::file_status status =
        std::filesystem::status(path, error);
    if (error && error != std::errc::no_such_file_or_directory) {
      filesystemFailure(path, "GTI-B2101",
                        "Cannot inspect '" + path.string() +
                            "': " + error.message() + ".");
      return;
    }
    if (status.type() == std::filesystem::file_type::not_found) {
      filesystemFailure(path, "GTI-B2100",
                        "Cannot format '" + path.string() +
                            "' because it does not exist.");
      return;
    }
    if (status.type() == std::filesystem::file_type::directory) {
      addDirectory(path);
      return;
    }
    if (status.type() != std::filesystem::file_type::regular) {
      filesystemFailure(path, "GTI-B2100",
                        "Cannot format '" + path.string() +
                            "' because it is not a file or directory.");
      return;
    }
    addFile(path);
  }

  void formatAll() {
    for (const Candidate &candidate : candidates) {
      formatFile(candidate);
    }
  }

  SourceFormatResult takeResult() { return std::move(result); }

private:
  struct Candidate {
    std::filesystem::path display;
    // The regular file to read and replace; a named symbolic link's target.
    std::filesystem::path file;
  };

  void filesystemFailure(const std::filesystem::path &path, std::string code,
                         std::string message) {
    result.filesystemFailure = true;
    result.diagnostics.push_back(
        sourceFormatDiagnostic(path, std::move(code), std::move(message)));
  }

  void addFile(const std::filesystem::path &path) {
    std::error_code error;
    std::filesystem::path file = path;
    if (std::filesystem::is_symlink(path, error)) {
      file = std::filesystem::canonical(path, error);
      if (error) {
        filesystemFailure(path, "GTI-B2101",
                          "Cannot resolve '" + path.string() +
                              "': " + error.message() + ".");
        return;
      }
    }
    const std::filesystem::path identity =
        std::filesystem::weakly_canonical(file, error);
    if (!seen.insert(error ? file.lexically_normal() : identity).second) {
      return;
    }
    candidates.push_back({.display = path.lexically_normal(), .file = file});
  }

  void addDirectory(const std::filesystem::path &directory) {
    std::vector<std::filesystem::path> files;
    std::error_code error;
    std::filesystem::recursive_directory_iterator entries(
        directory, std::filesystem::directory_options::none, error);
    const std::filesystem::recursive_directory_iterator end;
    while (!error && entries != end) {
      const std::filesystem::directory_entry &entry = *entries;
      std::error_code entryError;
      if (entry.is_symlink(entryError)) {
        // Neither files nor directories are followed through links: a walk
        // stays within the tree it was given and cannot revisit it.
      } else if (entry.is_directory(entryError)) {
        if (skippedFormatDirectory(entry.path())) {
          entries.disable_recursion_pending();
        }
      } else if (entry.is_regular_file(entryError) &&
                 entry.path().extension() == ".gti") {
        files.push_back(entry.path());
      }
      if (entryError) {
        filesystemFailure(entry.path(), "GTI-B2101",
                          "Cannot inspect '" + entry.path().string() +
                              "': " + entryError.message() + ".");
      }
      entries.increment(error);
    }
    if (error) {
      filesystemFailure(directory, "GTI-B2101",
                        "Cannot read directory '" + directory.string() +
                            "': " + error.message() + ".");
    }
    std::sort(files.begin(), files.end());
    for (const std::filesystem::path &file : files) {
      addFile(file);
    }
  }

  const FormatConfigResult &configFor(const std::filesystem::path &file) {
    std::error_code error;
    std::filesystem::path directory =
        std::filesystem::absolute(file, error).parent_path();
    if (error) {
      directory = file.parent_path();
    }
    const auto cached = configs.find(directory);
    if (cached != configs.end()) {
      return cached->second;
    }
    // With no editor, indentation starts from the GTI defaults that a
    // `.gti-format` IndentWidth or UseTab entry overrides.
    FormatConfigResult config = loadProjectFormatConfig(file, FormatOptions{});
    if (config.configPath &&
        reportedConfigs.insert(config.configPath->lexically_normal()).second) {
      for (const FormatConfigIssue &issue : config.issues) {
        result.configIssues.push_back({.configPath = *config.configPath,
                                       .line = issue.line,
                                       .message = issue.message});
      }
    }
    return configs.emplace(directory, std::move(config)).first->second;
  }

  void formatFile(const Candidate &candidate) {
    std::string source;
    {
      std::ifstream stream(candidate.file, std::ios::binary);
      if (stream) {
        source.assign(std::istreambuf_iterator<char>(stream),
                      std::istreambuf_iterator<char>());
      }
      if (!stream && !stream.eof()) {
        filesystemFailure(candidate.display, "GTI-B2101",
                          "Cannot read '" + candidate.display.string() + "'.");
        return;
      }
    }

    // Configuration is discovered from the path as named, as the editor
    // discovers it from the document it opened.
    const FormatConfigResult &config = configFor(candidate.display);
    FormatResult formatted =
        Formatter(config.options)
            .formatSource(source, candidate.display.string());
    if (!formatted.rejections.empty()) {
      result.sourceRejected = true;
      result.sources.set(candidate.display.string(), std::move(source));
      for (Diagnostic &diagnostic : formatted.rejections) {
        result.diagnostics.push_back(std::move(diagnostic));
      }
      return;
    }
    if (formatted.text == source) {
      ++result.formattedFiles;
      return;
    }
    if (mode == SourceFormatMode::Write &&
        !replaceFile(candidate, formatted.text)) {
      return;
    }
    ++result.formattedFiles;
    result.changedFiles.push_back(candidate.display);
  }

  // Writes beside the file and renames over it, so a reader never sees a
  // partial file and a failure leaves the original in place.
  bool replaceFile(const Candidate &candidate, std::string_view text) {
    const std::filesystem::path staged = stagedArtifactPath(candidate.file);
    TemporaryArtifact cleanup(staged, true);
    {
      std::ofstream stream(staged, std::ios::binary | std::ios::trunc);
      stream.write(text.data(), static_cast<std::streamsize>(text.size()));
      stream.close();
      if (!stream) {
        filesystemFailure(candidate.display, "GTI-B2102",
                          "Cannot write the formatted '" +
                              candidate.display.string() + "'.");
        return false;
      }
    }
    std::error_code error;
    const std::filesystem::perms permissions =
        std::filesystem::status(candidate.file, error).permissions();
    if (!error) {
      std::filesystem::permissions(
          staged, permissions, std::filesystem::perm_options::replace, error);
    }
    if (!error) {
      error = publishArtifact(staged, candidate.file).error;
    }
    if (error) {
      filesystemFailure(candidate.display, "GTI-B2102",
                        "Cannot replace '" + candidate.display.string() +
                            "': " + error.message() + ".");
      return false;
    }
    cleanup.keep();
    return true;
  }

  SourceFormatMode mode;
  SourceFormatResult result;
  std::vector<Candidate> candidates;
  std::set<std::filesystem::path> seen;
  std::map<std::filesystem::path, FormatConfigResult> configs;
  std::set<std::filesystem::path> reportedConfigs;
};

} // namespace

SourceFormatResult formatSourceFiles(const SourceFormatRequest &request) {
  SourceFormatRun run(request.mode);
  if (request.paths.empty()) {
    run.addPath(".");
  }
  for (const std::filesystem::path &path : request.paths) {
    run.addPath(path);
  }
  run.formatAll();
  return run.takeResult();
}

} // namespace lang::driver
