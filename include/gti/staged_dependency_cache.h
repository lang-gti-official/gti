#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lang {

// Request-local access to a previous, authenticated build. The driver proves
// the declaration environment and marks only dependencies whose entire input
// graph is fixed. A result from this build never answers a query in it.
class StagedDependencyCache {
public:
  static constexpr char programPrefix[] = "program-v2:";
  void prepare(std::string identity, std::vector<bool> fixedUnits,
               std::string_view authenticated,
               std::vector<bool> programUnits = {});
  [[nodiscard]] bool fixed(std::size_t unit) const {
    return unit && unit < fixedUnits.size() && fixedUnits[unit];
  }
  // Interpreter programs may also depend on application modules whose
  // complete source and imports are bound to the authenticated outline.
  // This gives no authority to import a saved expansion or constant.
  [[nodiscard]] bool fixedForProgram(std::size_t unit) const {
    return unit && unit < programUnits.size() && programUnits[unit];
  }
  [[nodiscard]] std::string_view find(const std::string &key) const;
  void retain(const std::string &key, std::string_view value);
  [[nodiscard]] std::string snapshot();
  std::size_t expansions = 0;
  std::size_t programs = 0;
  std::size_t constants = 0;

private:
  std::string identity;
  std::vector<bool> fixedUnits, programUnits;
  std::unordered_map<std::string, std::string> previous, current;
  std::size_t bytes = 0;
};

} // namespace lang
