// Repeated concrete borrow-result requests do not recheck an early body after
// many other exact instantiations have been queried in the same analysis.
#include "gti/frontend.h"
#include "gti/work_census.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
#include <string>
#include <utility>

GTI_UNIT_TEST(complete_borrow_query_retention) {
  using namespace lang;
  const auto path =
      std::filesystem::current_path() / "borrow-query-retention.gti";
  FrontendWorkMetrics metrics;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.workMetrics = &metrics;
  const auto program = [](std::size_t count) {
    std::string source =
        "enum Slot { item(int& value), empty };\n"
        "Slot make<uint64_t N>(int& value) { return Slot::item(value); }\n"
        "int main() { int value = 1;\n";
    for (std::size_t index = 0; index < count; ++index)
      source += "  auto slot" + std::to_string(index) + " = make<" +
                std::to_string(index) + ">(value);\n";
    return source;
  };
  const auto check = [&](std::size_t count, bool repeatFirst) {
    auto source = program(count);
    if (repeatFirst)
      source += "  auto again = make<0>(value);\n";
    source += "  return 0;\n}\n";
    metrics.clear();
    const auto result = Frontend(options).analyze(path, std::move(source));
    if (!result.semanticValid)
      for (const auto &diagnostic : result.diagnostics)
        std::cerr << diagnostic.code << " " << diagnostic.message << '\n';
    return std::pair{result.semanticValid,
                     metrics.instanceWork[WorkKind::SemanticFunctionInstance]};
  };

  // The 65 later value arguments evicted make<0> from the former 64-entry
  // journal. Repeating it checks an additional body there; a retained exact
  // summary answers it without an instance analysis.
  const auto initial = check(66, false);
  const auto replay = check(66, true);
  if (!initial.first || !replay.first || initial.second == 0 ||
      replay.second != initial.second) {
    std::cerr << "borrow summary instances: initial " << initial.second
              << ", replay " << replay.second << '\n';
    return 1;
  }
  // A summary is relative to its arguments. A hit must borrow from
  // the second owner here, even though an earlier call borrowed value.
  auto throughMir = options;
  throughMir.stopAfter = FrontendPhase::Mir;
  const auto conflict =
      Frontend(throughMir)
          .analyze(path, program(66) + "  mut int other = 4;\n"
                                       "  auto again = make<0>(other);\n"
                                       "  other = 5;\n"
                                       "  auto copy = again;\n"
                                       "  return 0;\n}\n");
  if (conflict.canGenerateCode() || conflict.diagnostics.size() != 1 ||
      conflict.diagnostics.front().code != "GTI-S2017") {
    std::cerr << "expected GTI-S2017, observed " << conflict.diagnostics.size()
              << " diagnostics\n";
    for (const auto &diagnostic : conflict.diagnostics)
      std::cerr << diagnostic.code << " " << diagnostic.message << '\n';
    return 1;
  }
  // Replaying 0 uses no new instance, but 66 exceeds the budget even
  // when earlier answers are still available.
  auto limited = options;
  limited.limits.genericInstances = 66;
  const auto exhausted = Frontend(limited).analyze(
      path, program(66) + "  auto again = make<0>(value);\n"
                          "  auto extra = make<66>(value);\n"
                          "  return 0;\n}\n");
  if (exhausted.semanticValid || exhausted.diagnostics.size() != 1 ||
      exhausted.diagnostics.front().code != "GTI-S2105") {
    std::cerr << "expected GTI-S2105, observed " << exhausted.diagnostics.size()
              << " diagnostics\n";
    for (const auto &diagnostic : exhausted.diagnostics)
      std::cerr << diagnostic.code << " " << diagnostic.message << '\n';
    return 1;
  }
  // Retention is bounded. A sequence longer than the cap must still complete
  // safely and report the same source-level result.
  const auto overCapacity = check(513, false);
  const auto evicted = check(513, true);
  if (!overCapacity.first || !evicted.first ||
      evicted.second != overCapacity.second + 1) {
    std::cerr << "over-capacity instances: initial " << overCapacity.second
              << ", replay " << evicted.second << '\n';
    return 1;
  }
  return 0;
}
