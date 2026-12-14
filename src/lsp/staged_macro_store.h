#pragma once

#include "gti/mir_verification_cache.h"

#include <algorithm>
#include <list>
#include <mutex>
#include <utility>

namespace lang::lsp {

// Only the compiler populates this process-local store. Its exact staged
// input key and codec remain responsible for validating the current closure.
// Never retain HIR, source graphs or pointers into a previous snapshot.
class EditorMacroStore final : public StagedMacroStore {
public:
  explicit EditorMacroStore(std::size_t budget = 64U * 1024U * 1024U)
      : budget(budget) {}

  std::optional<std::string> read(std::string_view key) const override {
    const std::lock_guard lock(mutex);
    const auto hit = find(key);
    if (hit == entries.end())
      return std::nullopt;
    entries.splice(entries.begin(), entries, hit);
    return hit->second;
  }

  void write(std::string_view key, std::string_view program) const override {
    if (key.size() > budget || program.size() > budget - key.size())
      return;
    const std::lock_guard lock(mutex);
    if (const auto old = find(key); old != entries.end()) {
      bytes -= old->first.size() + old->second.size();
      entries.erase(old);
    }
    const auto size = key.size() + program.size();
    while (entries.size() >= 64 || bytes > budget - size) {
      bytes -= entries.back().first.size() + entries.back().second.size();
      entries.pop_back();
    }
    entries.emplace_front(key, program);
    bytes += size;
  }

  // Retry hints concern incomplete programs. Keep only successful lowerings.
  void writeRetryHint(std::string_view, std::string_view) const override {}

private:
  using Entries = std::list<std::pair<std::string, std::string>>;
  Entries::iterator find(std::string_view key) const {
    return std::find_if(entries.begin(), entries.end(),
                        [&](const auto &entry) { return entry.first == key; });
  }
  const std::size_t budget;
  mutable std::mutex mutex;
  mutable Entries entries;
  mutable std::size_t bytes = 0;
};

} // namespace lang::lsp
