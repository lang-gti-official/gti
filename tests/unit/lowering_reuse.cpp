// Edited callers and leaves give what a fresh analysis gives.
#include "gti/driver/compilation.h"
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "gti/mir_verification_cache.h"
#include "gti/source_loader.h"
#include "unit_test.h"
#include <iostream>

GTI_UNIT_TEST(lowering_edits) {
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
    options.mirVerificationCache = std::make_shared<MirVerificationCache>();
    auto check = [&](std::string edit, std::string factor, bool success = true,
                     std::string start = "from") {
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
      auto result = run(options);
      auto expected = run(fresh);
      if (result.diagnostics != expected.diagnostics ||
          result.canGenerateCode() != success ||
          expected.canGenerateCode() != success ||
          (success && MirPrinter().print(result.mir) !=
                          MirPrinter().print(expected.mir))) {
        std::cerr << editor << " " << edit << '\n';
        for (auto &d : result.diagnostics)
          std::cerr << d.message << '\n';
        return false;
      }
      return true;
    };
    // The imported transition module uses an interpolation formula.
    // Shift the return's source line, introduce an error, undo and edit the
    // leaf.
    if (!check("1", "3") || !check("222", "3") ||
        !check("missing", "3", false) || !check("222", "3") ||
        !check("4", "5") || !check("4", "5", true, "to"))
      return 1;
  }
  const auto path = root / "driver.gti";
  auto cache = std::make_shared<MirVerificationCache>();
  const auto request =
      driver::CompilationRequest(path, {}, TargetInfo::host(),
                                 OptimizationLevel::O0, CppStandard::Cpp20)
          .withFrontendReuse({.mir = cache});
  auto run = [&](std::string expression, std::string argument) {
    SourceLoader loader;
    driver::CompilationInputs inputs;
    inputs.sourceGraph = loader.load(
        path,
        "int leaf(int n){return " + expression +
            ";} int other(int n){return leaf(n);} int main(){return other(" +
            argument + ");}");
    inputs.sources = loader.sources();
    inputs.sourceValid = !loader.hadError();
    return driver::checkCompilation(request, std::move(inputs), nullptr)
        .succeeded();
  };
  return run("n", "2") && run("n", "3") && run("18 / n", "4") &&
                 run("18 / n", "5")
             ? 0
             : 1;
}
