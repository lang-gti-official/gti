#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace lang;

namespace {

const std::filesystem::path tests =
    std::filesystem::path(__FILE__).parent_path().parent_path();

// Judges the whole programs in tests/region_programs. Each one in `accept` has
// to be proven. Each one in `refuse` names a part of the reason in its second
// line: only a reason of this checker counts, so that no test passes because
// of a mistake in it. A program that the compiler refuses to lower without this
// checker says `//! native`, and is judged as the whole compiler judges it with
// the checker in force. `part` of `parts` limits how many one case takes.
int judge(const std::string &kind, std::size_t part, std::size_t parts) {
  std::vector<std::filesystem::path> files;
  for (const auto &entry :
       std::filesystem::directory_iterator(tests / "region_programs" / kind))
    if (entry.path().extension() == ".gti")
      files.push_back(entry.path());
  std::ranges::sort(files);
  const auto library = tests.parent_path() / "stdlib";
  int failures = files.size() < parts;
  for (std::size_t i = part; i < files.size(); i += parts) {
    std::ifstream input(files[i]);
    const std::string source{std::istreambuf_iterator<char>(input), {}};
    std::string expected;
    if (kind == "refuse") {
      const std::size_t start = source.find("//! ");
      if (start != std::string::npos)
        expected =
            source.substr(start + 4, source.find('\n', start) - start - 4);
    }
    FrontendOptions options;
    // The compiler still refuses some of them for the same reason.
    options.overlook = [](const Diagnostic &error) {
      return error.code == "GTI-S2127" || error.code == "GTI-S2017" ||
             error.code == "GTI-S2045";
    };
    std::vector<std::string> reasons;
    bool judged = false;
    std::string internal;
    const bool native = source.contains("\n//! native\n");
    options.borrowCheck.enforce |= native;
    // Judge every body once more at the end, as in the other call.
    options.regionObservation = {native, false, native};
    if (!native)
      options.inspectMir = [&](RegionSchemeProvider &schemes,
                               const HirProgram &hir, const MirProgram &mir) {
        const RegionCheckReport report = checkRegions(hir, mir, schemes, true);
        judged = !report.bodies.empty();
        internal = regionInternalErrors(report);
        for (const auto &body : report.bodies) {
          if (body.missingConstant)
            reasons.push_back(body.name + ": a constant without a proof");
          for (const auto &error : body.errors)
            reasons.push_back(body.name + ": " + error.message);
          for (const auto &[reason, count] : body.unsupported)
            reasons.push_back(body.name + ": " + reason);
          if (body.verification)
            reasons.push_back(body.name + ": " + *body.verification);
        }
      };
    const auto result = Frontend(options).analyze(
        files[i], source, {library / "prelude.gti"}, {}, {library});
    if (native) {
      for (const Diagnostic &error : result.diagnostics)
        if (error.severity == DiagnosticSeverity::Error) {
          reasons.push_back(error.code + " " + error.message);
          // Why a constraint has no value is a note of the error about it.
          for (const RelatedDiagnostic &note : error.related)
            reasons.push_back(note.message);
          // And what the checker could not resolve is its help.
          reasons.insert(reasons.end(), error.hints.begin(), error.hints.end());
        }
      judged = result.mirValid || !reasons.empty();
    }
    const bool ok =
        judged && internal.empty() &&
        (kind == "accept"
             ? reasons.empty()
             : !expected.empty() &&
                   std::ranges::any_of(reasons, [&](const std::string &reason) {
                     return reason.contains(expected);
                   }));
    if (ok)
      continue;
    ++failures;
    std::cerr << kind << ' ' << files[i].stem().string()
              << (judged ? "" : " was not judged") << '\n'
              << internal;
    for (const std::string &reason : reasons)
      std::cerr << "  " << reason << '\n';
    if (!judged)
      for (const Diagnostic &error : result.diagnostics)
        std::cerr << "  " << error.code << ' ' << error.message << '\n';
  }
  return failures;
}

} // namespace

GTI_UNIT_TEST(region_programs_accept_1) { return judge("accept", 0, 32); }
GTI_UNIT_TEST(region_programs_accept_2) { return judge("accept", 1, 32); }
GTI_UNIT_TEST(region_programs_accept_3) { return judge("accept", 2, 32); }
GTI_UNIT_TEST(region_programs_accept_4) { return judge("accept", 3, 32); }
GTI_UNIT_TEST(region_programs_accept_5) { return judge("accept", 4, 32); }
GTI_UNIT_TEST(region_programs_accept_6) { return judge("accept", 5, 32); }
GTI_UNIT_TEST(region_programs_accept_7) { return judge("accept", 6, 32); }
GTI_UNIT_TEST(region_programs_accept_8) { return judge("accept", 7, 32); }
GTI_UNIT_TEST(region_programs_accept_9) { return judge("accept", 8, 32); }
GTI_UNIT_TEST(region_programs_accept_10) { return judge("accept", 9, 32); }
GTI_UNIT_TEST(region_programs_accept_11) { return judge("accept", 10, 32); }
GTI_UNIT_TEST(region_programs_accept_12) { return judge("accept", 11, 32); }
GTI_UNIT_TEST(region_programs_accept_13) { return judge("accept", 12, 32); }
GTI_UNIT_TEST(region_programs_accept_14) { return judge("accept", 13, 32); }
GTI_UNIT_TEST(region_programs_accept_15) { return judge("accept", 14, 32); }
GTI_UNIT_TEST(region_programs_accept_16) { return judge("accept", 15, 32); }
GTI_UNIT_TEST(region_programs_accept_17) { return judge("accept", 16, 32); }
GTI_UNIT_TEST(region_programs_accept_18) { return judge("accept", 17, 32); }
GTI_UNIT_TEST(region_programs_accept_19) { return judge("accept", 18, 32); }
GTI_UNIT_TEST(region_programs_accept_20) { return judge("accept", 19, 32); }
GTI_UNIT_TEST(region_programs_accept_21) { return judge("accept", 20, 32); }
GTI_UNIT_TEST(region_programs_accept_22) { return judge("accept", 21, 32); }
GTI_UNIT_TEST(region_programs_accept_23) { return judge("accept", 22, 32); }
GTI_UNIT_TEST(region_programs_accept_24) { return judge("accept", 23, 32); }
GTI_UNIT_TEST(region_programs_accept_25) { return judge("accept", 24, 32); }
GTI_UNIT_TEST(region_programs_accept_26) { return judge("accept", 25, 32); }
GTI_UNIT_TEST(region_programs_accept_27) { return judge("accept", 26, 32); }
GTI_UNIT_TEST(region_programs_accept_28) { return judge("accept", 27, 32); }
GTI_UNIT_TEST(region_programs_accept_29) { return judge("accept", 28, 32); }
GTI_UNIT_TEST(region_programs_accept_30) { return judge("accept", 29, 32); }
GTI_UNIT_TEST(region_programs_accept_31) { return judge("accept", 30, 32); }
GTI_UNIT_TEST(region_programs_accept_32) { return judge("accept", 31, 32); }
GTI_UNIT_TEST(region_programs_refuse_1) { return judge("refuse", 0, 32); }
GTI_UNIT_TEST(region_programs_refuse_2) { return judge("refuse", 1, 32); }
GTI_UNIT_TEST(region_programs_refuse_3) { return judge("refuse", 2, 32); }
GTI_UNIT_TEST(region_programs_refuse_4) { return judge("refuse", 3, 32); }
GTI_UNIT_TEST(region_programs_refuse_5) { return judge("refuse", 4, 32); }
GTI_UNIT_TEST(region_programs_refuse_6) { return judge("refuse", 5, 32); }
GTI_UNIT_TEST(region_programs_refuse_7) { return judge("refuse", 6, 32); }
GTI_UNIT_TEST(region_programs_refuse_8) { return judge("refuse", 7, 32); }
GTI_UNIT_TEST(region_programs_refuse_9) { return judge("refuse", 8, 32); }
GTI_UNIT_TEST(region_programs_refuse_10) { return judge("refuse", 9, 32); }
GTI_UNIT_TEST(region_programs_refuse_11) { return judge("refuse", 10, 32); }
GTI_UNIT_TEST(region_programs_refuse_12) { return judge("refuse", 11, 32); }
GTI_UNIT_TEST(region_programs_refuse_13) { return judge("refuse", 12, 32); }
GTI_UNIT_TEST(region_programs_refuse_14) { return judge("refuse", 13, 32); }
GTI_UNIT_TEST(region_programs_refuse_15) { return judge("refuse", 14, 32); }
GTI_UNIT_TEST(region_programs_refuse_16) { return judge("refuse", 15, 32); }
GTI_UNIT_TEST(region_programs_refuse_17) { return judge("refuse", 16, 32); }
GTI_UNIT_TEST(region_programs_refuse_18) { return judge("refuse", 17, 32); }
GTI_UNIT_TEST(region_programs_refuse_19) { return judge("refuse", 18, 32); }
GTI_UNIT_TEST(region_programs_refuse_20) { return judge("refuse", 19, 32); }
GTI_UNIT_TEST(region_programs_refuse_21) { return judge("refuse", 20, 32); }
GTI_UNIT_TEST(region_programs_refuse_22) { return judge("refuse", 21, 32); }
GTI_UNIT_TEST(region_programs_refuse_23) { return judge("refuse", 22, 32); }
GTI_UNIT_TEST(region_programs_refuse_24) { return judge("refuse", 23, 32); }
GTI_UNIT_TEST(region_programs_refuse_25) { return judge("refuse", 24, 32); }
GTI_UNIT_TEST(region_programs_refuse_26) { return judge("refuse", 25, 32); }
GTI_UNIT_TEST(region_programs_refuse_27) { return judge("refuse", 26, 32); }
GTI_UNIT_TEST(region_programs_refuse_28) { return judge("refuse", 27, 32); }
GTI_UNIT_TEST(region_programs_refuse_29) { return judge("refuse", 28, 32); }
GTI_UNIT_TEST(region_programs_refuse_30) { return judge("refuse", 29, 32); }
GTI_UNIT_TEST(region_programs_refuse_31) { return judge("refuse", 30, 32); }
GTI_UNIT_TEST(region_programs_refuse_32) { return judge("refuse", 31, 32); }
