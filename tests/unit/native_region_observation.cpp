// Native reports observe owned checked graphs without mutable callbacks.
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "gti/native_region_proof.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

GTI_UNIT_TEST(native_region_observation) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto library = root / "stdlib";
  const auto read = [&](const char *path) {
    std::ifstream file(root / path);
    return std::string(std::istreambuf_iterator<char>(file), {});
  };
  const auto source =
      read("scripts/debug/borrow_reports/gaps/i1202_kept_bare_name_ok.gti");
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  const auto analyze = [&](const std::string &code) {
    return Frontend(options).analyze("observed.gti", code,
                                     {library / "prelude.gti"}, {}, {library});
  };
  auto plain = analyze(source);
  require(plain.canGenerateCode() && plain.nativeRegionProof() &&
              !plain.regionObservation,
          "ordinary native mode retained diagnostic observation");
  options.regionObservation = {true, true, true};
  auto observed = analyze(source);
  require(
      observed.canGenerateCode() && observed.nativeRegionProof() &&
          observed.regionObservation && observed.regionObservation->report &&
          !observed.regionObservation->mir.empty(),
      "owned observation prevented native admission or lost its paired MIR");
  if (!observed.regionObservation || !observed.nativeRegionProof() ||
      !plain.nativeRegionProof())
    return failures + 1;
  // Independent analyses have distinct semanticSnapshot seals. Compare
  // their stable MIR representation and final inferred relations instead.
  require(
      MirPrinter().print(plain.nativeRegionProof()->sourceMir()) ==
              MirPrinter().print(observed.nativeRegionProof()->sourceMir()) &&
          plain.nativeRegionProof()->relations() ==
              observed.nativeRegionProof()->relations(),
      "diagnostic observation changed certified MIR or final relations");
  const auto *report = observed.regionObservation->report.get();
  require(!formatRegionCheck(observed, report, true)
               .starts_with("region-check NOT JUDGED"),
          "successful native observation was not reported");
  FrontendResult failedFinal;
  failedFinal.hirValid = true;
  failedFinal.regionObservation = observed.regionObservation;
  require(formatRegionCheck(failedFinal, report, true)
              .starts_with("region-check NOT JUDGED"),
          "earlier accepted observation certified a missing final proof");
  auto rejected = analyze(read("tests/project/region_qualification/main.gti"));
  require(
      !rejected.canGenerateCode() && !rejected.nativeRegionProof() &&
          rejected.regionObservation && rejected.regionObservation->report &&
          std::ranges::any_of(rejected.regionObservation->report->bodies,
                              [](const auto &body) {
                                return body.verdict == RegionVerdict::Rejected;
                              }),
      "native rejection lost its widest checked observation");
  if (rejected.regionObservation)
    require(!formatRegionCheck(rejected,
                               rejected.regionObservation->report.get(), true)
                 .starts_with("region-check NOT JUDGED"),
            "actual native rejection was replaced by an absent judgment");
  auto unsupported = analyze(
      "import std.memory;\n"
      "struct Writer { mut int& value; Writer(mut int& to) : value(to) {} };\n"
      "unsafe mut Writer& relay(mut std::erased_object& object) {\n"
      "  unsafe {\n"
      "    mut Writer& found = std::restore_mut<Writer>(object);\n"
      "    return found;\n"
      "  }\n"
      "}\n"
      "int main() { return 0; }");
  require(!unsupported.canGenerateCode() && !unsupported.nativeRegionProof() &&
              unsupported.regionObservation &&
              std::ranges::any_of(unsupported.regionObservation->report->bodies,
                                  [](const auto &body) {
                                    return body.verdict ==
                                           RegionVerdict::Unsupported;
                                  }),
          "unsupported native observation was dropped");
  if (unsupported.regionObservation)
    require(!formatRegionCheck(
                 unsupported, unsupported.regionObservation->report.get(), true)
                 .starts_with("region-check NOT JUDGED"),
            "actual unsupported judgment lost its detailed report");
  options.regionObservation.retainMir = false;
  auto noText = analyze("int main(){return 0;}");
  require(noText.regionObservation && noText.regionObservation->mir.empty(),
          "native reporting retained unrequested MIR text");
  auto primaryFailure = analyze("int main(){ return missingName; }");
  require(!primaryFailure.regionObservation &&
              formatRegionCheck(primaryFailure, nullptr, true)
                  .starts_with("region-check NOT JUDGED"),
          "an earlier semantic failure reused an old observation");
  std::atomic<bool> cancel{true};
  options.cancellation = &cancel;
  auto cancelled = analyze(source);
  require(cancelled.cancelled && !cancelled.regionObservation &&
              !cancelled.nativeRegionProof(),
          "cancelled analysis retained native observation or authority");
  return failures;
}
