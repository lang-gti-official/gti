#pragma once

#include <cstddef>

namespace lang {

// The parser and procedural prefix scanner expand each selector to a full
// qualified path. Charge a fixed token storage cost per copied segment, plus
// the written qualified spelling, before either starts expanding.
[[nodiscard]] inline bool usingGroupPrefixFits(std::size_t qualifiedPrefixBytes,
                                               std::size_t prefixSegments,
                                               std::size_t memberCount) {
  if (memberCount <= 1)
    return true;
  constexpr std::size_t maximumCopiedBytes = 1024 * 1024;
  constexpr std::size_t bytesPerSegment = 128;
  const auto bytesPerCopy = maximumCopiedBytes / (memberCount - 1);
  return qualifiedPrefixBytes <= bytesPerCopy &&
         prefixSegments <=
             (bytesPerCopy - qualifiedPrefixBytes) / bytesPerSegment;
}

} // namespace lang
