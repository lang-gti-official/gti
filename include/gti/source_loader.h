#pragma once

#include "gti/compile_limits.h"
#include "gti/configuration_flags.h"
#include "gti/diagnostic.h"
#include "gti/frontend_cache.h"
#include "gti/frontend_work.h"
#include "gti/source_graph.h"
#include "gti/target.h"
#include "gti/token.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lang {

using SourceDiagnostic = Diagnostic;

// A detached package reads embedded data only from its artifact. Paths have
// been relocated into that package's virtual source tree by the driver.
struct ArchivedPackageInputs {
  std::unordered_set<std::string> units;
  std::unordered_map<std::string, std::shared_ptr<const std::string>> files;
};

class SourceLoader {
public:
  explicit SourceLoader(
      FrontendWorkMetrics *workMetrics = nullptr,
      std::shared_ptr<FrontendCache> cache = nullptr,
      const std::unordered_map<std::string, std::uint64_t> *sourceGenerations =
          nullptr,
      const std::unordered_map<std::string, std::uint64_t> *sourceDigests =
          nullptr,
      std::string cacheContext = {})
      : workMetrics(workMetrics), cache(std::move(cache)),
        sourceGenerations(sourceGenerations), sourceDigests(sourceDigests),
        cacheContext(std::move(cacheContext)) {}

  SourceGraph
  load(const std::filesystem::path &entryPath,
       std::optional<std::string> entrySource = std::nullopt,
       const std::vector<std::filesystem::path> &preludePaths = {},
       const std::unordered_map<std::string, std::string> &sourceOverrides = {},
       const std::vector<std::filesystem::path> &standardLibraryRoots = {},
       std::optional<std::size_t> completionOffset = std::nullopt,
       const std::vector<PackageSourceRoot> &packageSourceRoots = {},
       TargetInfo target = TargetInfo::host(),
       ConfigurationFlags configurationFlags = {},
       ConfigurationFlags declaredConfigurationFlags = {},
       bool includePackageInterfaces = false);

  // A virtual import can materialize its text only when the graph reaches it.
  void deferSource(std::string canonicalPath,
                   std::function<std::string()> read) {
    deferredSources.emplace(std::move(canonicalPath), std::move(read));
  }
  // Only installed artifact admission registers this provider. Ordinary virtual
  // project interfaces and editor overlays never establish toolchain ownership.
  void deferInstalledModule(std::string canonicalPath,
                            std::function<std::string()> read) {
    if (!deferredSources.try_emplace(canonicalPath, std::move(read)).second)
      throw std::invalid_argument(
          "installed module overlaps an existing source provider");
    installedProviders.insert(std::move(canonicalPath));
  }
  // A compiled interface receives producer-snapshotted bytes after loading.
  // Suppress host reads even for literal calls in declaration initializers.
  // This removes input authority; it never grants trust to an overlay.
  void useArchivedEmbeddedInputs(std::string canonicalPath) {
    archivedEmbeddedInputs.insert(std::move(canonicalPath));
  }
  void useArchivedPackageInputs(
      std::shared_ptr<const ArchivedPackageInputs> inputs) {
    archivedPackage = std::move(inputs);
  }
  // For short-lived caches shared by independent graphs with no editor
  // generations. Re-read disk bytes before each lexical cache lookup.
  void cacheFilesByContent() { readForCache = true; }
  void setErrorLimit(std::size_t limit) { errorLimit = limit; }
  void setCompileLimits(CompileLimits limits,
                        std::function<bool()> cancelled = {}) {
    inputLimits = limits;
    errorLimit = limits.errorLimit;
    inputCancelled = std::move(cancelled);
  }
  void setDeclarationGenerationInputs(bool enabled) {
    declarationGenerationInputs = enabled;
  }
  void setForbiddenOutputTree(std::filesystem::path root) {
    forbiddenOutputTree = std::move(root);
  }
  [[nodiscard]] bool hadError() const;

  [[nodiscard]] const std::vector<SourceDiagnostic> &errors() const;

  [[nodiscard]] const SourceManager &sources() const;

private:
  enum class LoadState {
    Visiting,
    Loaded,
  };

  struct FileState {
    LoadState state = LoadState::Visiting;
    SourceUnitId unit = 0;
  };

  struct ResolvedImport {
    std::size_t directiveEnd = 0;
    SourceUnitId dependency = 0;
    SourceDependencyKind kind = SourceDependencyKind::Import;
    std::string includeSpelling;
  };

  static std::filesystem::path canonicalPath(const std::filesystem::path &path);
  // canonicalPath, asked of the file system once for each path in a load.
  const std::filesystem::path &
  loadedPath(const std::filesystem::path &path) const;

  static bool isImportPathSegment(std::string_view segment);

  static bool pathIsWithin(const std::filesystem::path &root,
                           const std::filesystem::path &candidate);

  [[nodiscard]] const PackageSourceRoot *
  packageForPath(const std::filesystem::path &path) const;

  [[nodiscard]] const PackageSourceRoot *
  packageByIdentity(std::string_view identity) const;

  [[nodiscard]] std::optional<std::string>
  standardLibraryNameForExistingPath(const std::filesystem::path &path) const;

  // Trusted source provenance is independent of module ownership/maps.
  [[nodiscard]] std::optional<std::string>
  standardModuleNameForExistingPath(const std::filesystem::path &path) const;

  SourceUnitId
  loadFile(const std::filesystem::path &path, bool isEntry, bool isPrelude,
           const Token *includeToken,
           std::optional<std::string> standardLibraryName = std::nullopt,
           SourceUnitRole role = SourceUnitRole::Application);

  ResolvedImport resolveImport(const std::vector<Token> &tokens,
                               std::size_t index,
                               const std::filesystem::path &includingFile,
                               int braceDepth, int conditionalDepth,
                               bool reexport);

  void loadEmbeddedFiles();

  void report(const Token &token, std::string message,
              std::string code = "GTI-I0000");

  std::shared_ptr<const ArchivedPackageInputs> archivedPackage;
  std::shared_ptr<class ProceduralInputs> proceduralInputs;
  CompileLimits inputLimits;
  bool declarationGenerationInputs = false;
  std::filesystem::path forbiddenOutputTree;
  std::function<bool()> inputCancelled;
  std::size_t errorLimit = 0;
  std::vector<SourceDiagnostic> diagnostics;
  SourceGraph graph;
  SourceManager sourceManager;
  std::unordered_map<std::string, FileState> states;
  mutable std::unordered_map<std::string, std::filesystem::path> loadedPaths;
  // Units published from a processed form; they carry no flag references.
  std::unordered_set<SourceUnitId> flagIndependentUnits;
  std::optional<std::string> entrySource;
  const std::unordered_map<std::string, std::string> *sourceOverrides = nullptr;
  std::vector<std::filesystem::path> standardLibraryRoots;
  std::shared_ptr<const SourceOwnerRegistry> sourceOwners;
  std::unordered_map<std::string, std::function<std::string()>> deferredSources;
  // Compiler-owned package modules use ordinary source semantics, but cannot
  // be replaced by filesystem contents or editor overlays.
  std::unordered_map<std::string, std::string> packageMetadataSources;
  std::unordered_set<std::string> installedProviders;
  std::unordered_set<std::string> archivedEmbeddedInputs;
  bool entrySourceConsumed = false;
  bool readForCache = false;
  std::optional<std::size_t> completionOffset;
  TargetInfo targetInfo = TargetInfo::host();
  std::unordered_set<std::string> activeFlags;
  std::unordered_set<std::string> declaredFlags;
  std::unordered_set<std::string> initialFlags;
  FrontendWorkMetrics *workMetrics = nullptr;
  std::shared_ptr<FrontendCache> cache;
  const std::unordered_map<std::string, std::uint64_t> *sourceGenerations =
      nullptr;
  const std::unordered_map<std::string, std::uint64_t> *sourceDigests = nullptr;
  std::string cacheContext;
};

} // namespace lang
