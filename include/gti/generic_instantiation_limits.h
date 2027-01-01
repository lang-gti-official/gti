#pragma once

#include <algorithm>
#include <cstddef>

namespace lang {

// Compilation resource policy shared by concrete discovery and prerequisite
// semantic body queries. Exact recursive instances do not consume another
// discovery step; these are not a termination proof or a cache capacity.
struct GenericInstantiationLimits {
  static constexpr std::size_t maximumDepth = 64;
  // The types that one concrete type may name, counting repeats. The depth
  // alone does not bound the work: `Node<Both<T, T>>` doubles at each step. A
  // type of this size already takes seconds to compile.
  static constexpr std::size_t maximumTypeSize = std::size_t{1} << 15;
};

// Whether `type` names more than `budget` types, counting repeats. Stops
// counting there.
template <class Type>
[[nodiscard]] bool typeExceeds(const Type &type, std::size_t &budget) {
  if (budget == 0)
    return true;
  --budget;
  return std::ranges::any_of(type.arguments, [&](const Type &argument) {
    return typeExceeds(argument, budget);
  });
}

template <class Type> [[nodiscard]] bool exceedsTypeSize(const Type &type) {
  std::size_t budget = GenericInstantiationLimits::maximumTypeSize;
  return typeExceeds(type, budget);
}

} // namespace lang
