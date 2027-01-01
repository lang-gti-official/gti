#pragma once

#include <cstdint>
#include <string_view>

namespace gti_test {
// FNV-1a. gti-test and gti_unit_tests choose the shard of a case by it, so a
// new case never moves another one. It must not change between builds.
inline std::uint64_t stableHash(std::string_view text) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}
} // namespace gti_test
