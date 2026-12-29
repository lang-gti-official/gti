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
    const bool native = source.contains("\n//! native\n");
    options.nativeBorrowCheck = native;
    if (!native)
      options.inspectMir = [&](RegionSchemeProvider &schemes,
                               const HirProgram &hir, const MirProgram &mir) {
        const RegionCheckReport report = checkRegions(hir, mir, schemes);
        judged = !report.bodies.empty();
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
        if (error.severity == DiagnosticSeverity::Error)
          reasons.push_back(error.code + " " + error.message);
      judged = result.mirValid || !reasons.empty();
    }
    const bool ok =
        judged &&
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
              << (judged ? "" : " was not judged") << '\n';
    for (const std::string &reason : reasons)
      std::cerr << "  " << reason << '\n';
    if (!judged)
      for (const Diagnostic &error : result.diagnostics)
        std::cerr << "  " << error.code << ' ' << error.message << '\n';
  }
  return failures;
}

} // namespace

GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_1) {
  return judge("accept", 0, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_2) {
  return judge("accept", 1, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_3) {
  return judge("accept", 2, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_4) {
  return judge("accept", 3, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_5) {
  return judge("accept", 4, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_6) {
  return judge("accept", 5, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_7) {
  return judge("accept", 6, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_8) {
  return judge("accept", 7, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_9) {
  return judge("accept", 8, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_10) {
  return judge("accept", 9, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_11) {
  return judge("accept", 10, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_12) {
  return judge("accept", 11, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_13) {
  return judge("accept", 12, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_14) {
  return judge("accept", 13, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_15) {
  return judge("accept", 14, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_accept_16) {
  return judge("accept", 15, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_1) {
  return judge("refuse", 0, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_2) {
  return judge("refuse", 1, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_3) {
  return judge("refuse", 2, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_4) {
  return judge("refuse", 3, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_5) {
  return judge("refuse", 4, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_6) {
  return judge("refuse", 5, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_7) {
  return judge("refuse", 6, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_8) {
  return judge("refuse", 7, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_9) {
  return judge("refuse", 8, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_10) {
  return judge("refuse", 9, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_11) {
  return judge("refuse", 10, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_12) {
  return judge("refuse", 11, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_13) {
  return judge("refuse", 12, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_14) {
  return judge("refuse", 13, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_15) {
  return judge("refuse", 14, 16);
}
GTI_UNIT_TEST_OWN_CHECK(region_programs_refuse_16) {
  return judge("refuse", 15, 16);
}
