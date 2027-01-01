// Ordinary expression and read-collection walks preserve results across native
// stack segments.
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "gti/support.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
std::string chain(std::string_view value, std::string_view operation,
                  std::size_t count) {
  std::string result(value);
  for (std::size_t index = 1; index < count; ++index) {
    result += operation;
    result += value;
  }
  return result;
}
struct Probe {
  bool valid = false;
  std::string mir;
  std::vector<lang::Diagnostic> diagnostics;
};
Probe analyze(const std::string &source, bool print = false) {
  auto checked = lang::Frontend().analyze("expression-stack.gti", source);
  return {checked.canGenerateCode(),
          print ? lang::MirPrinter().print(checked.mir) : std::string(),
          std::move(checked.diagnostics)};
}
std::string arithmetic(std::size_t count) {
  return "int main() { int value = " + chain("1", " + ", count) +
         "; return value - " + std::to_string(count) + "; }";
}
} // namespace

GTI_UNIT_TEST(semantic_expression_stack) {
  int failures = 0;
  const auto expect = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << "FAIL: " << message << '\n';
      ++failures;
    }
  };
  expect(analyze(arithmetic(600)).valid,
         "a long arithmetic AST is valid under the default stack policy");
  expect(analyze("int main() { bool value = " + chain("true", " && ", 3000) +
                 "; return value ? 0 : 1; }")
             .valid,
         "a long logical AST is valid under the default stack policy");
  lang::FrontendOptions enforcing;
  enforcing.borrowCheck.enforce = true;
  expect(lang::Frontend(enforcing)
             .analyze("expression-stack.gti", arithmetic(3000))
             .canGenerateCode(),
         "a long arithmetic AST is valid with the lifetime check enforcing");
  const auto good = arithmetic(32);
  const auto bad =
      "int main() { mut int owner = 1; int& held = owner; int value = " +
      chain("1", " + ", 16) + " + held; owner = 2; return value + held; }";
  const auto plain = analyze(good, true);
  const auto plainBad = analyze(bad);
  expect(
      plain.valid && !plainBad.valid &&
          std::ranges::any_of(
              plainBad.diagnostics,
              [](const auto &error) { return error.code == "GTI-S2017"; }),
      "the comparison inputs contain a valid expression and a borrow refusal");
  Probe segmented, segmentedBad;
  std::size_t entered = 0;
  {
    struct Restore {
      lang::NativeStackPolicy previous;
      ~Restore() { lang::setNativeStackPolicyForTesting(previous); }
    } restore{lang::setNativeStackPolicyForTesting(
        {.headroom = std::size_t{1} << 40, .segment = std::size_t{4} << 20})};
    const auto before = lang::nativeStackSegmentsEntered();
    segmented = analyze(good, true);
    segmentedBad = analyze(bad);
    entered = lang::nativeStackSegmentsEntered() - before;
  }
  expect(entered != 0, "the forced policy exercises native stack segments");
  expect(segmented.valid == plain.valid && segmented.mir == plain.mir &&
             segmented.diagnostics == plain.diagnostics,
         "segment switches preserve successful MIR and diagnostics");
  expect(
      segmentedBad.valid == plainBad.valid &&
          segmentedBad.diagnostics == plainBad.diagnostics,
      "segment switches preserve the borrow refusal and its exact diagnostics");
  return failures == 0 ? 0 : 1;
}
