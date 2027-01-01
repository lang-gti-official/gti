#pragma once

#include <cstddef>
#include <functional>
#include <memory>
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
  struct ProjectUnit {
    std::string sourceDigest;
    std::vector<std::size_t> dependencies;
  };

  void setProjectUnits(std::vector<ProjectUnit> units);
  // Those that neither are nor import source that an edit can change.
  void setUneditable(std::vector<bool> units) {
    uneditableUnits = std::move(units);
  }
  [[nodiscard]] bool uneditable(std::size_t unit) const {
    return unit && unit < uneditableUnits.size() && uneditableUnits[unit];
  }
  // The driver authenticates this table independently of target-wide host
  // inputs. Only expansions whose reads will be revalidated can use it.
  void prepareObservedExpansions(std::string_view authenticated,
                                 std::vector<bool> independentUnits);
  [[nodiscard]] bool independentExpansion(std::size_t unit) const {
    return unit && unit < independentExpansionUnits.size() &&
           independentExpansionUnits[unit];
  }
  [[nodiscard]] std::string_view
  findObservedExpansion(const std::string &key) const;
  void retainObservedExpansion(const std::string &key, std::string_view value);
  [[nodiscard]] std::string observedExpansionSnapshot() const;
  [[nodiscard]] std::size_t expansionRoom(std::size_t keyBytes) const;
  // The deferred write shares the committed table's budget while it waits
  // for the body's attempt to succeed. Discarding an attempt frees its row.
  [[nodiscard]] std::function<void(StagedDependencyCache &)>
  deferExpansion(std::string key, std::string value, bool observed);
  [[nodiscard]] std::string_view projectMacroInput(std::size_t unit);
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
  std::vector<bool> fixedUnits, programUnits, uneditableUnits;
  std::vector<ProjectUnit> projectUnits;
  std::unordered_map<std::size_t, std::string> projectMacroInputs;
  using Rows = std::unordered_map<std::string, std::string>;
  Rows previous, current, observedPrevious, observedCurrent;
  std::vector<bool> independentExpansionUnits;
  void retain(Rows &rows, const std::string &key, std::string_view value);
  struct PendingExpansions;
  std::shared_ptr<PendingExpansions> pendingExpansions;
  std::size_t bytes = 0;
};

} // namespace lang
