// Rebuild edited callers and compare warm scalar leaves with fresh verified
// MIR.
#include "gti/driver/compilation.h"
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "gti/mir_verification_cache.h"
#include "gti/source_loader.h"
#include "gti/work_census.h"
#include "unit_test.h"
#include <iostream>

GTI_UNIT_TEST(lowering_reuse) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const auto root = std::filesystem::current_path() / "framework";
  const auto api = root / "transition.gti";
  SourceOwnerDescriptor owner{.identity = "framework",
                              .name = "framework",
                              .packageRoot = root,
                              .sourceRoot = root,
                              .modules = {{"transition", api}}};
  for (bool editor : {false, true}) {
    FrontendOptions options;
    options.lowerEntryUnitOnly = editor;
    options.toolingOccurrences = editor;
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
    options.mirLoweringJobs = 4;
    auto fresh = options;
    FrontendWorkMetrics metrics;
    options.workMetrics = &metrics;
    options.mirVerificationCache = std::make_shared<MirVerificationCache>();
    auto check = [&](std::string edit, std::string factor, std::size_t hits,
                     bool success = true, std::string start = "from") {
      metrics.clear();
      auto run = [&](auto opts) {
        return Frontend(opts).analyze(
            root / "main.gti",
            "import transition; " + std::string(edit.size(), '\n') +
                "int stable(int n){return n * " + factor +
                " + 2;} float frame(float t){return mix(t,t,t);} int "
                "main(){return stable(" +
                edit + ");}",
            {},
            {{api.string(),
              "export module transition; export float mix(float from, float "
              "to, float progress) { return " +
                  start + " + (to - from) * progress; }"}},
            {}, {owner});
      };
      auto a = workCensus();
      auto result = run(options);
      auto b = workCensus();
      auto expected = run(fresh);
      auto c = workCensus();
      if (result.diagnostics != expected.diagnostics ||
          result.canGenerateCode() != success ||
          expected.canGenerateCode() != success ||
          metrics.hirBodyReuses != hits || metrics.mirRoundBodyReuses != hits ||
          (success && MirPrinter().print(result.mir) !=
                          MirPrinter().print(expected.mir))) {
        std::cerr << editor << " " << edit << " hits " << metrics.hirBodyReuses
                  << " " << metrics.mirRoundBodyReuses << '\n';
        for (auto &d : result.diagnostics)
          std::cerr << d.message << '\n';
        return false;
      }
      for (auto k : {WorkKind::HirFunction, WorkKind::MirBody})
        if (b[k] - a[k] + hits != c[k] - b[k])
          return false;
      return true;
    };
    // The imported transition module uses the Glazier interpolation formula.
    // Shift the return's source line, introduce an error, undo and edit the
    // leaf.
    if (!check("1", "3", 0) || !check("222", "3", 2) ||
        !check("missing", "3", 0, false) || !check("222", "3", 2) ||
        !check("4", "5", 1) || !check("4", "5", 1, true, "to"))
      return 1;
  }
  const auto path = root / "driver.gti";
  auto cache = std::make_shared<MirVerificationCache>();
  const auto request =
      driver::CompilationRequest(path, {}, TargetInfo::host(),
                                 OptimizationLevel::O0, CppStandard::Cpp20)
          .withFrontendReuse({.mir = cache});
  auto run = [&](std::string expression, std::string argument,
                 std::size_t hits) {
    SourceLoader loader;
    driver::CompilationInputs inputs;
    inputs.sourceGraph = loader.load(
        path,
        "int leaf(int n){return " + expression +
            ";} int other(int n){return leaf(n);} int main(){return other(" +
            argument + ");}");
    inputs.sources = loader.sources();
    inputs.sourceValid = !loader.hadError();
    auto before = cache->reusedLowerings();
    auto result = driver::checkCompilation(request, std::move(inputs), nullptr);

    return result.succeeded() && cache->reusedLowerings() - before == hits;
  };
  return run("n", "2", 0) && run("n", "3", 1) && run("18 / n", "4", 0) &&
                 run("18 / n", "5", 1)
             ? 0
             : 1;
}
