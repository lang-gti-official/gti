#include "mir_verification_session.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <variant>

namespace lang {
namespace {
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
  template <class Visit> void visitRows(Visit visit) const {
    std::lock_guard lock(mutex);
    for (const auto &row : rows)
      if (row)
        visit(row->key, row->value);
  }
};
} // namespace
struct MirVerificationCache::Storage {
  FactTable<MirDominanceInfo> dominance;
  FactTable<std::vector<std::size_t>> liveness;
  std::atomic<std::size_t> restoredLiveness{0};
  FactTable<std::monostate> boundaries;
  std::atomic<std::size_t> restoredHits{0}, roundReuses{0};
};
MirVerificationCache::MirVerificationCache()
    : storage(std::make_unique<Storage>()) {}
MirVerificationCache::~MirVerificationCache() = default;

std::string MirVerificationCache::boundarySnapshot() const {
  std::string bytes;
  // All words are body-local IDs and counts. Leave oversized rows cold.
  const auto append = [&](std::uint32_t word) {
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<char>(word >> (8 * i)));
  };
  storage->boundaries.visitRows([&](const auto &key, auto) {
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
// Liveness rows contain only block-local SSA numbering. The consumer checks
// even a decoded row against the current backward dataflow equations.
std::string MirVerificationCache::livenessSnapshot() const {
  std::string bytes;
  const auto write = [&](std::size_t n) {
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<char>(n >> (8 * i)));
  };
  storage->liveness.visitRows([&](const auto &key, const auto &facts) {
    if (bytes.size() + (2 + key.size() + facts.size()) * 4 > 2 * 1024 * 1024)
      return;
    write(key.size());
    write(facts.size());
    for (auto v : key)
      write(v);
    for (auto v : facts)
      write(v);
  });
  return bytes;
}
void MirVerificationCache::restoreLivenessSnapshot(std::string_view bytes) {
  if (bytes.size() > 2 * 1024 * 1024 || bytes.size() % 4)
    return;
  const auto take = [&] {
    std::uint32_t n = 0;
    for (unsigned i = 0; i < 4; ++i)
      n |= std::uint32_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
    bytes.remove_prefix(4);
    return n;
  };
  for (unsigned row = 0; row < 512 && bytes.size() >= 8; ++row) {
    const auto k = take(), n = take();
    if (!k || !n || k > 4096 || n > 4096 || k + n > bytes.size() / 4)
      return;
    std::vector<std::size_t> key(k), facts(n);
    for (auto &v : key)
      v = take();
    for (auto &v : facts)
      v = take();
    storage->liveness.store(std::move(key), facts, true);
  }
}
std::size_t MirVerificationCache::restoredLivenessHits() const {
  return storage->restoredLiveness;
}
std::size_t MirVerificationCache::restoredBoundaryHits() const {
  return storage->restoredHits;
}
std::size_t MirVerificationCache::reusedLowerings() const {
  return storage->roundReuses;
}
namespace mir_detail {
std::optional<std::vector<std::size_t>>
VerificationSession::liveInputs(const std::vector<std::size_t> &key,
                                bool &restored) {
  return cache->storage->liveness.lookup(key, &restored);
}
void VerificationSession::acceptedLiveInputs(bool restored) {
  if (restored)
    ++cache->storage->restoredLiveness;
}
void VerificationSession::rememberLiveInputs(
    std::vector<std::size_t> key, const std::vector<std::size_t> &facts) {
  if (facts.size() <= 4096)
    cache->storage->liveness.store(std::move(key), facts);
}
VerificationSession::VerificationSession(MirVerificationCache *cache,
                                         FrontendWorkMetrics *work)
    : cache(cache), work(work) {}
void VerificationSession::recordRoundBody(bool reused) {
  if (cache && reused)
    ++cache->storage->roundReuses;
  if (!work)
    return;
  if (reused)
    ++work->mirRoundBodyReuses;
  else
    ++work->mirRoundBodyLowerings;
}
std::optional<MirDominanceInfo>
VerificationSession::dominance(const std::vector<std::size_t> &key) {
  auto result = cache->storage->dominance.lookup(key);
  if (work && result)
    ++work->mirDominanceReuses;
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
  if (hit && restored)
    ++cache->storage->restoredHits;
  if (work) {
    ++work->mirBoundaryQueries;
    if (hit)
      ++work->mirBoundaryReuses;
  }
  return hit;
}
void VerificationSession::rememberExclusiveBoundaries(
    std::vector<std::size_t> key) {
  cache->storage->boundaries.store(std::move(key), {});
}
} // namespace mir_detail
} // namespace lang
