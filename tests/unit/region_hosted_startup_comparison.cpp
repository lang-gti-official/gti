// Generated startup coverage is derived after the provider has expired;
// absent target judgments and malformed schedules never count as an empty row.
#include "../verified_mir_test_access.h"
#include "gti/mir_verifier.h"
#include "gti/region_check.h"
#include "gti/region_link_records.h"
#include "unit_test.h"

#include <filesystem>
#include <optional>

GTI_UNIT_TEST(region_global_hosted_startup_comparison) {
  gti_unit::useEarlierBorrowCheck(
      "the report of the native check beside the earlier one");

  using namespace lang;
  std::optional<RegionCheckReport> checked;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    checked = checkRegions(hir, mir, schemes, true);
    settleRegionBodies(hir, mir, schemes, *checked);
  };
  auto built =
      Frontend(options).analyze("startup.gti", "int main() { return 0; }");
  if (!gti_test::accepted(built) || !checked ||
      !built.mir.hostedStartupPlan() || !built.mir.hostedStartup() ||
      !gti_test::verifyMir(built.mir).valid())
    return 1;
  // Provider was only borrowed inside inspectMir, not retained by the test.
  if (hostedStartupRegionComparison(built))
    return 2; // No exported private judgments yet.
  (void)recordRegionRows(built, *checked, false, RegionRecordMode::Store);
  const auto baseline = hostedStartupRegionComparison(built);
  if (!baseline || !baseline->determined || !baseline->globals.known ||
      !baseline->pairs.empty() || !baseline->globals.outputs.empty() ||
      !built.regionLinkJudgments || built.regionLinkJudgments->size() != 1)
    return 3;
  const auto original = *built.regionLinkJudgments;
  const auto name = original.begin()->first;
  const MirBodyAddress entry{MirBodyKind::Function,
                             built.mir.hostedStartupPlan()->entry};
  const auto published = *built.mir.regionRelations(entry);
  const auto restore = [&] {
    built.regionLinkJudgments = original;
    built.mir.recordRegionRelations(entry, published);
  };
  built.regionLinkJudgments->clear();
  if (hostedStartupRegionComparison(built))
    return 4;
  restore();
  built.regionLinkJudgments.reset();
  if (hostedStartupRegionComparison(built))
    return 5;
  restore();
  // Synthetic target-row controls, distinct from real source judgments.
  // Mutate both published and captured rows so refusal is not just inequality.
  for (unsigned kind = 0; kind != 4; ++kind) {
    auto row = published;
    if (kind == 0)
      row.globals.known = false;
    else if (kind == 1)
      row.globals.outputs.push_back(
          {RegionGlobalOutput::Kind::Result, 0, {"global", {}}, false, false});
    else if (kind == 2)
      row.pairs.emplace_back(0, staticRelationPosition);
    else
      row.determined = false;
    built.regionLinkJudgments->at(name) = row;
    built.mir.recordRegionRelations(entry, row);
    if (hostedStartupRegionComparison(built))
      return 6 + kind;
    restore();
  }
  built.mir.recordRegionRelations(entry, {});
  if (hostedStartupRegionComparison(built))
    return 10;
  restore();
  // A target's unresolved callback obligation survives; startup cannot settle
  // it.
  auto conditional = published;
  conditional.globals.invokesNativeCallbacks = true;
  conditional.globals.obligations.push_back(
      {RegionGlobalObligation::Family::NativeCallbacks,
       {"global", {}},
       false,
       "borrow",
       "call"});
  built.regionLinkJudgments->at(name) = conditional;
  built.mir.recordRegionRelations(entry, conditional);
  const auto retained = hostedStartupRegionComparison(built);
  if (!retained ||
      retained->globals.obligations != conditional.globals.obligations ||
      !retained->globals.invokesNativeCallbacks)
    return 11;
  restore();

  auto &plan =
      const_cast<MirHostedStartupPlan &>(*built.mir.hostedStartupPlan());
  const auto savedPlan = plan;
  for (unsigned kind = 0; kind != 4; ++kind) {
    if (kind == 0)
      plan.entry = 0;
    else if (kind == 1)
      plan.operations.front().kind = MirHostedStartupOperationKind::Count;
    else if (kind == 2)
      plan.operations.push_back(plan.operations.front());
    else
      plan.operations.front().instruction = 0;
    // Keep mirValid unchanged to prove a stale producer boolean is
    // insufficient.
    if (gti_test::verifyMir(built.mir).valid() ||
        hostedStartupRegionComparison(built))
      return 12 + kind;
    plan = savedPlan;
  }
  built.inspectionGap = "missing generated cleanup";
  if (hostedStartupRegionComparison(built))
    return 16;
  built.inspectionGap.clear();
  if (!hostedStartupRegionComparison(built))
    return 17;
  return 0;
}

// Argument startup really contains constructor/append/drop operations. Until
// all their private rows are available it remains incomplete, even with main's
// row.
GTI_UNIT_TEST(region_global_hosted_startup_argument_gap) {
  gti_unit::useEarlierBorrowCheck(
      "the report of the native check beside the earlier one");

  using namespace lang;
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  std::optional<RegionCheckReport> checked;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    checked = checkRegions(hir, mir, schemes, true);
    settleRegionBodies(hir, mir, schemes, *checked);
  };
  auto built = Frontend(options).analyze("startup-args.gti", R"(
import std.vector;
import std.string;
int main(int count, std::vector<std::string> arguments) { return count; }
)",
                                         {root / "stdlib" / "prelude.gti"}, {},
                                         {root / "stdlib"});
  if (!gti_test::accepted(built) || !built.mir.hostedStartupPlan() ||
      !gti_test::verifyMir(built.mir).valid())
    return 1;
  const auto &plan = *built.mir.hostedStartupPlan();
  if (!plan.vectorConstructor || !plan.stringConstructor ||
      !plan.appendFunction)
    return 2;
  if (!checked)
    return 4;
  (void)recordRegionRows(built, *checked, false, RegionRecordMode::Store);
  const auto identity =
      checked->names.at({MirBodyKind::Function, plan.entry}).instance;
  if (!built.regionLinkJudgments ||
      !built.regionLinkJudgments->contains(identity))
    return 5;
  std::erase_if(*built.regionLinkJudgments,
                [&](const auto &entry) { return entry.first != identity; });
  if (hostedStartupRegionComparison(built))
    return 3;
  return 0;
}
