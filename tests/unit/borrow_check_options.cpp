// One object says which borrow checker decides, and carries that through the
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
  const auto set = [](const char *enforce, const char *both,
                      const char *report) {
    const auto one = [](const char *name, const char *value) {
      if (value)
        setenv(name, value, 1);
      else
        unsetenv(name);
    };
    one("GTI_NATIVE_BORROW_CHECK", enforce);
    one("GTI_REQUIRE_REGIONS", both);
    one("GTI_REGION_CHECK", report);
  };
  struct Case {
    const char *enforce, *both, *report;
    bool needsProof, needsFresh;
    RegionRecordMode records;
  };
  using enum RegionRecordMode;
  for (const Case &one : {
           // Nothing said is the lifetime check.
           Case{nullptr, nullptr, nullptr, true, false, Disabled},
           Case{"0", "0", nullptr, false, false, Disabled},
           Case{"1", nullptr, nullptr, true, false, Disabled},
           Case{nullptr, "1", nullptr, true, false, Disabled},
           Case{"0", "1", nullptr, true, true, Disabled},
           Case{"1", "1", nullptr, true, false, Disabled},
           Case{nullptr, nullptr, "1", true, true, Disabled},
           Case{"0", nullptr, "1", false, true, Disabled},
           Case{"1", nullptr, "all", true, true, Disabled},
           Case{"0", nullptr, "records", false, true, Store},
           Case{"0", nullptr, "all,records", false, true, Store},
           Case{"0", nullptr, "records,second", false, true, CompareOnly},
       }) {
    set(one.enforce, one.both, one.report);
    const auto read = BorrowCheckOptions::fromEnvironment();
    const std::string name = std::string(one.enforce ? one.enforce : "-") +
                             ' ' + (one.both ? one.both : "-") + ' ' +
                             (one.report ? one.report : "-") + ": ";
    require(read.needsProof() == one.needsProof, name + "the proof");
    require(read.needsFreshAnalysis() == one.needsFresh, name + "reuse");
    require(read.records() == one.records, name + "the rows");
  }
  // What a compilation was made with stays, whatever the variables say later.
  set("1", nullptr, nullptr);
  const driver::CompilationRequest request(
      "a.gti", StandardLibraryLayout{}, TargetInfo::host(),
      OptimizationLevel::O0, CppStandard::Cpp20);
  set("0", nullptr, nullptr);
  require(request.withDefinitionClosure().borrowCheck().enforce,
          "a request forgot the checker that it was made for");
  require(!FrontendOptions{}.borrowCheck.enforce,
          "an analysis of its own did not take the earlier checker");
  set(nullptr, nullptr, nullptr);
  require(FrontendOptions{}.borrowCheck.enforce && BorrowCheckOptions{}.enforce,
          "who says nothing did not get the lifetime check");
  // Enforcing needs the proof, without a second switch.
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  const auto wrong = Frontend(options).analyze(
      "a.gti", "int& bad() { int x=1; return x; } int main(){ return bad(); }");
  require(!wrong.canGenerateCode(), "a wrong program was accepted");
  const auto right =
      Frontend(options).analyze("a.gti", "int main() { return 0; }");
  require(right.canGenerateCode() && right.nativeRegionProof() != nullptr,
          "an enforcing analysis kept no proof");
  return failures;
}
