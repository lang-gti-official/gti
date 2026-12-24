// Which programs the report of the RFC 0021 check counts as judged.
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <iostream>
#include <optional>
#include <string>

using namespace lang;

// The report counts only verdicts on a program that the compiler could build.
GTI_UNIT_TEST(region_check_not_judged) {
  FrontendResult result;
  result.hirValid = true;
  RegionCheckReport report;
  report.programBodies = 1;
  report.bodies.push_back({});
  int failures = 0;
  const auto expect = [&](const RegionCheckReport *checked, bool judged,
                          std::string_view what) {
    const std::string text = formatRegionCheck(result, checked, false);
    if (text.contains("NOT JUDGED") == judged ||
        text.contains("region-check total") != judged) {
      std::cerr << what << ": " << text;
      ++failures;
    }
  };
  expect(&report, true, "a checked program");
  expect(nullptr, false, "no program reached the check");
  result.hirValid = false;
  expect(&report, false, "only an abandoned attempt reached the check");
  result.hirValid = true;
  RegionCheckReport omitted;
  omitted.programBodies = omitted.skipped["omitted"] = 3;
  expect(&omitted, false, "every body was left out");
  Diagnostic error;
  error.severity = DiagnosticSeverity::Error;
  error.phase = DiagnosticPhase::Semantics;
  error.message = "an error of the program";
  result.diagnostics = {error};
  expect(&report, true, "an ordinary error after the check");
  error.phase = DiagnosticPhase::Backend;
  result.diagnostics.push_back(error);
  expect(&report, false, "an internal error after the check");
  return failures;
}

// The check also reads constructors that nothing calls. Their borrows and
// their classes must be as a call would find them.
GTI_UNIT_TEST(region_check_uncalled_borrows) {
  int failures = 0;
  for (const std::string source :
       {// One borrow, two borrows, and a class for one form of argument.
        "class View { int& value; public: View(int& v) : value(v) {} };\n"
        "int main() { return 0; }\n",
        "class Two<lifetime a, lifetime b> { int&<a> x; int&<b> y; public:\n"
        "  Two(int&<a> x, int&<b> y) : x(x), y(y) {} };\n"
        "int main() { return 0; }\n",
        "struct Fixed<int&<source>> { int&<source> value;\n"
        "  Fixed(int&<source> input) : value(input) {} };\n"
        "int main() { return 0; }\n"}) {
    std::optional<RegionCheckReport> report;
    FrontendOptions options;
    options.lowerReachableOnly = true;
    options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      report = checkRegions(hir, mir, schemes);
    };
    const FrontendResult result = Frontend(options).analyze("main.gti", source);
    const std::string text =
        formatRegionCheck(result, report ? &*report : nullptr, false);
    if (text.contains("NOT JUDGED")) {
      std::cerr << source << text;
      ++failures;
    }
  }
  return failures;
}
