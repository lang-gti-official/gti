// The shared arrays and ID sets MIR dataflow states use agree with std::vector
// and std::set under random writes, copies and joins. Copies share storage, so
// each step also checks the ones it did not touch.
#include "../../src/compiler/mir_flow_array.h"
#include "unit_test.h"

#include <iostream>
#include <random>
#include <set>

namespace {

using lang::mir_flow::SharedArray;
using lang::mir_flow::SharedIdSet;

bool arraysAgree(std::uint64_t seed) {
  std::mt19937_64 random(seed);
  const auto combine = [](std::uint8_t left, std::uint8_t right) {
    return static_cast<std::uint8_t>(left | right);
  };
  for (int round = 0; round < 20; ++round) {
    const std::size_t count = 1 + random() % (round % 2 == 0 ? 40 : 700);
    std::vector<SharedArray<std::uint8_t>> arrays(4, {count, 1});
    std::vector<std::vector<std::uint8_t>> references(
        4, std::vector<std::uint8_t>(count, 1));
    for (int step = 0; step < 400; ++step) {
      const std::size_t target = random() % 4, other = random() % 4;
      switch (random() % 8) {
      case 0:
        arrays[target] = arrays[other];
        references[target] = references[other];
        break;
      case 1: {
        auto joined = references[target];
        for (std::size_t index = 0; index < count; ++index)
          joined[index] = combine(joined[index], references[other][index]);
        const bool changed = joined != references[target];
        references[target] = joined;
        if (arrays[target].join(arrays[other], combine) != changed)
          return false;
        break;
      }
      default: {
        const std::size_t index = random() % count;
        const auto value = static_cast<std::uint8_t>(1u << (random() % 3));
        arrays[target].set(index, value);
        references[target][index] = value;
      }
      }
      for (std::size_t which = 0; which < arrays.size(); ++which) {
        if (arrays[which].size() != count)
          return false;
        for (std::size_t index = 0; index < count; ++index)
          if (arrays[which][index] != references[which][index])
            return false;
      }
    }
  }
  return true;
}

bool setsAgree(std::uint64_t seed) {
  std::mt19937_64 random(seed);
  for (int round = 0; round < 20; ++round) {
    // Limits at, below and above a word and a chunk boundary.
    const std::size_t limits[] = {0, 1, 63, 64, 65, 1023, 1024, 3000};
    const std::size_t limit = limits[round % 8];
    std::vector<SharedIdSet<std::size_t>> sets(4,
                                               SharedIdSet<std::size_t>(limit));
    std::vector<std::set<std::size_t>> references(4);
    for (int step = 0; step < 300; ++step) {
      const std::size_t target = random() % 4, other = random() % 4;
      const std::size_t id = 1 + random() % (limit + 1);
      switch (random() % 8) {
      case 0:
        sets[target] = sets[other];
        references[target] = references[other];
        break;
      case 1: {
        const std::size_t before = references[target].size();
        references[target].insert(references[other].begin(),
                                  references[other].end());
        if (sets[target].unionWith(sets[other]) !=
            (references[target].size() != before))
          return false;
        break;
      }
      case 2:
      case 3:
        sets[target].erase(id);
        references[target].erase(id);
        break;
      default:
        if (id <= limit) {
          sets[target].insert(id);
          references[target].insert(id);
        }
      }
      for (std::size_t which = 0; which < sets.size(); ++which)
        for (std::size_t probe = 1; probe <= limit; ++probe)
          if (sets[which].contains(probe) != references[which].contains(probe))
            return false;
    }
    if (sets.front().contains(limit + 5000))
      return false;
  }
  return true;
}

} // namespace

GTI_UNIT_TEST(mir_flow_array_agrees_with_vector) {
  for (std::uint64_t seed = 1; seed <= 3; ++seed)
    if (!arraysAgree(seed)) {
      std::cerr << "shared array disagrees, seed " << seed << '\n';
      return 1;
    }
  return 0;
}

GTI_UNIT_TEST(mir_flow_id_set_agrees_with_set) {
  for (std::uint64_t seed = 1; seed <= 3; ++seed)
    if (!setsAgree(seed)) {
      std::cerr << "shared ID set disagrees, seed " << seed << '\n';
      return 1;
    }
  return 0;
}
