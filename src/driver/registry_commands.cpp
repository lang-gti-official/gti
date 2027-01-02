#include "gti/driver/artifact.h"
#include "gti/driver/manifest.h"
#include "gti/driver/process.h"
#include "gti/driver/registry.h"
#include "gti/driver/registry_shelf.h"
#include "gti/driver/workspace.h"
#include "manifest_source.h"
#include "package_license.h"
#include "registry_cache.h"
#define TOML_EXCEPTIONS 0
#include "toml.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <system_error>

namespace lang::driver {
namespace {
std::string read(const std::filesystem::path &path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(
          std::filesystem::symlink_status(path, error)) ||
      error || std::filesystem::file_size(path, error) > 64U * 1024U * 1024U ||
      error) {
    throw RegistryError("GTI-B1722",
                        "Cannot read a regular package source file safely.");
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    throw RegistryError("GTI-B1722", "Cannot open package source file.");
  }
  std::string text{std::istreambuf_iterator<char>(input), {}};
  if (input.bad()) {
    throw RegistryError("GTI-B1722",
                        "Cannot finish reading package source file.");
  }
  return text;
}
void write(const std::filesystem::path &path, std::string_view text) {
  std::ofstream output(path, std::ios::binary);
  output.write(text.data(), static_cast<std::streamsize>(text.size()));
  output.close();
  if (!output) {
    throw RegistryError("GTI-B1722",
                        "Cannot stage a package manifest or lockfile.");
  }
}
void fail(RegistryCommandResult &result, const std::filesystem::path &path,
          const RegistryError &error) {
  auto diagnostic = makeDiagnostic(error.code, DiagnosticPhase::Driver,
                                   {path.string(), 0, 1, 1}, error.what());
  if (!error.hint.empty()) {
    diagnostic.hints.push_back(error.hint);
  } else if (error.code == "GTI-B1713" &&
             std::string_view(error.what()).find("Shelf") !=
                 std::string_view::npos) {
    diagnostic.hints.push_back("Use gti login or GTI_SHELF_TOKEN and check "
                               "your Shelf publisher permissions.");
  } else if (error.code == "GTI-B1713") {
    diagnostic.hints.push_back(
        "Use `gti registry login <registry>` on macOS or set the configured "
        "token-env variable to a token with the required "
        "package permissions (GTI_REGISTRY_TOKEN for the default official "
        "registry); use `login --publish` to create a publishing token. "
        "Anonymous reads depend on server policy.");
  }
  result.diagnostics.push_back(std::move(diagnostic));
}
std::size_t offset(std::string_view text, toml::source_position position) {
  return detail::manifestSourceOffset(text, position.line, position.column);
}
std::string addText(std::string text, std::string_view alias,
                    std::string_view package, std::string_view requirement,
                    std::string_view registry) {
  auto parsed = toml::parse(text);
  if (!parsed) {
    throw RegistryError("GTI-B1000", "Cannot edit an invalid manifest.");
  }
  std::string value;
  if (registry == "official" && alias == package) {
    value = "\"" + std::string(requirement) + "\"";
  } else {
    toml::table node{{"version", std::string(requirement)},
                     {"registry", std::string(registry)},
                     {"package", std::string(package)}};
    node.is_inline(true);
    std::ostringstream output;
    output << node;
    value = output.str();
  }
  const auto entry = std::string(alias) + " = " + value;
  const auto *table = parsed.table()["dependencies"].as_table();
  if (table && table->is_inline()) {
    const auto end = offset(text, table->source().end);
    if (end == 0 || text[end - 1] != '}') {
      throw RegistryError("GTI-B1723",
                          "Cannot safely edit the inline dependencies table; "
                          "add the dependency explicitly.");
    }
    text.insert(end - 1, (table->empty() ? " " : ", ") + entry + " ");
    return text;
  }
  for (std::size_t start = 0; start < text.size();) {
    const auto newline = text.find('\n', start);
    const auto finish = newline == text.npos ? text.size() : newline;
    const auto line = std::string_view(text).substr(start, finish - start);
    auto header = toml::parse(line);
    if (header && header.table().size() == 1) {
      if (const auto *deps = header.table()["dependencies"].as_table();
          deps && deps->empty() && !deps->is_inline()) {
        text.insert(finish, "\n" + entry);
        return text;
      }
    }
    if (newline == text.npos) {
      break;
    }
    start = newline + 1;
  }
  // Dotted declarations keep implicit parent tables valid without redefining
  // an existing table and leave every unrelated byte/comment untouched.
  return "dependencies." + entry + "\n" + text;
}
std::string approvalText(std::string text,
                         const TransitiveBuildScriptApproval &approval) {
  constexpr std::string_view key = "allow-transitive-build-scripts";
  auto parsed = toml::parse(text);
  if (!parsed)
    throw RegistryError("GTI-B1000", "Cannot edit an invalid manifest.");

  toml::array resolved;
  for (const auto &source : approval.resolved)
    resolved.push_back(source);
  toml::table row{{"dependency", approval.dependency},
                  {"resolved", std::move(resolved)}};
  row.is_inline(true);
  std::ostringstream output;
  output << row;
  const auto entry = output.str();
  const auto *build = parsed.table()["build"].as_table();
  if (const auto *previous = build ? (*build)[key].as_array() : nullptr) {
    const auto begin = offset(text, previous->source().begin);
    if (begin >= text.size() || text[begin] != '[' ||
        std::any_of(previous->begin(), previous->end(), [](const auto &node) {
          return !node.as_table() || !node.as_table()->is_inline();
        }))
      throw RegistryError("GTI-B1723",
                          "Write transitive build-script approvals as an "
                          "array of inline tables before updating them.");
    for (const auto &node : *previous) {
      if ((*node.as_table())["dependency"].value<std::string>() !=
          approval.dependency)
        continue;
      const auto start = offset(text, node.source().begin);
      text.replace(start, offset(text, node.source().end) - start, entry);
      return text;
    }
    text.insert(begin + 1, entry + (previous->empty() ? "" : ", "));
    return text;
  }
  const std::string assignment = std::string(key) + " = [" + entry + "]";
  if (build && build->is_inline()) {
    const auto end = offset(text, build->source().end);
    if (end == 0 || text[end - 1] != '}')
      throw RegistryError("GTI-B1723",
                          "Cannot safely edit the inline build table.");
    text.insert(end - 1, (build->empty() ? " " : ", ") + assignment + " ");
    return text;
  }
  if (build) {
    const auto begin = offset(text, build->source().begin);
    const auto end = text.find('\n', begin);
    auto header = toml::parse(text.substr(begin, end - begin));
    if (header && header.table().size() == 1) {
      if (const auto *row = header.table()["build"].as_table();
          row && row->empty() && !row->is_inline()) {
        text.insert(end == text.npos ? text.size() : end, "\n" + assignment);
        return text;
      }
    }
  }
  return "build." + assignment + "\n" + text;
}

bool allowedDirectly(const ProjectBuildSettings &build,
                     const LockedBuildScriptRequest &request) {
  return std::all_of(request.scriptPackages.begin(),
                     request.scriptPackages.end(), [&](const auto &script) {
                       return std::find(build.allowedBuildScripts.begin(),
                                        build.allowedBuildScripts.end(),
                                        script) !=
                              build.allowedBuildScripts.end();
                     });
}
std::string carriedSummary(std::string_view alias) {
  return "Kept the build-script approval for '" + std::string(alias) +
         "'; its resolved scripts are unchanged.";
}
void publishManifest(const std::filesystem::path &path, std::string_view text) {
  const auto stage = stagedArtifactPath(path);
  TemporaryArtifact cleanup(stage, true);
  write(stage, text);
  if (!publishArtifact(stage, path).succeeded())
    throw RegistryError("GTI-B1722",
                        "Cannot publish the build-script approval.");
}

struct PublicationIssue {
  std::string field;
  std::string message;
  std::string hint{};
  std::optional<SourceSpan> declaration{};
  std::string code = "GTI-B1710";
};

std::vector<PackageArchiveEntry>
trackedFiles(const std::filesystem::path &root,
             const std::vector<std::string> &excluded) {
  const auto process = invokeProcess(
      {discoverGitExecutable(), "-c", "core.fsmonitor=false", "-C",
       root.string(), "ls-files", "--stage", "-z", "--", "."},
      {.captureSuccessfulOutput = true,
       .description = "package file inventory"});
  if (!process.succeeded()) {
    throw RegistryError("GTI-B1718",
                        "Publishing requires a Git-tracked package inventory; "
                        "add intended package files to Git before publishing.");
  }
  std::vector<PackageArchiveEntry> entries;
  std::size_t start = 0;
  std::size_t total = 0;
  while (start < process.output.size()) {
    const auto end = process.output.find('\0', start);
    if (end == process.output.npos) {
      throw RegistryError("GTI-B1718", "Malformed package file inventory.");
    }
    const auto record = process.output.substr(start, end - start);
    start = end + 1;
    const auto tab = record.find('\t');
    const bool executable = record.starts_with("100755 ");
    if (tab == record.npos || (!executable && !record.starts_with("100644 ")) ||
        tab < 2 || record.substr(tab - 2, 2) != " 0") {
      throw RegistryError("GTI-B1718",
                          "Package inventory contains a submodule, merge "
                          "conflict or unsupported file mode.");
    }
    const auto name = record.substr(tab + 1);
    // Exclude nested development packages before reading their contents.
    const auto portable = portableProjectNameKey(name);
    if (std::any_of(excluded.begin(), excluded.end(), [&](const auto &prefix) {
          return portable.starts_with(prefix);
        }))
      continue;
    const auto path = root / name;
    if (portable == "gti.lock")
      throw PublicationIssue{
          "",
          "The Git-tracked lockfile cannot be included in a package archive.",
          "Publish from a clean staging copy with gti.lock excluded from the "
          "Git index.",
          SourceSpan{path.string(), 0, 1, 1}, "GTI-B1718"};
    // Reject symlink parents as well as symlink leaf files.
    auto parent = path;
    while (parent != root && parent != parent.parent_path()) {
      std::error_code error;
      if (std::filesystem::is_symlink(
              std::filesystem::symlink_status(parent, error)) ||
          error) {
        throw RegistryError("GTI-B1718",
                            "Package inventory contains a symbolic link or "
                            "inaccessible entry.");
      }
      parent = parent.parent_path();
    }
    auto contents = read(path);
    total += contents.size() + name.size() + 13;
    if (entries.size() >= 10000 || total > 256U * 1024U * 1024U) {
      throw RegistryError(
          "GTI-B1718",
          "Package inventory exceeds the bootstrap archive limits.");
    }
    entries.push_back({name, std::move(contents), executable});
  }
  return entries;
}
} // namespace

RegistryCommandResult
addRegistryDependency(const std::filesystem::path &start,
                      std::string_view package, std::string_view requirement,
                      std::string_view registry,
                      const ReviewBuildScripts &reviewBuildScripts,
                      std::string_view requestedAlias) {
  RegistryCommandResult result;
  auto discovery = discoverProjectManifest(start);
  if (!discovery.succeeded()) {
    result.diagnostics = std::move(discovery.diagnostics);
    return result;
  }
  const auto path = *discovery.path;
  try {
    if (!validRegistryPackage(registry, package) ||
        !validRegistryName(registry) ||
        (!requirement.empty() &&
         !PackageVersionRequirement::parse(requirement) &&
         !validRegistryTag(requirement))) {
      throw RegistryError("GTI-B1710",
                          "Use a portable lowercase registry package name and "
                          "a valid SemVer requirement or package tag.");
    }
    const auto original = read(path);
    auto loaded = loadProjectManifest(path, original);
    result.sources = loaded.sources;
    if (!loaded.succeeded()) {
      result.diagnostics = std::move(loaded.diagnostics);
      return result;
    }
    std::string alias(requestedAlias.empty()
                          ? package.substr(package.find('/') + 1)
                          : requestedAlias);
    if (!validRegistryName(alias))
      throw RegistryError("GTI-B1710", "Invalid dependency alias.");
    std::replace(alias.begin(), alias.end(), '-', '_');
    if (alias == "std") {
      throw RegistryError("GTI-B1710",
                          "The dependency alias 'std' is reserved.");
    }
    const auto &dependencies = loaded.manifest->dependencies();
    const auto matchesSource = [&](const ProjectDependency &dependency) {
      return dependency.registry && dependency.registry->package == package &&
             dependency.registry->registry == registry;
    };
    auto existing = std::find_if(
        dependencies.begin(), dependencies.end(),
        [&](const auto &dependency) { return dependency.alias == alias; });
    if (reviewBuildScripts && requestedAlias.empty() &&
        existing == dependencies.end()) {
      existing =
          std::find_if(dependencies.begin(), dependencies.end(), matchesSource);
      if (existing != dependencies.end() &&
          std::find_if(std::next(existing), dependencies.end(),
                       matchesSource) != dependencies.end())
        throw RegistryError("GTI-B1723",
                            "Multiple dependency aliases name this registry "
                            "package; review the manifest before proceeding.");
    }
    const bool alreadyDeclared = existing != dependencies.end();
    if (alreadyDeclared) {
      if (!matchesSource(*existing) ||
          (!requirement.empty() &&
           existing->registry->requirement != requirement))
        throw RegistryError(
            "GTI-B1723",
            "Dependency alias already exists with another source or "
            "requirement; edit it explicitly rather than silently broadening "
            "it.");
      alias = existing->alias;
      result.summary =
          "Dependency '" + alias +
          "' is already declared; use `gti fetch` to materialize it.";
      if (!reviewBuildScripts)
        return result;
    }
    const auto proposed =
        alreadyDeclared
            ? original
            : addText(original, alias, package,
                      requirement.empty() ? "*" : requirement, registry);
    auto workspace = resolveProjectWorkspace(
        start, std::nullopt,
        {.requireLock = alreadyDeclared,
         .acquireRegistry = true,
         .materializeRegistry = true,
         .preferLatestRegistryPackage =
             alreadyDeclared
                 ? std::nullopt
                 : std::optional{RegistryPackageKey{std::string(registry),
                                                    std::string(package)}}},
        WorkspaceManifestOverlay{path, proposed});
    if (!workspace.succeeded()) {
      result.sources = std::move(workspace.sources);
      result.diagnostics = std::move(workspace.diagnostics);
      return result;
    }
    const auto lock = lockFromWorkspace(*workspace.workspace);
    const auto *chosen = lock.findRegistry(registry, package);
    if (!chosen) {
      throw RegistryError("GTI-B1716",
                          "No coherent package selection was produced.");
    }
    const auto finalRange =
        requirement.empty() ? "^" + chosen->version : std::string(requirement);
    auto final = alreadyDeclared
                     ? original
                     : addText(original, alias, package, finalRange, registry);
    const auto &selected = workspace.workspace->selectedPackage();
    const auto edge = std::find_if(
        selected.dependencies.begin(), selected.dependencies.end(),
        [&](const auto &dependency) { return dependency.alias == alias; });
    if (selected.manifest.path() != path || edge == selected.dependencies.end())
      throw RegistryError(
          "GTI-B1716",
          "The selected package does not own the proposed dependency.");
    const auto destination = dependencyLockPath(workspace.workspace->root());
    const auto request = lockedBuildScriptRequest(*workspace.workspace, *edge);
    const auto &build = loaded.manifest->build();
    const auto previous = std::find_if(
        build.transitiveBuildScriptApprovals.begin(),
        build.transitiveBuildScriptApprovals.end(),
        [&](const auto &entry) { return entry.dependency == alias; });
    const bool covered =
        request && previous != build.transitiveBuildScriptApprovals.end() &&
        buildScriptApprovalCovers(*previous, request->approval);
    // Unchanged scripts keep their approval; record the newly locked release.
    const bool refresh = covered && *previous != request->approval;
    const bool needsApproval =
        request && !covered && !allowedDirectly(build, *request);
    // Snapshot the existing lock while the user reviews the resolved graph.
    // Re-approval must still refer to the lock the resolver verified.
    std::optional<std::string> originalLock;
    if (std::filesystem::exists(std::filesystem::symlink_status(destination)))
      originalLock = read(destination);
    if (alreadyDeclared && (needsApproval || refresh)) {
      const auto current = loadDependencyLock(workspace.workspace->root());
      if (!originalLock || !current.succeeded() ||
          renderDependencyLock(current.lock) != renderDependencyLock(lock))
        throw RegistryError("GTI-B1723",
                            "gti.lock changed during resolution; retry the "
                            "build-script review.");
    }
    const bool approved =
        needsApproval && reviewBuildScripts &&
        reviewBuildScripts(request->approval,
                           previous ==
                                   build.transitiveBuildScriptApprovals.end()
                               ? nullptr
                               : &*previous);
    if (approved || refresh)
      final = approvalText(std::move(final), request->approval);
    if (alreadyDeclared && !approved && !refresh) {
      if (needsApproval)
        result.summary = "Dependency '" + alias +
                         "' is already declared. Its resolved scripts still "
                         "require approval.";
      return result;
    }
    const auto validation = loadProjectManifest(path, final);
    if (!validation.succeeded()) {
      result.sources = validation.sources;
      result.diagnostics = validation.diagnostics;
      return result;
    }
    if (read(path) != original) {
      throw RegistryError("GTI-B1723",
                          "gti.toml changed during resolution; no manifest "
                          "edit was applied. Retry after other edits finish.");
    }
    if ((originalLock && read(destination) != *originalLock) ||
        (!originalLock &&
         std::filesystem::exists(std::filesystem::symlink_status(destination))))
      throw RegistryError("GTI-B1723",
                          "gti.lock changed during resolution or review; "
                          "retry the package addition.");
    if (alreadyDeclared) {
      publishManifest(path, final);
      result.summary = approved ? "Approved the resolved scripts requested "
                                  "through '" +
                                      alias + "'."
                                : carriedSummary(alias);
      return result;
    }
    const auto manifestStage = stagedArtifactPath(path),
               lockStage = stagedArtifactPath(destination);
    TemporaryArtifact manifestCleanup(manifestStage, true),
        lockCleanup(lockStage, true);
    write(manifestStage, final);
    write(lockStage, renderDependencyLock(lock));
    // Stage both before publication. A crash between these two atomic renames
    // leaves a detectable stale lock, never an unchecked or half-written file.
    if (!publishArtifact(manifestStage, path).succeeded()) {
      throw RegistryError(
          "GTI-B1722",
          "Cannot publish gti.toml; the manifest was left unchanged.");
    }
    if (!publishArtifact(lockStage, destination).succeeded()) {
      const auto rollback = stagedArtifactPath(path);
      TemporaryArtifact cleanup(rollback, true);
      write(rollback, original);
      if (!publishArtifact(rollback, path).succeeded()) {
        throw RegistryError(
            "GTI-B1722", "Lock publication and manifest rollback failed; run "
                         "`gti fetch` to reconcile the declared dependency.");
      }
      throw RegistryError(
          "GTI-B1722",
          "Cannot publish gti.lock; the original manifest was restored.");
    }
    result.summary = "Added " + alias + " " + finalRange + " from " +
                     std::string(registry) + "; updated gti.toml and gti.lock.";
    if (approved)
      result.summary += " Approved its resolved build scripts.";
    else if (needsApproval)
      result.summary += " Build scripts require approval. Rerun `gti add " +
                        std::string(package) + " --registry " +
                        std::string(registry) +
                        "` in a terminal to review them.";
  } catch (const RegistryError &error) {
    fail(result, path, error);
  } catch (const std::filesystem::filesystem_error &) {
    fail(result, path,
         RegistryError("GTI-B1722",
                       "Cannot safely access project package files."));
  }
  return result;
}

RegistryCommandResult
reconcileBuildScriptApprovals(const ProjectWorkspace &workspace,
                              const ReviewBuildScripts &reviewBuildScripts) {
  RegistryCommandResult result;
  const auto &selected = workspace.selectedPackage();
  const auto path = selected.manifest.path();
  try {
    const auto original = read(path);
    auto loaded = loadProjectManifest(path, original);
    result.sources = loaded.sources;
    if (!loaded.succeeded()) {
      result.diagnostics = std::move(loaded.diagnostics);
      return result;
    }
    const auto &build = loaded.manifest->build();
    const auto &resolvedBuild = selected.manifest.build();
    if (build.transitiveBuildScriptApprovals !=
            resolvedBuild.transitiveBuildScriptApprovals ||
        build.allowedBuildScripts != resolvedBuild.allowedBuildScripts)
      throw RegistryError("GTI-B1723",
                          "gti.toml changed during resolution; rerun `gti "
                          "fetch` to review build-script approvals.");
    auto final = original;
    std::vector<std::string> notes;
    for (const auto &dependency : selected.dependencies) {
      const auto request = lockedBuildScriptRequest(workspace, dependency);
      if (!request)
        continue;
      const auto &approvals = build.transitiveBuildScriptApprovals;
      const auto previous = std::find_if(
          approvals.begin(), approvals.end(), [&](const auto &entry) {
            return entry.dependency == dependency.alias;
          });
      if (previous != approvals.end() &&
          buildScriptApprovalCovers(*previous, request->approval)) {
        if (*previous != request->approval) {
          final = approvalText(std::move(final), request->approval);
          notes.push_back(carriedSummary(dependency.alias));
        }
        continue;
      }
      if (allowedDirectly(build, *request))
        continue;
      if (reviewBuildScripts &&
          reviewBuildScripts(request->approval, previous == approvals.end()
                                                    ? nullptr
                                                    : &*previous)) {
        final = approvalText(std::move(final), request->approval);
        notes.push_back("Approved the resolved scripts requested through '" +
                        dependency.alias + "'.");
      } else {
        notes.push_back("Build scripts requested through '" + dependency.alias +
                        "' require approval; run `gti fetch` in a terminal "
                        "to review them.");
      }
    }
    if (final != original) {
      const auto validation = loadProjectManifest(path, final);
      if (!validation.succeeded()) {
        result.sources = validation.sources;
        result.diagnostics = validation.diagnostics;
        return result;
      }
      if (read(path) != original)
        throw RegistryError("GTI-B1723",
                            "gti.toml changed during review; no approval was "
                            "recorded. Rerun `gti fetch`.");
      publishManifest(path, final);
    }
    for (const auto &note : notes)
      result.summary += (result.summary.empty() ? "" : "\n") + note;
  } catch (const RegistryError &error) {
    fail(result, path, error);
  } catch (const std::filesystem::filesystem_error &) {
    fail(result, path,
         RegistryError("GTI-B1722",
                       "Cannot safely access project package files."));
  }
  return result;
}

RegistryCommandResult registryTagCommand(std::string_view registry,
                                         std::string_view package,
                                         std::string_view version,
                                         std::string_view tag) {
  RegistryCommandResult result;
  try {
    if (!validRegistryName(registry) || !validRegistryName(package) ||
        (!tag.empty() &&
         (!validRegistryTag(tag) || !parsePackageVersion(version))) ||
        (tag.empty() && !version.empty()))
      throw RegistryError(
          "GTI-B1710",
          "Use a valid registry package, exact version and tag name.");
    auto registries = configuredRegistries();
    auto &backend = registries->get(registry);
    if (tag.empty()) {
      for (const auto &[name, target] : backend.tags(package)) {
        if (!result.summary.empty())
          result.summary += "\n";
        result.summary += name + " " + target;
      }
      if (result.summary.empty())
        result.summary = "No package tags.";
    } else {
      auto metadata = backend.metadata(package, version);
      if (!metadata)
        throw RegistryError("GTI-B1711",
                            "Cannot tag an unpublished package version.");
      (void)parseRegistryMetadata(
          *metadata, {std::string(registry), std::string(package)}, version);
      backend.setTag(package, version, tag);
      result.summary = "Tagged " + std::string(package) + "@" +
                       std::string(version) + " as " + std::string(tag) + ".";
    }
  } catch (const RegistryError &error) {
    fail(result, "<registry>", error);
  }
  return result;
}

namespace {
void reportPublicationIssue(RegistryCommandResult &result,
                            const std::filesystem::path &path,
                            const PublicationIssue &issue) {
  SourceSpan span{path.string(), 0, 1, 1};
  if (issue.declaration)
    span = *issue.declaration;
  else if (const auto *source = result.sources.find(span.source)) {
    // Use the already loaded snapshot. Missing keys belong to the package
    // header, even when the manifest starts with an approval table.
    auto parsed = toml::parse(*source);
    if (parsed)
      if (const auto *table = parsed.table()["package"].as_table()) {
        const auto *field = table->get(issue.field);
        auto region = field ? field->source() : table->source();
        span.start = offset(*source, region.begin);
        span.end = field ? offset(*source, region.end) : span.start + 1;
        span.line = static_cast<int>(region.begin.line);
      }
  }
  auto diagnostic =
      makeDiagnostic(issue.code, DiagnosticPhase::Driver, span, issue.message);
  if (!issue.hint.empty())
    diagnostic.hints.push_back(issue.hint);
  result.diagnostics.push_back(std::move(diagnostic));
}

void checkPackageName(std::string_view registry, const std::string &name) {
  if (validRegistryName(name) && (registry != "shelf" || name.size() <= 63))
    return;
  auto lower = name;
  for (char &c : lower)
    if (c >= 'A' && c <= 'Z')
      c = char(c - 'A' + 'a');
  const auto limit = registry == "shelf" ? 63U : 64U;
  throw PublicationIssue{
      "name",
      std::string(registry == "shelf" ? "Shelf" : "Registry") +
          " package names must be lowercase and at most " +
          std::to_string(limit) + " characters. Found '" + name + "'.",
      lower.size() <= limit && validRegistryName(lower)
          ? "Use '" + lower + "' as the [package] name."
          : ""};
}
struct LocalPublication {
  RegistryDependency edge;
  std::string canonicalName;
  SourceSpan declaration;
};

// Edit only the archive snapshot. Dependencies may be inline, dotted or
// declared under their own headers, including in the build graph.
void stripLocalPaths(std::vector<PackageArchiveEntry> &entries,
                     const std::vector<LocalPublication> &locals) {
  if (locals.empty())
    return;
  auto entry =
      std::find_if(entries.begin(), entries.end(),
                   [](const auto &file) { return file.path == "gti.toml"; });
  if (entry == entries.end())
    throw RegistryError("GTI-B1718", "Track gti.toml before packaging.");
  auto parsed = toml::parse(entry->contents);
  if (!parsed)
    throw RegistryError("GTI-B1718", "Invalid package manifest.");
  for (const auto &local : locals) {
    const auto &edge = local.edge;
    auto *table = parsed
                      .table()[edge.build ? "build-dependencies"
                                          : "dependencies"][edge.alias]
                      .as_table();
    if (!table || !table->erase("path"))
      throw RegistryError("GTI-B1718",
                          "Dependency changed while staging the package.");
  }
  std::ostringstream output;
  output << parsed.table() << '\n';
  entry->contents = output.str();
}

struct PreparedPackage {
  RegistryPackageMetadata metadata;
  std::string archive;
  std::string metadataText;
  std::size_t files;
  std::vector<LocalPublication> locals;
};

// Resolve as a fresh consumer, without the developer's lock or path overrides.
void verifyPublishedSources(const PreparedPackage &package,
                            RegistryProvider &registries) {
  if (package.locals.empty())
    return;
  const auto selected = resolveRegistryPackages(
      package.metadata.dependencies, {}, registries, false, false, std::nullopt,
      {package.metadata.name});
  std::set<RegistryPackageKey> checked;
  for (const auto &local : package.locals) {
    const auto &key = local.edge.key;
    const auto &release = selected.at(key).metadata;
    if (release.name != local.canonicalName)
      throw PublicationIssue{"",
                             "Registry dependency '" + key.identity() +
                                 "' provides '" + release.name +
                                 "', but path dependency '" + local.edge.alias +
                                 "' provides '" + local.canonicalName + "'.",
                             {},
                             local.declaration};
    if (!checked.insert(key).second)
      continue;
    auto archive = registries.get(key.registry)
                       .archive(key.package, release.version, release.archive);
    if (packageChecksum(archive) != release.checksum)
      throw RegistryError("GTI-B1714", "Archive checksum mismatch for " +
                                           key.identity() + ".");
    detail::validateRegistryArchive(archive, release);
  }
}
PreparedPackage preparePackage(const ProjectManifest &manifest,
                               std::string_view registry,
                               std::string_view publicName) {
  const auto name =
      publicName.empty() ? manifest.package().name : std::string(publicName);
  if (publicName.empty())
    checkPackageName(registry, name);
  if (!validRegistryPackage(registry, name) || !validRegistryName(registry) ||
      !parsePackageVersion(manifest.package().version) ||
      manifest.workspace()) {
    throw RegistryError(
        "GTI-B1710",
        "Publish one package with a portable lowercase registry name and a "
        "complete SemVer version (not a workspace root).");
  }
  const auto &package = manifest.package();
  if (!package.description ||
      !detail::nonblankPackageText(*package.description)) {
    throw PublicationIssue{
        "description",
        "Publishing requires a non-empty [package] description."};
  }
  if (!package.license && !package.licenseFile) {
    throw PublicationIssue{"license",
                           "Publishing requires [package] license (an SPDX "
                           "expression) or license-file."};
  }
  if (package.licenseFile &&
      !detail::validPackageLicenseFile(*package.licenseFile)) {
    throw PublicationIssue{
        "license-file", "Package license-file must be a relative file path "
                        "inside the package, without '.' or '..' components."};
  }
  if (package.license && !detail::PackageLicenseParser(
                              *package.license, package.licenseFile.has_value())
                              .valid()) {
    throw PublicationIssue{"license",
                           "Package license must be a valid SPDX expression "
                           "using SPDX License List 3.29.0 identifiers; custom "
                           "LicenseRef identifiers also require license-file."};
  }
  RegistryPackageMetadata metadata{.key = {std::string(registry), name},
                                   .name = manifest.package().name,
                                   .version = manifest.package().version,
                                   .description = package.description,
                                   .license = package.license,
                                   .licenseFile = package.licenseFile};
  if (!manifest.buildDependencies().empty() && package.buildScript &&
      !package.buildScript->source)
    throw PublicationIssue{"",
                           "Only a GTI build program (source) can import "
                           "[build-dependencies], not a command.",
                           {},
                           manifest.buildDependencies().front().declaration};
  std::vector<LocalPublication> locals;
  std::vector<std::string> excluded;
  for (bool build : {false, true})
    for (const auto &dep :
         build ? manifest.buildDependencies() : manifest.dependencies()) {
      const auto &source = dep.registry ? dep.registry : dep.publishRegistry;
      if (!source)
        throw PublicationIssue{
            "", "Published packages require registry-only dependencies.",
            dep.git ? "Replace the Git source with a registry requirement."
                    : "Keep 'path' and add a 'version' requirement for the "
                      "published package.",
            dep.declaration};
      if (metadata.dependencies.size() >= 256)
        throw PublicationIssue{"",
                               "Published packages support at most 256 "
                               "ordinary and build dependencies combined.",
                               {},
                               dep.declaration};
      metadata.dependencies.push_back({dep.alias,
                                       {source->registry, source->package},
                                       source->requirement,
                                       build});
      if (!dep.publishRegistry)
        continue;
      if (dep.packageRoot == manifest.packageRoot())
        throw PublicationIssue{
            "", "A package cannot depend on itself.", {}, dep.declaration};
      const auto local = loadProjectManifest(dep.packageRoot / "gti.toml");
      if (!local.succeeded() ||
          local.manifest->packageRoot() != dep.packageRoot)
        throw PublicationIssue{
            "",
            "Cannot validate the local manifest of path dependency '" +
                dep.alias + "'.",
            {},
            dep.declaration};
      if (auto issue = dep.localVersionError(local.manifest->package()))
        throw PublicationIssue{"", *issue, {}, dep.declaration};
      locals.push_back({metadata.dependencies.back(),
                        local.manifest->package().name, dep.declaration});
      const auto relative =
          dep.packageRoot.lexically_relative(manifest.packageRoot());
      if (!relative.empty() && *relative.begin() != "..")
        excluded.push_back(portableProjectNameKey(relative.generic_string()) +
                           "/");
    }
  auto entries = trackedFiles(manifest.packageRoot(), excluded);
  stripLocalPaths(entries, locals);
  if (package.licenseFile &&
      std::none_of(entries.begin(), entries.end(), [&](const auto &entry) {
        return entry.path == *package.licenseFile &&
               detail::nonblankPackageText(entry.contents);
      })) {
    throw PublicationIssue{"license-file",
                           "Package license-file must name a non-empty "
                           "Git-tracked regular file included in the archive."};
  }
  const auto count = entries.size();
  auto archive = encodePackageArchive(std::move(entries));
  detail::validateRegistryArchive(archive, metadata);
  metadata.checksum = packageChecksum(archive);
  const auto text = renderRegistryMetadata(metadata);
  (void)parseRegistryMetadata(text, metadata.key, metadata.version);
  return {std::move(metadata), std::move(archive), text, count,
          std::move(locals)};
}
} // namespace

namespace {
struct PublicationTree {
  std::filesystem::path root = temporaryArtifactPath("publish-check", ".dir");
  PublicationTree() {
    std::error_code error;
    if (!std::filesystem::create_directory(root, error))
      throw RegistryError("GTI-B1722",
                          "Cannot create temporary package directory.");
  }
  ~PublicationTree() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
  void extract(const std::vector<PackageArchiveEntry> &entries) const {
    for (const auto &entry : entries) {
      const auto target = root / entry.path;
      std::error_code error;
      std::filesystem::create_directories(target.parent_path(), error);
      if (error)
        throw RegistryError("GTI-B1722",
                            "Cannot extract package for verification.");
      write(target, entry.contents);
    }
  }
};
} // namespace

RegistryCommandResult
publishRegistryPackage(const std::filesystem::path &start,
                       std::string_view registry, std::string_view publicName,
                       bool dryRun, const std::vector<std::string> &tags,
                       std::string_view publisher, bool publicVisibility,
                       const std::function<bool(std::string_view)> &confirm) {
  RegistryCommandResult result;
  auto discovery = discoverProjectManifest(start);
  if (!discovery.succeeded()) {
    result.diagnostics = std::move(discovery.diagnostics);
    return result;
  }
  const auto path = *discovery.path;
  try {
    for (const auto &tag : tags)
      if (!validRegistryTag(tag))
        throw RegistryError("GTI-B1710",
                            "Invalid package tag '" + tag +
                                "'. Use a letter followed by letters, digits, "
                                "'.', '-' or '_' (up to 64 characters).");
    auto loaded = loadProjectManifest(path);
    result.sources = loaded.sources;
    if (!loaded.succeeded()) {
      result.diagnostics = std::move(loaded.diagnostics);
      return result;
    }
    std::string qualified(publicName);
    if (registry == "shelf") {
      if (!tags.empty())
        throw RegistryError("GTI-B1710", "Shelf does not yet support tags.");
      checkPackageName(registry, loaded.manifest->package().name);
      if (!publisher.empty()) {
        if (!qualified.empty() || !validRegistryName(publisher) ||
            publisher.size() > 63)
          throw RegistryError("GTI-B1710",
                              "Use one lowercase publisher slug of at most 63 "
                              "characters with --publisher, without --name.");
        qualified =
            std::string(publisher) + "/" + loaded.manifest->package().name;
      }
      if (!validRegistryPackage(registry, qualified) ||
          qualified.substr(qualified.find('/') + 1) !=
              loaded.manifest->package().name)
        throw RegistryError("GTI-B1710",
                            "Specify --publisher <organization> or --name "
                            "<organization>/<manifest-name> for Shelf.");
    }
    auto prepared = preparePackage(*loaded.manifest, registry, qualified);
    const auto &metadata = prepared.metadata;
    const auto &archive = prepared.archive;
    const auto &text = prepared.metadataText;
    const auto &name = metadata.key.package;
    const auto files = prepared.files;
    std::string preview;
    if (registry == "shelf") {
      preview = "Shelf " + name + "@" + metadata.version +
                (publicVisibility ? " (public)" : " (private)") + ", " +
                std::to_string(archive.size()) + " bytes, " +
                metadata.checksum + "\n";
      const auto entries = decodePackageArchive(archive);
      PublicationTree tree;
      tree.extract(entries);
      // The lock is a local resolution input, never part of the release.
      if (!metadata.dependencies.empty()) {
        const auto lock = path.parent_path() / "gti.lock";
        std::error_code error;
        if (std::filesystem::exists(lock, error))
          write(tree.root / "gti.lock", read(lock));
      }
      auto checked = detail::checkPublicationSources(tree.root);
      if (!checked.succeeded()) {
        // Preserve the checked bytes while pointing the editor at the
        // author's files, not a staging directory that is about to vanish.
        std::error_code pathError;
        const auto staged = std::filesystem::canonical(tree.root, pathError);
        const auto remap = [&](SourceSpan &span) {
          auto relative =
              std::filesystem::path(span.source)
                  .lexically_relative(pathError ? tree.root : staged);
          if (relative.empty() || *relative.begin() == "..")
            return;
          auto local = (path.parent_path() / relative).string();
          if (const auto *bytes = checked.sources.find(span.source);
              bytes && !checked.sources.find(local))
            checked.sources.set(local, *bytes);
          span.source = std::move(local);
        };
        for (auto &diagnostic : checked.diagnostics) {
          remap(diagnostic.primary);
          for (auto &note : diagnostic.related)
            remap(note.span);
          for (auto &fix : diagnostic.fixes)
            remap(fix.span);
          if (diagnostic.code == "GTI-I0012")
            diagnostic.hints.push_back(
                "Check the Git-tracked archive. Shelf publication does not run "
                "build scripts to generate imports.");
        }
        return checked;
      }
      for (const auto &entry : entries) {
        preview += "  ";
        for (unsigned char c : entry.path)
          preview += c < 32 || c == 127 ? '?' : static_cast<char>(c);
        preview += "\n";
      }
      if (!dryRun && (!confirm || !confirm(preview)))
        throw RegistryError("GTI-B1710",
                            "Publication cancelled. Nothing uploaded.");
    }
    if (dryRun) {
      result.summary = preview + "Validated " + name + "@" + metadata.version +
                       " (" + std::to_string(files) + " tracked files, " +
                       std::to_string(archive.size()) + " archive bytes, " +
                       metadata.checksum + "); nothing uploaded.";
      if (!prepared.locals.empty())
        result.summary += "\nLocal paths were removed. Registry availability "
                          "is checked on upload.";
    } else {
      auto registries = configuredRegistries();
      verifyPublishedSources(prepared, *registries);
      auto &backend = registries->get(registry);
      if (registry == "shelf")
        publishShelf(backend, name, metadata.version, archive, text,
                     publicVisibility);
      else
        backend.publish(name, metadata.version, archive, text);
      result.summary = "Published " + name + "@" + metadata.version + " to " +
                       std::string(registry) + " (" + metadata.checksum + ").";
      for (const auto &tag : tags) {
        try {
          registries->get(registry).setTag(name, metadata.version, tag);
          result.summary += "\nTagged as " + tag + ".";
        } catch (const RegistryError &error) {
          throw RegistryError(error.code,
                              result.summary +
                                  " Tag update failed. Retry remaining tags "
                                  "with `gti tag add " +
                                  name + "@" + metadata.version + " " + tag +
                                  " --registry " + std::string(registry) +
                                  "`. " + error.what());
        }
      }
    }
  } catch (const PublicationIssue &issue) {
    reportPublicationIssue(result, path, issue);
  } catch (const RegistryError &error) {
    fail(result, path, error);
  } catch (const std::filesystem::filesystem_error &) {
    fail(result, path,
         RegistryError("GTI-B1722",
                       "Cannot safely read the package inventory."));
  }
  return result;
}

RegistryCommandResult packageLocal(const std::filesystem::path &start,
                                   const std::filesystem::path &output) {
  RegistryCommandResult result;
  auto discovery = discoverProjectManifest(start);
  if (!discovery.succeeded()) {
    result.diagnostics = std::move(discovery.diagnostics);
    return result;
  }
  const auto manifestPath = *discovery.path;
  try {
    auto loaded = loadProjectManifest(manifestPath);
    result.sources = loaded.sources;
    if (!loaded.succeeded()) {
      result.diagnostics = std::move(loaded.diagnostics);
      return result;
    }
    const auto &manifest = *loaded.manifest;
    auto prepared = preparePackage(manifest, "official", {});
    const auto &bytes = prepared.archive;
    const auto &checksum = prepared.metadata.checksum;
    const auto destination =
        output.empty() ? manifest.packageRoot() / "build" /
                             (manifest.package().name + "-" +
                              manifest.package().version + ".gtipkg")
                       : (output.is_absolute() ? output : start / output);
    std::error_code error;
    const auto status = std::filesystem::symlink_status(destination, error);
    if (error && error != std::errc::no_such_file_or_directory)
      throw RegistryError("GTI-B1722", "Cannot inspect package output path.");
    if (std::filesystem::exists(status))
      throw RegistryError("GTI-B1722",
                          "Package output already exists; choose a new path.");
    if (output.empty()) {
      const auto build = destination.parent_path();
      error.clear();
      const auto buildStatus = std::filesystem::symlink_status(build, error);
      if (error && error != std::errc::no_such_file_or_directory)
        throw RegistryError("GTI-B1722",
                            "Cannot inspect package build directory.");
      if (std::filesystem::is_symlink(buildStatus) ||
          (std::filesystem::exists(buildStatus) &&
           !std::filesystem::is_directory(buildStatus)))
        throw RegistryError(
            "GTI-B1722",
            "Package build directory is not an ordinary directory.");
      error.clear();
      if (!std::filesystem::exists(buildStatus) &&
          !std::filesystem::create_directory(build, error))
        throw RegistryError("GTI-B1722",
                            "Cannot create package build directory.");
      if (error)
        throw RegistryError("GTI-B1722",
                            "Cannot create package build directory.");
    }
    const auto staged = stagedArtifactPath(destination);
    TemporaryArtifact cleanup(staged, true);
    write(staged, bytes);
    // A hard link publishes without replacing an output that appeared late.
    error.clear();
    std::filesystem::create_hard_link(staged, destination, error);
    if (error)
      throw RegistryError(
          "GTI-B1722",
          "Cannot publish package archive without replacing an existing path.");
    result.summary = "Packaged " + manifest.package().name + "@" +
                     manifest.package().version + " to " +
                     destination.string() + " (" + checksum + ").";
  } catch (const PublicationIssue &issue) {
    reportPublicationIssue(result, manifestPath, issue);
  } catch (const RegistryError &error) {
    fail(result, manifestPath, error);
  } catch (const std::filesystem::filesystem_error &) {
    fail(result, manifestPath,
         RegistryError("GTI-B1722", "Cannot safely write package archive."));
  }
  return result;
}

RegistryCommandResult inspectLocalPackage(const std::filesystem::path &archive,
                                          bool verify) {
  RegistryCommandResult result;
  try {
    std::error_code error;
    if (!std::filesystem::is_regular_file(
            std::filesystem::symlink_status(archive, error)) ||
        error)
      throw RegistryError("GTI-B1718",
                          "Cannot read a regular package archive safely.");
    const auto size = std::filesystem::file_size(archive, error);
    if (error || size > 256U * 1024U * 1024U)
      throw RegistryError("GTI-B1718", "Invalid package archive size.");
    std::ifstream input(archive, std::ios::binary);
    if (!input)
      throw RegistryError("GTI-B1718", "Cannot open package archive.");
    std::string bytes(size, '\0');
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        input.peek() != std::char_traits<char>::eof() || input.bad())
      throw RegistryError("GTI-B1718",
                          "Cannot finish reading package archive.");
    const auto entries = decodePackageArchive(bytes);
    const auto manifest =
        std::find_if(entries.begin(), entries.end(), [](const auto &entry) {
          return entry.path == "gti.toml";
        });
    const auto checksum = packageChecksum(bytes);
    if (!verify) {
      std::string identity = "unknown";
      auto parsed = toml::parse(manifest->contents);
      if (parsed) {
        if (const auto *package = parsed.table()["package"].as_table()) {
          const auto name = (*package)["name"].value<std::string>();
          const auto version = (*package)["version"].value<std::string>();
          if (name && version && validRegistryName(*name) &&
              parsePackageVersion(*version))
            identity = *name + "@" + *version;
        }
      }
      result.summary =
          "Package archive: " + archive.string() + "\n" +
          "Identity: " + identity + "\n" + "Format: " +
          std::string(bytes.starts_with("GTIPKG2\n") ? "GTIPKG2" : "GTIPKG1") +
          "\nFiles: " + std::to_string(entries.size()) +
          "\nBytes: " + std::to_string(bytes.size()) +
          "\nChecksum: " + checksum;
      for (const auto &entry : entries)
        result.summary +=
            "\n" + entry.path + (entry.executable ? " (executable)" : "");
      return result;
    }
    PublicationTree tree;
    tree.extract(entries);
    const auto &root = tree.root;
    auto loaded = loadProjectManifest(root / manifest->path);
    if (!loaded.succeeded())
      throw RegistryError("GTI-B1714",
                          "Archive manifest is invalid after relocation.");
    const auto &project = *loaded.manifest;
    const bool currentFormat = bytes.starts_with("GTIPKG2\n");
    if (project.workspace() || !validRegistryName(project.package().name) ||
        !parsePackageVersion(project.package().version) ||
        (currentFormat &&
         (!project.package().description ||
          !detail::nonblankPackageText(*project.package().description) ||
          (!project.package().license && !project.package().licenseFile))) ||
        (project.package().licenseFile &&
         !detail::validPackageLicenseFile(*project.package().licenseFile)) ||
        (project.package().license &&
         !detail::PackageLicenseParser(
              *project.package().license,
              project.package().licenseFile.has_value())
              .valid()))
      throw RegistryError("GTI-B1714",
                          "Archive manifest is not a publishable package.");
    RegistryPackageMetadata metadata{
        .key = {"official", project.package().name},
        .name = project.package().name,
        .version = project.package().version,
        .description = project.package().description,
        .license = project.package().license,
        .licenseFile = project.package().licenseFile};
    for (bool build : {false, true})
      for (const auto &dep :
           build ? project.buildDependencies() : project.dependencies()) {
        if (!dep.registry)
          throw RegistryError("GTI-B1714",
                              "Archive contains a non-registry dependency.");
        metadata.dependencies.push_back(
            {dep.alias,
             {dep.registry->registry, dep.registry->package},
             dep.registry->requirement,
             build});
      }
    detail::validateRegistryManifest(root, metadata);
    result.summary =
        "Verified " + project.package().name + "@" + project.package().version +
        " (" + std::to_string(entries.size()) + " files, " + checksum + ").";
  } catch (const RegistryError &error) {
    fail(result, archive, error);
  } catch (const std::filesystem::filesystem_error &) {
    fail(result, archive,
         RegistryError("GTI-B1722", "Cannot safely inspect package archive."));
  }
  return result;
}
} // namespace lang::driver
