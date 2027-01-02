// One object says what the lifetime check reports, and carries that through the
// driver and an analysis.
#include "gti/borrow_check_options.h"
#include "gti/driver/compilation.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <cstdlib>
#include <iostream>
#include <string>

GTI_UNIT_TEST(borrow_check_options) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool value, const std::string &why) {
    if (!value) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  const auto set = [](const char *report) {
    if (report)
      setenv("GTI_REGION_CHECK", report, 1);
    else
      unsetenv("GTI_REGION_CHECK");
  };
  struct Case {
    const char *report;
    bool needsFresh;
    RegionRecordMode records;
  };
  using enum RegionRecordMode;
  for (const Case &one : {
           Case{nullptr, false, Disabled},
           Case{"1", true, Disabled},
           Case{"all", true, Disabled},
           Case{"records", true, Store},
           Case{"all,records", true, Store},
           Case{"records,second", true, CompareOnly},
       }) {
    set(one.report);
    const auto read = BorrowCheckOptions::fromEnvironment();
    const std::string name = std::string(one.report ? one.report : "-") + ": ";
    require(read.needsFreshAnalysis() == one.needsFresh, name + "reuse");
    require(read.records() == one.records, name + "the rows");
  }
  // What a compilation was made with stays, whatever the variable says later.
  set("all");
  const driver::CompilationRequest request(
      "a.gti", StandardLibraryLayout{}, TargetInfo::host(),
      OptimizationLevel::O0, CppStandard::Cpp20);
  set(nullptr);
  require(request.withDefinitionClosure().borrowCheck().asks("all"),
          "a request forgot the report that it was made for");
  const auto wrong = Frontend().analyze(
      "a.gti", "int& bad() { int x=1; return x; } int main(){ return bad(); }");
  require(!wrong.canGenerateCode(), "a wrong program was accepted");
  const auto right = Frontend().analyze("a.gti", "int main() { return 0; }");
  require(right.canGenerateCode() && right.nativeRegionProof() != nullptr,
          "an analysis kept no proof");
  return failures;
}
