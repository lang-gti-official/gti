#include "frontend_snapshot_state.h"
#include "staged_macro_store.h"

#include <utility>

namespace lang::lsp {

FrontendSnapshotState::FrontendSnapshotState(
    FrontendCacheLimits limits, InstanceAnalysisCacheLimits instanceLimits)
    : sharedCache(std::make_shared<FrontendCache>(limits)),
      sharedPreambleCache(std::make_shared<SemanticPreambleCache>()),
      sharedInstanceCache(
          std::make_shared<InstanceAnalysisCache>(instanceLimits)),
      sharedMirVerificationCache(std::make_shared<MirVerificationCache>()),
      sharedIncludeDiscoveryCache(std::make_shared<IncludeDiscoveryCache>()) {
  sharedMirVerificationCache->setStagedMacroStore(
      std::make_shared<EditorMacroStore>());
  // A separate, bounded table. Only semantic staging may populate it. The
  // value is an immutable, self-contained proof, never an overlay or AST.
  sharedMirVerificationCache->editorProducers =
      std::make_shared<EditorMacroStore>(128U * 1024U * 1024U);
}

std::uint64_t
FrontendSnapshotState::invalidate(std::string_view canonicalPath) {
  const std::lock_guard lock(mutex);
  const std::string path(canonicalPath);
  digests.erase(path);
  sharedIncludeDiscoveryCache->invalidate(path);
  return ++generations[path];
}

void FrontendSnapshotState::invalidateIncludeDiscovery() {
  sharedIncludeDiscoveryCache->clear();
}

FrontendSourceSnapshot FrontendSnapshotState::capture() const {
  const std::lock_guard lock(mutex);
  return {.cache = sharedCache,
          .instanceCache = sharedInstanceCache,
          .mirVerificationCache = sharedMirVerificationCache,
          .preambleCache = sharedPreambleCache,
          .includeDiscoveryCache = sharedIncludeDiscoveryCache,
          .generations = generations,
          .digests = digests};
}

bool FrontendSnapshotState::publish(std::string_view canonicalPath,
                                    FrontendSourceIdentity identity) {
  if (identity.digest == 0) {
    return false;
  }
  const std::lock_guard lock(mutex);
  const std::string path(canonicalPath);
  const auto current = generations.find(path);
  const std::uint64_t currentGeneration =
      current == generations.end() ? 0 : current->second;
  if (identity.generation != currentGeneration) {
    return false;
  }
  digests[path] = identity.digest;
  return true;
}

std::uint64_t
FrontendSnapshotState::generation(std::string_view canonicalPath) const {
  const std::lock_guard lock(mutex);
  const auto found = generations.find(std::string(canonicalPath));
  return found == generations.end() ? 0 : found->second;
}

std::optional<std::uint64_t>
FrontendSnapshotState::digest(std::string_view canonicalPath) const {
  const std::lock_guard lock(mutex);
  const auto found = digests.find(std::string(canonicalPath));
  return found == digests.end() ? std::nullopt
                                : std::optional<std::uint64_t>(found->second);
}

std::shared_ptr<FrontendCache> FrontendSnapshotState::cache() const {
  return sharedCache;
}

std::shared_ptr<InstanceAnalysisCache>
FrontendSnapshotState::instanceCache() const {
  return sharedInstanceCache;
}

std::shared_ptr<SemanticPreambleCache>
FrontendSnapshotState::preambleCache() const {
  return sharedPreambleCache;
}

std::shared_ptr<IncludeDiscoveryCache>
FrontendSnapshotState::includeDiscoveryCache() const {
  return sharedIncludeDiscoveryCache;
}

} // namespace lang::lsp
