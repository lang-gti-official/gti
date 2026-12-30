// What a constant or a macro runs is judged before it runs (RFC 0021).
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <string_view>

using namespace lang;

namespace {

// `wrong` changes storage that a view still borrows. `right` does it before.
constexpr const char *common = R"gti(
struct Pair<lifetime a> {
  int&<a> held;
  mut int count = 1;
  constexpr Pair(int&<a> held) : held(held) {}
};
struct View {
  int& value;
  constexpr View(int& value) : value(value) {}
};
constexpr int& own_of<lifetime a>(Pair<a>& pair) { return pair.count; }
constexpr void keep(mut std::vector<View>& out, Pair& pair) {
  out.push_back(View(own_of(pair)));
}
)gti";
constexpr const char *wrongBody = R"gti(
constexpr int wrong() {
  int a = 1;
  mut std::vector<View<_>> views{};
  mut Pair<_> pair{a};
  keep(views, pair);
  pair.count = 5;
  return views[0u64].value;
}
)gti";
constexpr const char *rightBody = R"gti(
constexpr int right() {
  int a = 1;
  mut std::vector<View<_>> views{};
  mut Pair<_> pair{a};
  pair.count = 5;
  keep(views, pair);
  return views[0u64].value;
}
)gti";

FrontendResult analyze(const std::string &main, const std::string &library = {},
                       FrontendPhase stop = FrontendPhase::Mir) {
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-region-constants-" + std::to_string(std::random_device{}()));
  std::filesystem::create_directory(directory);
  if (!library.empty())
    std::ofstream(directory / "library.gti") << library;
  std::ofstream(directory / "main.gti") << main;
  FrontendOptions options;
  options.nativeBorrowCheck = true;
  options.stopAfter = stop;
  auto result =
      Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                {standard / "prelude.gti"}, {}, {standard});
  std::filesystem::remove_all(directory);
  return result;
}

bool reports(const FrontendResult &result, std::string_view text) {
  return std::ranges::any_of(result.diagnostics, [&](const Diagnostic &one) {
    return one.severity == DiagnosticSeverity::Error &&
           (one.code == text || one.message.contains(text));
  });
}

constexpr std::string_view reason =
    "Cannot assign to storage while an overlapping borrow";
constexpr std::string_view refused =
    "The lifetime check refused code that this constant runs.";

int check(bool ok, const char *what, const FrontendResult &result) {
  if (ok)
    return 0;
  std::cerr << what << '\n';
  for (const Diagnostic &one : result.diagnostics)
    std::cerr << "  " << one.code << ' ' << one.message << '\n';
  return 1;
}

} // namespace

// Every place that needs a constant refuses the body, and none has its value.
GTI_UNIT_TEST(region_constants_run_after_the_check) {
  const std::string source =
      std::string("import std.vector;") + common + wrongBody;
  const std::string good =
      std::string("import std.vector;") + common + rightBody;
  int failures = 0;
  // Semantic analysis alone refuses it: no later phase has to.
  const auto wrong =
      analyze(source + "static_assert(wrong() == 6);\nint main() { return 0; }",
              {}, FrontendPhase::Semantics);
  failures += check(reports(wrong, reason) && reports(wrong, refused) &&
                        !reports(wrong, "GTI-S2079"),
                    "a wrong body gave an assertion its value", wrong);
  const auto extent = analyze(
      source + "constexpr int size = wrong();\nint main() { return 0; }", {},
      FrontendPhase::Semantics);
  failures += check(reports(extent, reason) && reports(extent, refused),
                    "a wrong body gave a variable its value", extent);
  const auto branch =
      analyze(source + "int main() { if constexpr (wrong() == 5) { return 1; } "
                       "return 0; }",
              {}, FrontendPhase::Semantics);
  failures += check(reports(branch, reason) && reports(branch, refused),
                    "a wrong body chose a branch", branch);
  const auto value =
      analyze(good + "static_assert(right() == 6);\nint main() { return 0; }",
              {}, FrontendPhase::Semantics);
  failures += check(reports(value, "GTI-S2079") && !reports(value, refused),
                    "a right body did not run", value);
  const auto right =
      analyze(good + "static_assert(right() == 5);\nint main() { return 0; }");
  failures += check(right.canGenerateCode(), "a right body was refused", right);
  return failures;
}

GTI_UNIT_TEST(region_constants_in_macros) {
  const auto library = [](const std::string &body, const std::string &call) {
    return std::string(
               "export module library;\nimport std.macro;\nimport std.string;\n"
               "import std.syntax;\nimport std.vector;\n") +
           common + body +
           "export #macro(proc) std::syntax::expr five(std::syntax::tokens "
           "input) {\n  int n = " +
           call +
           ";\n  if (n == 5) { return std::syntax::parse(std::syntax::literal("
           "\"5\", std::syntax::location(input, 0u64, 1u64))); }\n  return "
           "std::syntax::parse(std::syntax::literal(\"6\", "
           "std::syntax::location(input, 0u64, 1u64)));\n}\n";
  };
  const std::string main =
      "import \"library.gti\";\nstatic_assert(five!({1}) == 5);\n"
      "int main() { return 0; }\n";
  int failures = 0;
  const auto wrong =
      analyze(main, library(wrongBody, "wrong()"), FrontendPhase::Semantics);
  failures += check(!wrong.semanticValid && reports(wrong, reason),
                    "a macro ran a wrong body", wrong);
  const auto right = analyze(main, library(rightBody, "right()"));
  failures +=
      check(right.canGenerateCode(), "a right macro was refused", right);
  return failures;
}
