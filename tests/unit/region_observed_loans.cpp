// Provenance queries require read-only loan holdings even when no access can
// conflict; the independent verifier rejects a missing observed batch.
#include "../../src/compiler/regions/problem.h"
#include "unit_test.h"

GTI_UNIT_TEST(region_observed_loan_holdings) {
  using namespace lang::regions;
  Problem problem;
  problem.blocks = {{0, 2, {}}};
  problem.pointCount = 3;
  problem.regions = {{.universal = true}, {.variable = 0}};
  problem.variables = {{{1}, {}, {2}, {}, {}, {}}};
  problem.loans = {{1, 0, {7, {}}, false, false, true}};
  auto solution = solve(problem);
  if (verifySolution(problem, solution) || solution.batches.empty() ||
      solution.batches[0].sources != std::vector<std::uint32_t>{0} ||
      solution.batches[0].holdings.empty())
    return 1;
  solution.batches.clear();
  if (!verifySolution(problem, solution))
    return 2;
  problem.loans[0].observe = false;
  solution = solve(problem);
  if (verifySolution(problem, solution) || !solution.batches.empty())
    return 3;
  return 0;
}
