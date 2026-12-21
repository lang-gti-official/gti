#include "hir_mir_reuse.h"
#include "mir_body_verification_key.h"
#include "mir_verification_session.h"
#include "staged_effects.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <set>
#include <variant>

namespace lang {
namespace {
constexpr std::string_view functionReceiptFormat = "GTI-MIR-FUNCTIONS-4\n";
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
  static constexpr std::size_t maxReceipts = 65536,
                               receiptBytes = mir_detail::functionReceiptBytes;
  bool collectFunctions = false;
  bool authenticatedBoundaries = false;
  mutable std::mutex functionMutex;
  std::set<std::string> restoredFunctions, currentFunctions;
  std::size_t functionHits = 0, loanHits = 0;
  // Whether this invocation proved the receipt or restored it.
  bool reuseReceipt(const std::string &key, bool procedural) {
    std::lock_guard lock(functionMutex);
    if (currentFunctions.contains(key))
      return true;
    if (!restoredFunctions.contains(key))
      return false;
    if (currentFunctions.size() < maxReceipts) {
      currentFunctions.insert(key);
      if (key.front() == mir_detail::structureReceiptTag) {
        ++functionHits;
        if (procedural)
          ++proceduralHits;
      } else
        ++loanHits;
    }
    return true;
  }
};
MirVerificationCache::MirVerificationCache()
    : lowerings(std::make_unique<LoweringStore>()),
      storage(std::make_unique<Storage>()) {}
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

void StagedEffects::keep(std::string_view key, std::string_view bytes) {
  if (key.empty() || bytes.empty())
    return;
  auto row = std::ranges::find(programs, key, &Program::key);
  if (row == programs.end())
    row = programs.insert(row, {std::string(key), std::string(bytes)});
  ++row->prepared;
}
void StagedEffects::merge(const StagedEffects &nested, bool resident) {
  for (const auto &program : nested.programs) {
    auto row = std::ranges::find(programs, program.key, &Program::key);
    if (row == programs.end())
      row = programs.insert(row, {program.key, program.bytes});
    if (!resident)
      row->prepared += program.prepared;
  }
  receipts.insert(nested.receipts.begin(), nested.receipts.end());
  for (const auto &boundary : nested.orderedBoundaries())
    if (!resident || !boundaries.contains(boundary))
      check(boundary);
  complete &= nested.complete;
  for (const auto &[identity, left] : nested.residents)
    reside(identity, left);
}
std::vector<std::vector<std::size_t>> StagedEffects::orderedBoundaries() const {
  std::vector<std::vector<std::size_t>> ordered;
  std::map<std::size_t, const std::vector<std::size_t> *> byCheck;
  for (const auto &[boundary, at] : boundaries)
    byCheck.emplace(at, &boundary);
  for (const auto &[_, boundary] : byCheck)
    ordered.push_back(*boundary);
  return ordered;
}
void StagedEffects::reside(const std::string &identity, Resident resident) {
  if (identity.empty())
    return;
  auto &held = residents[identity];
  if (resident.depth >= held.depth)
    held = std::move(resident);
}
std::size_t StagedEffects::retainedBytes() const {
  std::size_t bytes = sizeof(*this) + program.size();
  for (const auto &row : programs)
    bytes += sizeof(row) + row.key.size() + row.bytes.size();
  for (const auto &row : receipts)
    bytes += sizeof(row) + row.first.size();
  for (const auto &row : boundaries)
    bytes += sizeof(row) + row.first.size() * sizeof(std::size_t);
  for (const auto &row : residents)
    bytes += sizeof(row) + row.first.size() +
             row.second.pendingCallees.size() * sizeof(std::size_t);
  return bytes;
}

std::string MirVerificationCache::effectsProfile(std::string_view entry) const {
  const auto *store = storage->programs.get();
  return {'k', store ? '1' : '0', storage->collectFunctions ? '1' : '0',
          store && store->cachesPackageConstants() ? '1' : '0',
          store && store->containsPackageSource(entry) ? '1' : '0'};
}
bool MirVerificationCache::republish(const StagedEffects &effects) {
  bool present = false;
  if (const auto *store = storage->programs.get())
    for (const auto &[key, bytes, prepared] : effects.programs) {
      // As in StagedMirProgram::prepare, which restores a stored program and
      // counts it. The first preparation of an absent one stores it.
      const bool held = store->read(key) == bytes;
      if (!held)
        store->write(key, bytes);
      auto &replays = key.starts_with(StagedMacroStore::constantKeyPrefix)
                          ? storage->replayedConstants
                          : storage->replayedPrograms;
      replays += prepared - (!held && prepared);
      if (key == effects.program)
        present = held;
    }
  if (storage->collectFunctions)
    for (const auto &[key, procedural] : effects.receipts)
      if (!storage->reuseReceipt(key, procedural)) {
        std::lock_guard lock(storage->functionMutex);
        if (storage->currentFunctions.size() < Storage::maxReceipts)
          storage->currentFunctions.insert(key);
      }
  for (const auto &key : effects.orderedBoundaries()) {
    bool restored = false;
    if (storage->boundaries.lookup(key, &restored) &&
        (!restored || !storage->collectFunctions ||
         storage->authenticatedBoundaries))
      continue;
    storage->boundaries.store(key, {});
  }
  return present;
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

void VerificationSession::noteReceipt(const std::string &key) {
  if (!effects)
    return;
  std::lock_guard lock(effectsMutex);
  effects->receipts.try_emplace(key, procedural);
}

void VerificationSession::noteBoundaries(const std::vector<std::size_t> &key) {
  if (!effects)
    return;
  std::lock_guard lock(effectsMutex);
  effects->check(key);
}

bool VerificationSession::reuseVerifiedFunction(const std::string &key) {
  if (!cache->storage->reuseReceipt(key, procedural))
    return false;
  noteReceipt(key);
  return true;
}

void VerificationSession::rememberVerifiedFunction(std::string key) {
  noteReceipt(key);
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
  if (hit)
    noteBoundaries(key);
  if (work) {
    incrementMetric(work->mirBoundaryQueries);
    if (hit)
      incrementMetric(work->mirBoundaryReuses);
  }
  return hit;
}
void VerificationSession::rememberExclusiveBoundaries(
    std::vector<std::size_t> key) {
  noteBoundaries(key);
  cache->storage->boundaries.store(std::move(key), {});
}
} // namespace mir_detail
} // namespace lang
