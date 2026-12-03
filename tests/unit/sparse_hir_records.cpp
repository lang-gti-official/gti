// Ordinary HIR values and statements carry only handles for sparse records.
#include "gti/hir.h"
#include "unit_test.h"

GTI_UNIT_TEST(sparse_hir_records) {
  using namespace lang;
  static_assert(sizeof(HirValue::noNormalBorrowResultProof) <=
                2 * sizeof(void *));
  static_assert(sizeof(HirStatement::rangeIteration) <= 2 * sizeof(void *));
  HirStatement statement;
  if (HirValue{}.noNormalBorrowResultProof || statement.rangeIteration)
    return 1;
  statement.rangeIteration = std::make_shared<const HirRangeIteration>(
      HirRangeIteration{.arrayLength = 13});
  const auto copy = statement;
  statement.rangeIteration.reset();
  return !copy.rangeIteration || copy.rangeIteration->arrayLength != 13;
}
