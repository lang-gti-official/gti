#include "mir_body_verification_key.h"
#include "mir_verification_session.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <set>
#include <variant>

namespace lang {
namespace {
constexpr std::string_view functionReceiptFormat = "GTI-MIR-FUNCTIONS-3\n";
// A collision replaces a slot. Only exact equality can answer a query.
// Cap both the number and size of rows; bigger inputs are always checked.
template <class Value> class FactTable {
  struct Row {
    std::vector<std::size_t> key;
    Value value;
    bool restored = false;
  };
  static constexpr std::size_t slots = 512;
  static constexpr std::size_t maximumWords = 4096;
  std::array<std::shared_ptr<const Row>, slots> rows;
  mutable std::mutex mutex;

  static std::size_t slot(const std::vector<std::size_t> &key) {
    std::size_t hash = 14695981039346656037ULL;
    for (auto word : key)
      hash = (hash ^ word) * 1099511628211ULL;
    return hash % slots;
  }

public:
  std::optional<Value> lookup(const std::vector<std::size_t> &key,
                              bool *restored = nullptr) {
    if (key.empty() || key.size() > maximumWords)
      return std::nullopt;
    const auto index = slot(key);
    std::shared_ptr<const Row> row;
    {
      std::lock_guard lock(mutex);
      row = rows[index];
    }
    if (!row || row->key != key)
      return std::nullopt;
    if (restored)
      *restored = row->restored;
    return row->value;
  }
  void store(std::vector<std::size_t> key, const Value &value,
             bool restored = false) {
    if (key.empty() || key.size() > maximumWords)
      return;
    const auto index = slot(key);
    std::shared_ptr<const Row> row =
        std::make_shared<Row>(Row{std::move(key), value, restored});
    // Only exchange immutable row pointers in the critical section. Copying
    // facts, comparing keys, allocation and eviction stay outside it.
    {
      std::lock_guard lock(mutex);
      rows[index].swap(row);
    }
  }
  template <class Visit> void visitKeys(Visit visit) const {
    std::lock_guard lock(mutex);
    for (const auto &row : rows)
      if (row)
        visit(row->key, row->restored);
  }
};
} // namespace
struct MirVerificationCache::Storage {
  std::shared_ptr<StagedMacroStore> programs;
  std::atomic<std::size_t> replayedPrograms{0}, replayedConstants{0};
  FactTable<MirDominanceInfo> dominance;
  FactTable<std::monostate> boundaries;
  std::atomic<std::size_t> restoredHits{0}, roundReuses{0}, proceduralHits{0};
  // Restore once before analysis. Retain only functions reached and proven by
  // this invocation when publishing the next receipt set.
  static constexpr std::size_t maxReceipts = 65536, receiptBytes = 33;
  bool collectFunctions = false;
  bool authenticatedBoundaries = false;
  mutable std::mutex functionMutex;
  std::set<std::string> restoredFunctions, currentFunctions;
  std::size_t functionHits = 0, loanHits = 0;
};
MirVerificationCache::MirVerificationCache()
    : storage(std::make_unique<Storage>()) {}
MirVerificationCache::~MirVerificationCache() = default;
void MirVerificationCache::setStagedMacroStore(
    std::shared_ptr<StagedMacroStore> store) {
  storage->programs = std::move(store);
}
const StagedMacroStore *MirVerificationCache::stagedMacroStore() const {
  return storage->programs.get();
}
std::shared_ptr<StagedMacroStore>
MirVerificationCache::sharedStagedMacroStore() const {
  return storage->programs;
}
void MirVerificationCache::recordStagedConstantReplay() {
  ++storage->replayedConstants;
}
std::size_t MirVerificationCache::restoredStagedConstantPrograms() const {
  return storage->replayedConstants;
}
void MirVerificationCache::recordStagedMacroReplay() {
  ++storage->replayedPrograms;
}
std::size_t MirVerificationCache::restoredStagedMacroPrograms() const {
  return storage->replayedPrograms;
}

void MirVerificationCache::restoreVerifiedFunctionSnapshot(
    std::string_view authenticated, bool authenticatedBoundaries) {
  {
    std::lock_guard lock(storage->functionMutex);
    storage->authenticatedBoundaries = authenticatedBoundaries;
    storage->restoredFunctions.clear();
    storage->currentFunctions.clear();
    storage->functionHits = 0;
    storage->loanHits = 0;
  }
  importVerifiedFunctionSnapshot(authenticated);
}

void MirVerificationCache::importVerifiedFunctionSnapshot(
    std::string_view authenticated) {
  std::lock_guard lock(storage->functionMutex);
  storage->collectFunctions = true;
  if (!authenticated.starts_with(functionReceiptFormat))
    return;
  authenticated.remove_prefix(functionReceiptFormat.size());
  if (authenticated.size() % Storage::receiptBytes ||
      authenticated.size() / Storage::receiptBytes > Storage::maxReceipts)
    return;
  for (size_t offset = 0; offset < authenticated.size();
       offset += Storage::receiptBytes) {
    auto tag = authenticated[offset];
    if (tag != mir_detail::structureReceiptTag &&
        tag != mir_detail::loanReceiptTag)
      return;
  }
  while (!authenticated.empty() &&
         storage->restoredFunctions.size() < Storage::maxReceipts) {
    storage->restoredFunctions.emplace(
        authenticated.substr(0, Storage::receiptBytes));
    authenticated.remove_prefix(Storage::receiptBytes);
  }
}

std::string MirVerificationCache::verifiedFunctionSnapshot() const {
  std::lock_guard lock(storage->functionMutex);
  if (storage->currentFunctions.empty())
    return {};
  std::string bytes(functionReceiptFormat);
  bytes.reserve(bytes.size() +
                storage->currentFunctions.size() * Storage::receiptBytes);
  for (const auto &digest : storage->currentFunctions)
    bytes += digest;
  return bytes;
}

std::size_t MirVerificationCache::restoredProceduralBodyHits() const {
  return storage->proceduralHits;
}
std::size_t MirVerificationCache::restoredFunctionHits() const {
  std::lock_guard lock(storage->functionMutex);
  return storage->functionHits;
}
std::size_t MirVerificationCache::restoredFunctionLoanHits() const {
  std::lock_guard lock(storage->functionMutex);
  return storage->loanHits;
}

std::string MirVerificationCache::boundarySnapshot() const {
  std::string bytes;
  // All words are body-local IDs and counts. Leave oversized rows cold.
  const auto append = [&](std::uint32_t word) {
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<char>(word >> (8 * i)));
  };
  storage->boundaries.visitKeys([&](const auto &key, bool restored) {
    if (restored && storage->collectFunctions &&
        !storage->authenticatedBoundaries)
      return;
    for (auto word : key)
      if (word > std::numeric_limits<std::uint32_t>::max())
        return;
    append(static_cast<std::uint32_t>(key.size()));
    for (auto word : key)
      append(static_cast<std::uint32_t>(word));
  });
  return bytes;
}
void MirVerificationCache::restoreBoundarySnapshot(std::string_view bytes) {
  constexpr std::size_t maxWords = 4096, maxRows = 512;
  if (bytes.size() > maxRows * (maxWords + 1) * 4 || bytes.size() % 4)
    return;
  const auto take = [&] {
    std::uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i)
      word |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i]))
              << (8 * i);
    bytes.remove_prefix(4);
    return word;
  };
  std::vector<std::vector<std::size_t>> rows;
  while (!bytes.empty()) {
    auto count = take();
    if (!count || count > maxWords || count > bytes.size() / 4 ||
        rows.size() == maxRows)
      return;
    auto &key = rows.emplace_back();
    key.reserve(count);
    while (count--)
      key.push_back(take());
  }
  for (auto &key : rows)
    storage->boundaries.store(std::move(key), {}, true);
}
std::size_t MirVerificationCache::restoredBoundaryHits() const {
  return storage->restoredHits;
}
std::size_t MirVerificationCache::reusedLowerings() const {
  return storage->roundReuses;
}
namespace mir_detail {
VerificationSession::VerificationSession(MirVerificationCache *cache,
                                         FrontendWorkMetrics *work,
                                         bool procedural)
    : cache(cache), work(work), procedural(procedural) {}

bool VerificationSession::functionReceiptsEnabled() const {
  return cache && cache->storage->collectFunctions;
}

bool VerificationSession::reuseVerifiedFunction(const std::string &key) {
  auto &s = *cache->storage;
  std::lock_guard lock(s.functionMutex);
  if (s.currentFunctions.contains(key))
    return true;
  if (!s.restoredFunctions.contains(key))
    return false;
  if (s.currentFunctions.size() < s.maxReceipts) {
    s.currentFunctions.insert(key);
    if (key.front() == structureReceiptTag) {
      ++s.functionHits;
      if (procedural)
        ++s.proceduralHits;
    } else
      ++s.loanHits;
  }
  return true;
}

void VerificationSession::rememberVerifiedFunction(std::string key) {
  auto &s = *cache->storage;
  std::lock_guard lock(s.functionMutex);
  if (s.currentFunctions.size() < s.maxReceipts)
    s.currentFunctions.insert(std::move(key));
}

// Work metrics belong to this frontend invocation. Only these counters
// can be updated by multiple body workers. Readers run after the join.
static void incrementMetric(std::size_t &value) {
  std::atomic_ref(value).fetch_add(1, std::memory_order_relaxed);
}
bool VerificationSession::hasLoweringProof(const MirProgram *program,
                                           const MirBody &body,
                                           std::size_t owner) const {
  if (!lowered || &lowered->program != program ||
      body.kind != MirBodyKind::Function || !owner ||
      owner > lowered->functions.size() || !lowered->functions[owner - 1])
    return false;
  const auto *fn = program->findFunctionInstance(owner);
  if (!fn || &fn->body != &body)
    return false;
  if (work)
    incrementMetric(work->mirLoweringProofReuses);
  return true;
}
void VerificationSession::recordEndpointBodyReuse() {
  if (work)
    incrementMetric(work->mirEndpointBodyReuses);
}
void VerificationSession::recordRoundBody(bool reused) {
  if (cache && reused)
    ++cache->storage->roundReuses;
  if (!work)
    return;
  if (reused)
    incrementMetric(work->mirRoundBodyReuses);
  else
    incrementMetric(work->mirRoundBodyLowerings);
}
std::optional<MirDominanceInfo>
VerificationSession::dominance(const std::vector<std::size_t> &key) {
  auto result = cache->storage->dominance.lookup(key);
  if (work && result)
    incrementMetric(work->mirDominanceReuses);
  return result;
}
void VerificationSession::rememberDominance(std::vector<std::size_t> key,
                                            const MirDominanceInfo &facts) {
  cache->storage->dominance.store(std::move(key), facts);
}
bool VerificationSession::knowsExclusiveBoundaries(
    const std::vector<std::size_t> &key) {
  bool restored = false;
  bool hit = cache->storage->boundaries.lookup(key, &restored).has_value();
  // An unsigned boundary snapshot cannot contribute evidence to a signed
  // function receipt. The fresh walk promotes the fact to process-local.
  if (restored && functionReceiptsEnabled() &&
      !cache->storage->authenticatedBoundaries)
    hit = false;
  if (hit && restored)
    ++cache->storage->restoredHits;
  if (work) {
    incrementMetric(work->mirBoundaryQueries);
    if (hit)
      incrementMetric(work->mirBoundaryReuses);
  }
  return hit;
}
void VerificationSession::rememberExclusiveBoundaries(
    std::vector<std::size_t> key) {
  cache->storage->boundaries.store(std::move(key), {});
}
} // namespace mir_detail
} // namespace lang
