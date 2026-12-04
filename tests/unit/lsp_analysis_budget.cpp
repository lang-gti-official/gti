// Large refreshes yield capacity to an edit, while small analyses can overlap.
#include "../../src/lsp/analysis_budget.h"
#include "unit_test.h"

#include <stdexcept>

GTI_UNIT_TEST(lsp_bulk_refresh_capacity) {
  using lang::lsp::AnalysisBudget;
  AnalysisBudget budget;
  const auto large = AnalysisBudget::charge(32, 2 * AnalysisBudget::capacity);
  const auto small = AnalysisBudget::charge(AnalysisBudget::capacity / 4, 0);
  if (large != AnalysisBudget::capacity || !budget.fits(large))
    throw std::runtime_error("an oversized import graph must make progress");
  budget.admit(large);
  if (budget.fits(small))
    throw std::runtime_error("large verification overlapped another refresh");
  budget.release(large); // An interrupted refresh yields to the edit.
  budget.admit(small);
  if (budget.fits(large) || !budget.fits(small))
    throw std::runtime_error("foreground work must count toward admission");
  budget.release(small);
  if (!budget.fits(large))
    throw std::runtime_error("released capacity must admit a waiting root");
  return 0;
}
