#pragma once

// Which region each place of a lifetime scheme has (RFC 0021), judged without
// the code that builds schemes: from the written types, from the borrow
// contracts that today's checker derives, and from a second, naive
// substitution. Slots that merely line up do not pass.
//
// In three places it takes the producer's rule as given, so only the cases with
// exact expectations check them. Keep this list short:
// - a closure's signature repeats the lifetimes of its captures;
// - an enum's default type argument repeats an earlier argument's;
// - an unwritten text result of a method borrows the receiver (LC-6), even
//   where its body returns a parameter.

#include "gti/region_scheme.h"
#include "gti/semantic_model.h"

#include <string>
#include <vector>

namespace gti_test {

// What is wrong with the regions of one declaration's scheme.
[[nodiscard]] std::vector<std::string>
judgeRegionChoice(const lang::RegionScheme &scheme,
                  lang::RegionSchemeProvider &schemes,
                  const lang::SemanticModel &model);

// What is wrong with `result`, `type` after `substitution`.
[[nodiscard]] std::vector<std::string>
judgeSubstitution(const lang::RegionType &type,
                  const lang::RegionSubstitution &substitution,
                  const lang::RegionType &result);

// How many places the two judges compared, so that a judge that compares
// nothing is noticed.
struct RegionChoiceCounts {
  std::size_t written = 0;
  std::size_t unwritten = 0;
  std::size_t results = 0;
  // Unwritten text results of methods that return a parameter today.
  std::size_t textFromReceiver = 0;
  std::size_t members = 0;
  std::size_t substituted = 0;
};
[[nodiscard]] RegionChoiceCounts &regionChoiceCounts();

} // namespace gti_test
