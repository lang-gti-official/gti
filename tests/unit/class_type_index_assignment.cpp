// Assigning a program invalidates its cached class row positions, including
// duplicate types.
#include "gti/class_type_index.h"
#include "unit_test.h"

#include <iostream>
#include <vector>

namespace {
struct Row {
  lang::SemanticType type;
};
bool assignmentFindsFirst(bool move) {
  std::vector<Row> rows;
  for (lang::ClassId id = 1; id <= 20; ++id)
    rows.push_back({lang::SemanticType::classType(id)});
  lang::ClassTypeIndex index;
  const auto wanted = rows[15].type;
  if (index.find(rows, wanted) != rows.begin() + 15)
    return false;
  // A replacement catalog can reuse its allocation while changing the first
  // occurrence. The old cached row still matches, but is no longer first.
  rows[1].type = wanted;
  lang::ClassTypeIndex other;
  if (move)
    index = std::move(other);
  else
    index = other;
  return index.find(rows, wanted) == rows.begin() + 1;
}
} // namespace

GTI_UNIT_TEST(class_type_index_assignment) {
  if (!assignmentFindsFirst(false) || !assignmentFindsFirst(true)) {
    std::cerr << "assigned class index kept a stale row position\n";
    return 1;
  }
  return 0;
}
