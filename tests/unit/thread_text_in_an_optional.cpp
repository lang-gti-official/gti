// What a thread-local variable holds is no literal: a function that gives it
// back says nothing about the owner. The region programs ask the RFC 0021
// check; this one asks the earlier rules.
#include "gti/frontend.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(thread_text_in_an_optional) {
  using namespace lang;
  gti_unit::useEarlierBorrowCheck(
      "the earlier rules about text in an optional");
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const std::string start = R"(import std.optional;
import std.string_view;
std::optional<std::string_view> some(std::string_view text) { return text; }
thread_local mut std::string_view kept = "a";
std::string_view name() { return kept; }
class Names {
public:
  static std::string_view name() { return kept; }
};
std::optional<std::string_view> found() { return some()";
  FrontendOptions options;
  options.borrowCheck.enforce = false;
  int failures = 0;
  for (const auto &[call, valid] :
       {std::pair{"\"a\"", true}, std::pair{"name()", false},
        std::pair{"Names::name()", false}, std::pair{"kept", false}}) {
    const auto result = Frontend(options).analyze(
        "thread_text.gti",
        start + call +
            "); }\nint main() { return found().has_value() ? 0 : 1; }\n",
        {library / "prelude.gti"}, {}, {library});
    const bool refused =
        std::ranges::any_of(result.diagnostics, [](const auto &one) {
          return one.code == "GTI-S2017";
        });
    if (result.canGenerateCode() == valid && refused != valid)
      continue;
    ++failures;
    std::cerr << call << (valid ? ": refused\n" : ": not refused with S2017\n");
    for (const auto &diagnostic : result.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
  }
  return failures;
}
