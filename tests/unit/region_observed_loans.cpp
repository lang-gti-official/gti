// Provenance queries require read-only loan holdings even when no access can
// conflict; the independent verifier rejects a missing observed batch.
#include "../../src/compiler/regions/problem.h"
#include "unit_test.h"

#include <string_view>

GTI_UNIT_TEST(region_observed_loan_holdings) {
  using namespace lang::regions;
  const auto wrong = [](const Problem &problem, const Solution &solution,
                        std::string_view reason) {
    const auto found = verifySolution(problem, solution);
    return found && found->contains(reason);
  };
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
  if (!wrong(problem, solution, "an observed borrow was not solved"))
    return 2;
  problem.loans[0].observe = false;
  solution = solve(problem);
  if (verifySolution(problem, solution) || !solution.batches.empty())
    return 3;
  Problem callers;
  callers.blocks = {{0, 2, {}}};
  callers.pointCount = 3;
  callers.regions = {{.universal = true},
                     {.universal = true, .observe = true},
                     {.variable = 0}};
  callers.variables = {{{2}, {}, {2}, {}, {}, {}}};
  callers.flows = {{0, 1, 2}};
  solution = solve(callers);
  if (verifySolution(callers, solution) || !solution.missing.empty() ||
      solution.batches.size() != 1 || !solution.batches[0].callers ||
      solution.batches[0].sources != std::vector<std::uint32_t>{1})
    return 4;
  auto empty = solution;
  empty.batches[0].holdings.clear();
  if (!verifySolution(callers, empty))
    return 5;
  solution.batches.clear();
  if (!wrong(callers, solution, "an observed caller lifetime was not solved"))
    return 7;
  callers.flows.clear();
  solution = solve(callers);
  if (verifySolution(callers, solution) || solution.batches.empty())
    return 8;
  solution.batches[0].holdings.clear();
  if (!wrong(callers, solution,
             "an observed caller source is not accounted for"))
    return 9;
  callers.regions[1].observe = false;
  solution = solve(callers);
  if (verifySolution(callers, solution) || !solution.batches.empty())
    return 6;
  return 0;
}
