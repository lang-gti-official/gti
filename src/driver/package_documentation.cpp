#include "gti/driver/package_documentation.h"
#include "registry_cache.h"

#include "gti/driver/artifact.h"
#include "gti/driver/native_toolchain.h"
#include "gti/driver/project_facts.h"

#include "../compiler/source_text.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

namespace lang::driver {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view manifestName = ".gti-doc-manifest";
constexpr std::string_view manifestHeader = "gti-doc-manifest 1";
constexpr std::string_view stagingName = ".gti-doc-staging";
constexpr std::uintmax_t readmeLimit = 1024 * 1024;
constexpr std::uintmax_t manifestLimit = 64 * 1024 * 1024;

[[nodiscard]] std::optional<std::string> readRegularFile(const fs::path &path,
                                                         std::uintmax_t limit) {
  std::error_code error;
  if (!fs::is_regular_file(fs::symlink_status(path, error)) || error)
    return std::nullopt;
  const std::uintmax_t size = fs::file_size(path, error);
  if (error || size > limit)
    return std::nullopt;
  std::ifstream input(path, std::ios::binary);
  std::string contents{std::istreambuf_iterator<char>(input), {}};
  if (input.bad() || contents.size() > limit)
    return std::nullopt;
  return contents;
}

// Manifest and README text never passes the lexer, so it may hold bytes that
// no UTF-8 document can contain.
[[nodiscard]] std::string validUtf8(std::string text) {
  if (!source_text::firstInvalidUtf8(text))
    return text;
  std::string result;
  for (std::size_t offset = 0; offset < text.size();) {
    const auto scalar = source_text::decodeUtf8(text, offset);
    if (scalar.valid)
      result.append(text, offset, scalar.length);
    else
      result += "\xEF\xBF\xBD";
    offset += scalar.valid ? scalar.length : 1;
  }
  return result;
}

struct AnalyzedRoot {
  fs::path entry;
  std::optional<std::string> source;
  std::optional<DocumentationProgram> program;
  std::optional<std::string> target;
};

[[nodiscard]] std::vector<AnalyzedRoot>
documentationRoots(const ProjectFacts &facts, const PackageSourceRoot &owner) {
  const ProjectFactsPackage &selected = facts.selectedPackage();
  std::vector<AnalyzedRoot> roots;
  std::set<std::string> modules;
  for (const auto &[name, path] : owner.modules)
    modules.insert(name);
  if (!modules.empty()) {
    AnalyzedRoot consumer{.entry = selected.sourceRoot /
                                   "__gti_documentation_consumer__.gti",
                          .source = std::string()};
    for (const std::string &name : modules)
      *consumer.source += "import " + name + ";\n";
    roots.push_back(std::move(consumer));
  }
  const auto isModule = [&](const fs::path &path) {
    return std::any_of(
        owner.modules.begin(), owner.modules.end(),
        [&](const auto &module) { return module.second == path; });
  };
  for (const ProjectFactsTarget &target : facts.targets())
    if (target.kind == ProjectTargetKind::Executable && !isModule(target.root))
      roots.push_back({.entry = target.root,
                       .program = DocumentationProgram{.name = target.name},
                       .target = target.name});
  if (!roots.empty())
    return roots;
  for (const ProjectFactsTarget &target : facts.targets())
    if (target.kind != ProjectTargetKind::Test)
      return {{.entry = target.root,
               .program = DocumentationProgram{.name = target.name,
                                               .executable = false},
               .target = target.name}};
  std::error_code error;
  for (const std::string_view name : {"lib.gti", "main.gti"})
    if (fs::is_regular_file(selected.sourceRoot / name, error))
      return {{.entry = selected.sourceRoot / name,
               .program = DocumentationProgram{
                   .name = selected.name, .executable = name == "main.gti"}}};
  return {};
}

[[nodiscard]] std::vector<DocumentationPackage>
documentedPackages(const ProjectFacts &facts, const DocumentationIndex &index) {
  const ProjectFactsPackage &selected = facts.selectedPackage();
  std::set<std::string> documented{selected.identity};
  for (const DocumentationModule &module : index.modules)
    documented.insert(module.packageIdentity);
  std::vector<DocumentationPackage> packages;
  for (const ProjectFactsPackage &package : facts.packages()) {
    if (!documented.contains(package.identity))
      continue;
    DocumentationPackage entry{.identity = package.identity,
                               .name = package.name,
                               .version = package.version,
                               .description = validUtf8(package.description),
                               .license = validUtf8(package.license),
                               .selected =
                                   package.identity == selected.identity};
    if (entry.selected)
      entry.readmeMarkdown = validUtf8(
          readRegularFile(package.packageRoot / "README.md", readmeLimit)
              .value_or(""));
    for (const ProjectFactsDependency &dependency : package.dependencies)
      entry.dependencies.push_back(dependency.targetIdentity);
    std::sort(entry.dependencies.begin(), entry.dependencies.end());
    packages.push_back(std::move(entry));
  }
  std::sort(
      packages.begin(), packages.end(),
      [](const DocumentationPackage &left, const DocumentationPackage &right) {
        return std::pair(!left.selected, left.identity) <
               std::pair(!right.selected, right.identity);
      });
  return packages;
}

// A path this tool may have generated: relative, normal, and free of any
// spelling another platform reads as a root or parent.
[[nodiscard]] bool isSitePath(std::string_view path) {
  if (path.empty() || path.front() == '/' || path.back() == '/' ||
      path.front() == '.')
    return false;
  for (const unsigned char character : path)
    if (character < 0x20U || character == '\\' || character == ':')
      return false;
  for (std::size_t start = 0; start <= path.size();) {
    const std::size_t end = std::min(path.find('/', start), path.size());
    const std::string_view part = path.substr(start, end - start);
    if (part.empty() || part == "." || part == "..")
      return false;
    start = end + 1;
  }
  return true;
}

// Whether every directory between the site root and `path` is a real directory
// (or, when `create` is set, could be made one) rather than a link elsewhere.
[[nodiscard]] bool hasOwnParents(const fs::path &root, const fs::path &path,
                                 bool create) {
  fs::path directory = root;
  for (const fs::path &part : path.parent_path()) {
    directory /= part;
    std::error_code error;
    const fs::file_status status = fs::symlink_status(directory, error);
    if (fs::is_directory(status))
      continue;
    if (!create || fs::exists(status) ||
        !fs::create_directory(directory, error) || error)
      return false;
  }
  return true;
}

[[nodiscard]] std::optional<std::set<std::string>>
readManifest(const fs::path &root) {
  const auto contents = readRegularFile(root / manifestName, manifestLimit);
  if (!contents || !contents->starts_with(std::string(manifestHeader) + '\n'))
    return std::nullopt;
  std::set<std::string> files;
  for (std::size_t start = manifestHeader.size() + 1;
       start < contents->size();) {
    const std::size_t end =
        std::min(contents->find('\n', start), contents->size());
    std::string path = contents->substr(start, end - start);
    if (isSitePath(path))
      files.insert(std::move(path));
    start = end + 1;
  }
  return files;
}

[[nodiscard]] bool publishFile(const fs::path &path,
                               std::string_view contents) {
  const fs::path staged = stagedArtifactPath(path);
  const TemporaryArtifact cleanup(staged, true);
  return writeArtifact(staged, contents) == ArtifactWriteStatus::Success &&
         publishArtifact(staged, path).succeeded();
}

[[nodiscard]] bool writeManifest(const fs::path &root,
                                 const std::set<std::string> &files) {
  std::string contents = std::string(manifestHeader) + '\n';
  for (const std::string &file : files)
    contents += file + '\n';
  return publishFile(root / manifestName, contents);
}

[[nodiscard]] bool acceptsUnmarked(const fs::path &root, bool defaultLocation) {
  std::error_code error;
  for (fs::directory_iterator entry(root, error), end; !error && entry != end;
       entry.increment(error)) {
    const std::string name = entry->path().filename().string();
    if (name == ".DS_Store")
      continue;
    std::error_code statusError;
    if (!defaultLocation || (name != "index.html" && name != "index.json") ||
        !fs::is_regular_file(entry->symlink_status(statusError)))
      return false;
  }
  return !error;
}

} // namespace

// Publication shares package discovery with documentation, but must check
// bodies through MIR and must not use a declaration index as build evidence.
static PackageDocumentationResult
analyzePackage(const PackageDocumentationRequest &request, bool publication) {
  PackageDocumentationResult result;
  WorkspaceResolutionResult resolved =
      resolveProjectWorkspace(request.start, request.package);
  if (!resolved.succeeded()) {
    result.diagnostics = std::move(resolved.diagnostics);
    result.sources = std::move(resolved.sources);
    return result;
  }
  const ProjectFacts facts = projectFactsFromWorkspace(*resolved.workspace);
  const ProjectFactsPackage &selected = facts.selectedPackage();
  result.packageRoot = selected.packageRoot;
  const auto &owners = facts.packageSourceRoots();
  const auto owner = std::find_if(
      owners.begin(), owners.end(), [&](const PackageSourceRoot &candidate) {
        return candidate.identity == selected.identity;
      });
  if (owner == owners.end()) {
    result.error = "package '" + selected.name + "' has no source owner";
    return result;
  }
  const std::vector<AnalyzedRoot> roots = documentationRoots(facts, *owner);
  if (roots.empty()) {
    if (publication)
      return result; // No program or public modules.
    result.error = "package '" + selected.name +
                   "' has no modules, executable targets, or conventional "
                   "main.gti/lib.gti source to document";
    return result;
  }
  const auto library = discoverToolchainLayout(nullptr).standardLibrary;
  std::error_code error;
  if (!fs::is_regular_file(library.prelude, error)) {
    result.error = "could not find the GTI standard-library prelude; set "
                   "GTI_STDLIB_PATH";
    return result;
  }

  std::vector<DocumentationIndex> indexes;
  for (const AnalyzedRoot &root : roots) {
    FrontendOptions options;
    if (!publication) {
      options.stopAfter = FrontendPhase::Semantics;
      options.toolingOccurrences = true;
      options.declarationsOnly = true;
      options.trustedBodies = TrustedBodyAnalysis::Reachable;
    }
    options.limits = facts.compileLimits();
    options.configurationFlags = facts.configurationFlags();
    const std::optional<std::string_view> target =
        root.target ? std::optional<std::string_view>(*root.target)
                    : std::nullopt;
    if (const auto configuration = facts.analysisConfiguration(
            facts.defaultProfileName(), TargetInfo::host(),
            RuntimeProfile::Hosted, target)) {
      options.target = configuration->target();
      options.configurationFlags = configuration->configurationFlags();
      options.declaredConfigurationFlags =
          configuration->declaredConfigurationFlags();
    }
    FrontendResult frontend = Frontend(options).analyze(
        root.entry, root.source, {library.prelude}, {}, {library.root}, owners);
    if (!frontend.sourceValid || !frontend.syntaxValid ||
        !frontend.semanticValid ||
        (publication && !frontend.canGenerateCode()) ||
        hasErrorDiagnostics(frontend.diagnostics)) {
      if (publication && !hasErrorDiagnostics(frontend.diagnostics))
        result.error = "Cannot verify the package through MIR.";
      result.diagnostics = std::move(frontend.diagnostics);
      // The importing consumer is not a file the user can open.
      if (root.source)
        for (Diagnostic &diagnostic : result.diagnostics)
          std::erase_if(diagnostic.related, [&](const auto &related) {
            return related.span.source == root.entry.string();
          });
      result.sources = std::move(frontend.sources);
      return result;
    }
    if (publication)
      continue;
    DocumentationIndexResult projected = DocumentationQueries().packageIndex(
        frontend, selected.identity, request.includePrivate,
        request.includeDependencies, root.program);
    if (!projected.valid()) {
      result.error = "could not index the package";
      for (const std::string &message : projected.errors)
        result.error += "\n" + message;
      return result;
    }
    indexes.push_back(std::move(projected.index));
  }
  if (publication)
    return result;
  result.index = combinePackageIndexes(std::move(indexes));
  result.index->packageName = selected.name;
  result.index->packageVersion = selected.version;
  result.index->packages = documentedPackages(facts, *result.index);
  return result;
}

PackageDocumentationResult
documentPackage(const PackageDocumentationRequest &request) {
  return analyzePackage(request, false);
}

RegistryCommandResult detail::checkPublicationSources(const fs::path &root) {
  auto checked = analyzePackage({.start = root}, true);
  if (!checked.error.empty())
    throw RegistryError("GTI-B1710", checked.error);
  return {.sources = std::move(checked.sources),
          .diagnostics = std::move(checked.diagnostics)};
}

std::optional<std::string>
writeDocumentationSite(const DocumentationSiteWrite &destination,
                       const DocumentationSite &site) {
  std::error_code error;
  fs::create_directories(destination.directory, error);
  if (!fs::is_directory(destination.directory, error))
    return "'" + destination.directory.string() +
           "' is not a directory that can hold the documentation";
  const fs::path root = fs::canonical(destination.directory, error);
  if (error)
    return "cannot open '" + destination.directory.string() +
           "': " + error.message();

  auto previous = readManifest(root);
  if (!previous && !acceptsUnmarked(root, destination.defaultLocation))
    return "'" + destination.directory.string() +
           "' holds files that gti doc did not write; choose an empty "
           "directory with --output";
  std::set<std::string> files;
  for (const DocumentationSiteFile &file : site.files)
    if (!isSitePath(file.path) || !files.insert(file.path).second)
      return "the site has an invalid file path '" + file.path + "'";

  // Name every file that may exist from here on, so an interrupted run leaves
  // a directory the next one still recognizes.
  std::set<std::string> known = files;
  if (previous)
    known.insert(previous->begin(), previous->end());
  if (!writeManifest(root, known))
    return "cannot write to '" + destination.directory.string() + "'";

  const fs::path staging = root / stagingName;
  struct Cleanup {
    const fs::path &path;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(path, ignored);
    }
  } const cleanup{staging};
  fs::remove_all(staging, error);
  if (!fs::create_directory(staging, error))
    return "cannot write to '" + destination.directory.string() + "'";
  for (std::size_t index = 0; index < site.files.size(); ++index)
    if (writeArtifact(staging / std::to_string(index),
                      site.files[index].contents) !=
        ArtifactWriteStatus::Success)
      return "cannot write '" + site.files[index].path + "'";

  // Stale files go first: on a case-insensitive volume an old name can denote
  // the same file as a new one.
  if (previous) {
    for (const std::string &stale : *previous) {
      if (files.contains(stale) || !hasOwnParents(root, stale, false))
        continue;
      if (fs::is_regular_file(fs::symlink_status(root / stale, error)))
        fs::remove(root / stale, error);
      // Only an empty directory can be removed this way.
      for (fs::path parent = fs::path(stale).parent_path();
           !parent.empty() && fs::remove(root / parent, error);
           parent = parent.parent_path()) {
      }
    }
  }
  for (std::size_t index = 0; index < site.files.size(); ++index) {
    const std::string &path = site.files[index].path;
    if (!hasOwnParents(root, path, true) ||
        !publishArtifact(staging / std::to_string(index), root / path)
             .succeeded())
      return "cannot replace '" + path + "'";
  }
  if (!writeManifest(root, files))
    return "cannot write to '" + destination.directory.string() + "'";
  return std::nullopt;
}

} // namespace lang::driver
