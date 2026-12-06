// Verified package bodies keep lexical visibility when checked on demand.
#include "../temporary_directory.h"
#include "gti/frontend.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>

GTI_UNIT_TEST(checked_package_demand) {
  using namespace lang;
  const auto root = gti_test::temporaryDirectory();
  const auto entry = root / "main.gti";
  const auto dependency = root / "helpers.gti";
  const std::string helper =
      "export module example.helpers;\n"
      "constexpr int earlier = 7;\n"
      "export int used() { int value = earlier; return value; }\n"
      "export int unused() { return 11; }\n"
      "export int without_record() { return 12; }\n";
  auto check = [&](bool verified, bool complete, bool late) {
    const auto text = late ? helper + "constexpr int later = 9;\n" : helper;
    auto source = text;
    if (late)
      source.replace(source.find(" = earlier;"), 11, " = later;");
    SourceLoader loader;
    auto graph = loader.load(
        entry, "import \"helpers.gti\"; int main() { return used(); }", {},
        {{dependency.string(), source}}, {}, std::nullopt,
        {{.identity = "example-1",
          .name = "example",
          .packageRoot = root,
          .sourceRoot = root}});
    const auto id = graph.sourceUnitForPath(dependency.string());
    if (loader.hadError() || !id || graph.isCompilerTrusted(id)) {
      for (const auto &d : loader.errors())
        std::cerr << d.message << '\n';
      return false;
    }
    if (verified) {
      auto records = std::make_shared<CheckedPackageFunctions>();
      records->try_emplace(source.find("used()"));
      records->try_emplace(source.find("unused()"));
      graph.markVerifiedPackageBodies(id, records, nullptr);
    }
    FrontendWorkMetrics work;
    FrontendOptions options;
    options.workMetrics = &work;
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
    options.trustedBodies = complete ? TrustedBodyAnalysis::Complete
                                     : TrustedBodyAnalysis::Reachable;
    auto result = Frontend(options).analyzeLoaded(entry, std::move(graph),
                                                  loader.sources());
    if (late)
      return std::ranges::any_of(result.diagnostics, [](const auto &d) {
        return d.code == "GTI-S2001" &&
               d.message.find("later") != std::string::npos;
      });
    if (!result.canGenerateCode() || work.semanticDemandFallbacks ||
        work.semanticDeferredBodies != (verified && !complete ? 2u : 0u) ||
        work.semanticAnalyzedDeferredBodies !=
            (verified && !complete ? 1u : 0u)) {
      std::cerr << "deferred=" << work.semanticDeferredBodies
                << " checked=" << work.semanticAnalyzedDeferredBodies << '\n';
      for (const auto &d : result.diagnostics)
        std::cerr << d.code << ' ' << d.message << '\n';
      return false;
    }
    return true;
  };
  return check(false, false, false) && check(true, false, false) &&
                 check(true, true, false) && check(true, false, true)
             ? 0
             : 1;
}
