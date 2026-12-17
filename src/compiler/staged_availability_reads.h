#pragma once

#include <algorithm>
#include <compare>
#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

namespace lang {

class Stmt;

// The completion facts a staged preparation read (see StagedConstantResults
// in semantic_analyzer_impl.h): a closure or result depends on the
// completion state only through these, so it is reused wherever each still
// reads the same.
struct StagedAvailabilityReads {
  // A constexpr definition or constructor a decision consulted: whether it
  // was a completed definition, and whether it was declared before the
  // current declaration.
  struct Declaration {
    const Stmt *declaration = nullptr;
    bool constructor = false;
    bool analyzed = false;
    bool visible = false;
    auto operator<=>(const Declaration &) const = default;
  };
  // An HIR completion query by identity: whether a completed definition has
  // this identity, and whether a visible one does.
  struct Completion {
    bool constructor = false;
    std::size_t id = 0;
    bool completed = false;
    bool visible = false;
    auto operator<=>(const Completion &) const = default;
  };
  std::vector<Declaration> declarations;
  std::vector<Completion> completions;
  // False when the preparation also observed an input these reads do not
  // describe (a saved result keyed on whole visible sets): then only an
  // equal whole environment proves reuse.
  bool exact = true;
};

// The completed identities where a lookup happens, each list sorted.
struct StagedCompletionState {
  std::vector<std::size_t> functions;
  std::vector<std::size_t> visibleFunctions;
  std::vector<std::size_t> constructors;
  std::vector<std::size_t> visibleConstructors;
};

// The analysing visitor's view of one declaration.
struct StagedDeclarationView {
  std::function<bool(const Stmt *, bool constructor)> analyzed;
  std::function<bool(const Stmt *)> visible;
};

// What each consulted declaration and completion query reads here, sorted
// and without duplicates.
[[nodiscard]] inline StagedAvailabilityReads stagedAvailabilityReadsOf(
    const std::vector<std::pair<const Stmt *, bool>> &declarations,
    const std::vector<std::pair<bool, std::size_t>> &completions,
    const StagedDeclarationView &view, const StagedCompletionState &state) {
  StagedAvailabilityReads reads;
  for (const auto &[declaration, constructor] : declarations)
    reads.declarations.push_back(
        {.declaration = declaration,
         .constructor = constructor,
         .analyzed = view.analyzed(declaration, constructor),
         .visible = view.visible(declaration)});
  const auto in = [](const std::vector<std::size_t> &ids, std::size_t id) {
    return std::binary_search(ids.begin(), ids.end(), id);
  };
  for (const auto &[constructor, id] : completions)
    reads.completions.push_back(
        {.constructor = constructor,
         .id = id,
         .completed =
             constructor ? in(state.constructors, id) : in(state.functions, id),
         .visible = constructor ? in(state.visibleConstructors, id)
                                : in(state.visibleFunctions, id)});
  std::ranges::sort(reads.declarations);
  reads.declarations.erase(std::ranges::unique(reads.declarations).begin(),
                           reads.declarations.end());
  std::ranges::sort(reads.completions);
  reads.completions.erase(std::ranges::unique(reads.completions).begin(),
                          reads.completions.end());
  return reads;
}

// Whether exact `reads` read the same here. Inexact reads never hold: their
// entry needs an equal whole environment instead.
[[nodiscard]] inline bool
stagedAvailabilityReadsHold(const StagedAvailabilityReads &reads,
                            const StagedDeclarationView &view,
                            const StagedCompletionState &state) {
  if (!reads.exact)
    return false;
  std::vector<std::pair<const Stmt *, bool>> declarations;
  for (const auto &read : reads.declarations)
    declarations.emplace_back(read.declaration, read.constructor);
  std::vector<std::pair<bool, std::size_t>> completions;
  for (const auto &read : reads.completions)
    completions.emplace_back(read.constructor, read.id);
  const auto now =
      stagedAvailabilityReadsOf(declarations, completions, view, state);
  return now.declarations == reads.declarations &&
         now.completions == reads.completions;
}

} // namespace lang
