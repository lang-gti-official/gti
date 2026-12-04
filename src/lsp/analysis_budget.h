#pragma once

#include <algorithm>
#include <cstddef>

namespace lang::lsp {

// The scheduler holds its state mutex across admission and release. Costs are
// source bytes, used as a proxy for the much larger expanded frontend graph.
class AnalysisBudget {
public:
  static constexpr std::size_t capacity = 1024 * 1024;

  static std::size_t charge(std::size_t rootBytes, std::size_t loadedBytes) {
    return std::min(capacity, std::max(rootBytes, loadedBytes));
  }

  bool fits(std::size_t charge) const {
    return active <= capacity - charge;
  }

  void admit(std::size_t charge) { active += charge; }
  void release(std::size_t charge) { active -= charge; }

private:
  std::size_t active = 0;
};

} // namespace lang::lsp
