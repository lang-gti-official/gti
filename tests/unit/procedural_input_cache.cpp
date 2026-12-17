// A warm caller must follow grammar changes behind unchanged imports.
#include "gti/formatter.h"
#include "gti/source_loader.h"
#include "unit_test.h"
#include <iostream>

GTI_UNIT_TEST(procedural_input_cache) {
  using namespace lang;
  namespace fs = std::filesystem;
  const auto root =
      fs::path(__FILE__).parent_path().parent_path().parent_path();
  const auto entry = root / "caller.gti";
  const auto cache = std::make_shared<FrontendCache>();
  const std::string main = R"(import "bridge.gti";
int main() { return view! { }; })";
  FrontendWorkMetrics metrics;
  const auto check = [&](bool source, bool alternate, bool warm, bool prose) {
    SourceLoader loader(&metrics, warm ? cache : nullptr);
    const std::string provider =
        "export module library;\nimport std.syntax;\n"
        "export #macro(proc) std::syntax::expr view(std::syntax::" +
        std::string(source ? "source" : "tokens") + " input) { return input; }";
    const auto graph = loader.load(
        entry,
        prose ?
              R"(import "bridge.gti";
int main() { return view! { Don't miss Café ☕ }; })"
              : main,
        {},
        {{(root / "bridge.gti").string(),
          "export module bridge;\nexport import \"" +
              std::string(alternate ? "second" : "library") + ".gti\";"},
         {(root / "library.gti").string(), provider},
         {(root / "second.gti").string(),
          "export module second;\nimport std.syntax;\n"
          "export #macro(proc) std::syntax::expr view(std::syntax::tokens t) { "
          "return t; }"}},
        {root / "stdlib"});
    const auto *unit = graph.findUnit(graph.entryUnit());
    const bool raw = source && !alternate;
    if (prose && !raw)
      return loader.hadError() && !loader.errors().empty() &&
                     loader.errors().front().code == "GTI-L0009"
                 ? std::uint64_t{1}
                 : std::uint64_t{};
    if (loader.hadError() || !unit || raw != !unit->proceduralText.empty()) {
      for (const auto &d : loader.errors())
        std::cerr << d.message << '\n';
      return std::uint64_t{};
    }
    return unit->syntaxDigest;
  };
  for (bool prose : {false, true}) {
    const auto raw = check(true, false, false, prose);
    const auto tokens = check(false, false, false, prose);
    if (!raw || !tokens || raw == tokens ||
        check(true, false, true, prose) != raw ||
        check(false, false, true, prose) != tokens ||
        check(true, false, true, prose) != raw ||
        check(true, true, true, prose) != tokens ||
        check(true, false, true, prose) != raw) {
      std::cerr << "stale procedural grammar on source or re-export edit\n";
      return 1;
    }
  }
  return metrics.lexCacheHits.empty() ? 1 : 0;
}

GTI_UNIT_TEST(procedural_input_formatting) {
  const lang::Formatter formatter;
  const std::string input = "int main(){return view! { Don't miss Café ☕\r\n  "
                            "https://example.org {42} };}";
  if (formatter.format(input) != input)
    return 1;
  const std::pair<std::size_t, std::size_t> prose[] = {
      {input.find(" Don't"), input.find("{42}")}};
  const auto formatted = formatter.format(input, prose);
  if (formatted == input ||
      formatted.find("{ Don't miss Café ☕\r\n  https://example.org {42} }") ==
          std::string::npos)
    return 1;
  const std::string ambiguous =
      "int main(){return view! { 0 /* }  +   1 */ };}";
  return formatter.format(ambiguous) == ambiguous ? 0 : 1;
}
