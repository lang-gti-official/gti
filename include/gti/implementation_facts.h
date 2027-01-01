#pragma once

#include <map>
#include <set>
#include <string>

namespace lang {

// All that a check takes from one implementation of a dynamic view, which is
// all that an edited program has to know of one that it leaves out.
struct ImplementationFacts {
  // It cannot carry a checked borrow.
  bool borrowFree = false;
  // Its cleanup writes only the object and its own storage.
  bool privateCleanup = false;
  // The views, by persistent class shape, whose implementations decide whether
  // that stays true.
  std::set<std::string> holds, destroys;
  bool operator==(const ImplementationFacts &) const = default;
};

// By persistent class shape.
using ImplementationSet = std::map<std::string, ImplementationFacts>;

} // namespace lang
