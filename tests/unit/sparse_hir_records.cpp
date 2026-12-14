// Ordinary HIR values and statements carry only handles for sparse records.
#include "gti/hir.h"
#include "gti/mir.h"
#include "unit_test.h"

GTI_UNIT_TEST(sparse_hir_records) {
  using namespace lang;
  static_assert(sizeof(HirValue::noNormalBorrowResultProof) <=
                2 * sizeof(void *));
  static_assert(sizeof(HirStatement::rangeIteration) <= 2 * sizeof(void *));
  static_assert(sizeof(HirValue::callPlan) <= 2 * sizeof(void *));
  static_assert(sizeof(MirInstruction::receiver) <= 2 * sizeof(void *));
  HirValue value;
  value.callPlan = HirCallPlan{};
  auto other = value;
  if (!other.callPlan || &*other.callPlan == &*value.callPlan)
    return 1;
  HirStatement statement;
  if (HirValue{}.noNormalBorrowResultProof || statement.rangeIteration)
    return 1;
  statement.rangeIteration = std::make_shared<const HirRangeIteration>(
      HirRangeIteration{.arrayLength = 13});
  const auto copy = statement;
  statement.rangeIteration.reset();
  return !copy.rangeIteration || copy.rangeIteration->arrayLength != 13;
}
