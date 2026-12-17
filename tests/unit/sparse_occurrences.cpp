// Snapshot copies share occurrence tables, while call payloads have independent
// value semantics.
#include "gti/frontend.h"
#include "unit_test.h"

GTI_UNIT_TEST(sparse_occurrences) {
  using namespace lang;
  static_assert(sizeof(SemanticOccurrence::selectedCall) <= 2 * sizeof(void *));
  static_assert(sizeof(SemanticOccurrence::selectedConstruction) <=
                2 * sizeof(void *));
  auto result = Frontend().analyze(
      "occurrences.gti",
      "int id(int n) { return n; } int main() { return id(3); }");
  if (!result.canGenerateCode())
    return 1;
  const auto entry = result.sourceGraph.entryUnit();
  const auto &original = result.semantics.database().occurrences(entry);
  const auto copy = result.semantics.database();
  if (original.empty() || copy.occurrences(entry).data() != original.data())
    return 1;
  for (const auto &item : original) {
    if (!item.selectedCall)
      continue;
    auto edited = item;
    edited.selectedCall->function = 0;
    if (!item.selectedCall->function || edited.selectedCall->function != 0)
      return 1;
    edited.selectedCall.reset();
    return !item.selectedCall || edited.selectedCall.has_value();
  }
  return 1;
}
