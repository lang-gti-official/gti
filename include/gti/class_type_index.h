#pragma once

#include "gti/semantic_core.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang {

// Finds a program's class instances by type. A program has hundreds of them,
// and every stage asks for them throughout, some stages from several threads.
// The rows may change between queries: one the index does not know is searched
// for.
class ClassTypeIndex {
public:
  ClassTypeIndex() = default;
  ClassTypeIndex(const ClassTypeIndex &) {}
  ClassTypeIndex(ClassTypeIndex &&) noexcept {}
  ClassTypeIndex &operator=(const ClassTypeIndex &) {
    reset();
    return *this;
  }
  ClassTypeIndex &operator=(ClassTypeIndex &&) noexcept {
    reset();
    return *this;
  }
  ~ClassTypeIndex() { reset(); }

  template <class Row>
  [[nodiscard]] typename std::vector<Row>::const_iterator
  find(const std::vector<Row> &rows, const SemanticType &type) const {
    if (const auto *table = current(rows))
      if (const auto found = table->rows.find(key(type));
          found != table->rows.end())
        for (const auto index : found->second)
          if (index < rows.size() && rows[index].type == type)
            return rows.begin() + index;
    return std::find_if(rows.begin(), rows.end(),
                        [&](const Row &row) { return row.type == type; });
  }

  // An index does not change what it indexes.
  friend bool operator==(const ClassTypeIndex &, const ClassTypeIndex &) {
    return true;
  }

private:
  struct Table {
    std::size_t size = 0;
    std::unordered_map<std::size_t, std::vector<std::uint32_t>> rows;
    // Another thread may still be reading it.
    Table *previous = nullptr;
  };

  // Catalog assignment, like destruction, requires exclusive ownership.
  // Tables are shared by readers only while that catalog remains stable.
  void reset() noexcept {
    for (auto *table = table_.exchange(nullptr, std::memory_order_acq_rel);
         table;)
      delete std::exchange(table, table->previous);
  }

  // Equal types have equal keys.
  static std::size_t key(const SemanticType &type) {
    std::size_t result = type.classId;
    const auto add = [&](std::size_t value) {
      result = (result ^ value) * 0x9e3779b97f4a7c15U;
    };
    for (const auto &argument : type.arguments.items()) {
      add(argument.kind);
      add(argument.classId);
      add(argument.enumId);
      add(argument.arguments.size());
    }
    for (const auto &value : type.valueArguments)
      add(value.value);
    return result;
  }

  template <class Row>
  const Table *current(const std::vector<Row> &rows) const {
    constexpr std::size_t worthwhile = 16;
    auto *table = table_.load(std::memory_order_acquire);
    if (rows.size() < worthwhile ||
        (table && rows.size() <= table->size + table->size / 2))
      return table;
    auto fresh = std::make_unique<Table>();
    fresh->size = rows.size();
    for (std::size_t i = 0; i < rows.size(); ++i)
      fresh->rows[key(rows[i].type)].push_back(static_cast<std::uint32_t>(i));
    fresh->previous = table;
    if (table_.compare_exchange_strong(table, fresh.get(),
                                       std::memory_order_acq_rel))
      return fresh.release();
    return table;
  }

  mutable std::atomic<Table *> table_ = nullptr;
};

} // namespace lang
