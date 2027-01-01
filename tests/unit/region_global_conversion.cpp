// Forming a stateless function pointer does not invoke its target's global
// effects; invoking the pointer still needs a complete linked target family.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <map>

GTI_UNIT_TEST(region_global_conversion_effects) {
  using namespace lang;
  RegionCheckReport report;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
  };
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto result =
      Frontend(options).analyze("global-conversion.gti", R"(
import std.functional;
mut int changed = 1;
void touched() { changed = 2; }
int formed() { std::function_ptr<void()> target{touched}; return 1; }
int invoked() { std::function_ptr<void()> target{touched}; target(); return 1; }
int main() { return formed() + invoked(); }
)",
                                {root / "prelude.gti"}, {}, {root});
  if (!gti_test::accepted(result) || !result.mirValid) {
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.message << '\n';
    return 1;
  }
  std::map<std::string, RegionGlobalEffects> rows;
  for (const auto &body : report.bodies)
    if (body.name == "formed" || body.name == "invoked" ||
        body.name == "touched") {
      if (body.verdict != RegionVerdict::Accepted || body.verification) {
        std::cerr << formatRegionReport({{body}}, true);
        return 2;
      }
      rows.emplace(body.name, body.row.globals);
    }
  if (rows.size() != 3 || !rows.at("touched").known ||
      rows.at("touched").accesses.writes.size() != 1)
    return 3;
  if (!rows.at("formed").known ||
      rows.at("formed").accesses != RegionGlobalAccesses{})
    return 4;
  // The program converts one function that this call can reach.
  return rows.at("invoked").known &&
                 rows.at("invoked").accesses == rows.at("touched").accesses
             ? 0
             : 5;
}
