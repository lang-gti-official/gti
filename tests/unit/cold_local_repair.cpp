// Only a clean concrete body resolving the requested declaration can clear a
// completed spelling error.
#include "gti/frontend.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(cold_local_repair) {
  using namespace lang;
  const auto path = (std::filesystem::current_path() / "lookup.gti").string();
  auto check = [&](std::string text, std::string expected, bool early,
                   bool valid) {
    const auto declaration = text.find(expected);
    const std::string_view reference = "counter";
    const auto use = text.rfind(reference);
    FrontendOptions options;
    options.toolingOccurrences = true;
    options.editedRange = EditedLookupRange{
        .start = use,
        .end = use + reference.size(),
        .recheck = true,
        .requiredLocal =
            SourceSpan{path, declaration, declaration + expected.size(), 1}};
    options.stopAfter = FrontendPhase::Parsing;
    auto parsed = Frontend(options).analyze(path, text);
    options.stopAfter = FrontendPhase::Mir;
    bool cleared = false;
    auto result = Frontend(options).analyzeParsed(
        path, std::move(parsed),
        [&](Frontend::DiagnosticStage stage, const FrontendResult &,
            const SemanticModel &, std::span<const Diagnostic> diagnostics) {
          if (stage == Frontend::DiagnosticStage::Lookup && diagnostics.empty())
            cleared = true;
        });
    if (cleared == early && result.canGenerateCode() == valid)
      return true;
    std::cerr << text << " early " << cleared << " valid "
              << result.canGenerateCode() << '\n';
    for (auto &d : result.diagnostics)
      std::cerr << d.message << '\n';
    return false;
  };
  const std::string both =
      "int read(int counter, int other) { return counter; }";
  if (!check(both, "counter", true, true) ||
      !check(both, "other", false, true) ||
      !check("int read(){ int counter = 2; return counter; }", "counter", true,
             true) ||
      !check("int read(bool counter){return counter;}", "counter", false,
             false) ||
      !check("T read<T>(T counter){return counter;}", "counter", false, true))
    return 1;
  return 0;
}
