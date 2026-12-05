#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

namespace lang {
struct HirBody;
// Owned by one project compilation. Only the assignment of HIR values to
// full expressions is reusable. Root selection, cleanup and source proofs
// always come from the current semantic model.
class HirExpressionCache {
public:
  std::string key(const HirBody &) const;
  bool apply(const std::string &key, HirBody &);
  void remember(std::string key, const HirBody &);
  std::string snapshot() const;
  void restore(std::string_view bytes);
  void importSnapshot(std::string_view bytes);
  std::size_t restoredHits() const { return hits; }

private:
  struct Row {
    std::string groups;
    bool restored;
    bool used;
  };
  std::unordered_map<std::string, Row> rows;
  std::unordered_map<std::string, Row> packageRows;
  std::size_t size = 0;
  std::size_t packageSize = 0;
  std::size_t hits = 0;
};
} // namespace lang
