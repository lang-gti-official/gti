// Which programs the report of the RFC 0021 check counts as judged.
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace lang;

namespace {
bool contains(std::string_view text, std::string_view part) {
  return text.find(part) != std::string_view::npos;
}
} // namespace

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
    if (contains(text, "NOT JUDGED") == judged ||
        contains(text, "region-check total") != judged) {
      std::cerr << what << ": " << text;
      ++failures;
    }
  };
  expect(&report, true, "a checked program");
  expect(nullptr, false, "no program reached the check");
  result.hirValid = false;
  expect(&report, false, "only an abandoned attempt reached the check");
  result.hirValid = true;
  if (!regionInternalErrors(report).empty()) {
    std::cerr << "a clean report has an internal error\n";
    ++failures;
  }
  RegionCheckReport broken = report;
  broken.bodies.front().unsupported[std::string(internalErrorReason) + "why"] =
      1;
  if (!contains(formatRegionCheck(result, &broken, false),
                "region-check internal error: : why\n")) {
    std::cerr << "an internal error is reported as an ordinary reason\n";
    ++failures;
  }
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
  const auto beside = [&](const RegionCheckReport *checked,
                          std::string_view wanted, std::string_view what) {
    const std::string text = formatRegionCheck(result, checked, false, true);
    if (!contains(text, "NOT JUDGED: internal error: ") ||
        !contains(text, wanted) || contains(text, "region-check total") ||
        contains(text, "region-check summary")) {
      std::cerr << what << ": " << text;
      ++failures;
    }
  };
  beside(&report, "beside-error total: ", "a report beside an internal error");
  beside(nullptr, "beside-error NO MIR", "an internal error before the check");
  return failures;
}

// The errors that this check replaces can be overlooked to see what it says
// about the same program. No line of that may look like a verdict.
GTI_UNIT_TEST(region_check_past_refusals) {
  Diagnostic error;
  error.code = "GTI-S2127";
  error.message = "why";
  error.primary.line = 7;
  const std::string text = formatPastRefusal(
      {error}, "region-check summary: mir=yes\nregion-check reject: x\n");
  if (text == "region-check NOT JUDGED: refused today: why\n"
              "past-refusal overlooked GTI-S2127 at line 7: why\n"
              "past-refusal summary: mir=yes\npast-refusal reject: x\n")
    return 0;
  std::cerr << text;
  return 1;
}

// An analysis that runs twice over the same syntax reports an error once. That
// must stay so when nothing is overlooked, and beside what is.
GTI_UNIT_TEST(region_check_repeated_errors) {
  const std::string source =
      "class Box<T> { using hidden = T; public: Box() = default; };\n"
      "using Bad = Box<int>::hidden;\nint main() { return 0; }\n";
  int failures = 0;
  for (const bool overlooking : {false, true}) {
    FrontendOptions options;
    if (overlooking)
      options.overlook = [](const Diagnostic &) { return false; };
    const FrontendResult result = Frontend(options).analyze("main.gti", source);
    const auto errors =
        std::ranges::count_if(result.diagnostics, [](const Diagnostic &error) {
          return error.code == "GTI-S2007";
        });
    if (errors != 1) {
      std::cerr << "reported " << errors << " times\n";
      ++failures;
    }
  }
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
    if (contains(text, "NOT JUDGED")) {
      std::cerr << source << text;
      ++failures;
    }
  }
  return failures;
}

// Each body that is linked must be accounted for, and not only some of them:
// a judged package says nothing about the application that calls it.
GTI_UNIT_TEST(region_check_linked_bodies) {
  const std::string source =
      "class Held { int value; public: Held(int v) : value(v) {}\n"
      "  int get() { return this.value; } };\n"
      "T same<T>(T value) { return value; }\n"
      "void nothing() {}\n"
      "int part() { return same<int>(1) + same<Held>(Held(2)).get(); }\n"
      "int main() { nothing(); return part() - 3; }\n";
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.lowerReachableOnly = true;
  const FrontendResult built = Frontend(options).analyze("main.gti", source);
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    settleRegionBodies(hir, mir, *report);
  };
  const FrontendResult checked = Frontend(options).analyze("main.gti", source);
  int failures = 0;
  const auto expect = [&](std::string_view missing, std::string_view what) {
    const std::string text =
        formatLinkedBodies(built, accountedRegionBodies(checked, &*report));
    const bool complete = contains(text, " unaccounted=0\n");
    if (complete != missing.empty() ||
        !contains(text, "region-check linked: bodies=") ||
        (!missing.empty() &&
         (!contains(text, " unaccounted=1\n") ||
          !contains(text, "NOT JUDGED: " + std::string(missing))))) {
      std::cerr << what << ": " << text;
      ++failures;
    }
  };
  if (!built.canGenerateCode() || !report) {
    std::cerr << "the program was not analysed\n";
    return 1;
  }
  expect("", "a program with an empty body");
  // Two instances of one function: judging one does not account for the other.
  for (const std::string_view name : {"main", "part", "same"}) {
    const auto saved = report->bodies;
    const auto one = std::ranges::find(saved, name, &RegionBodyReport::name);
    if (one == saved.end()) {
      std::cerr << name << " was not judged\n";
      ++failures;
      continue;
    }
    report->bodies.erase(report->bodies.begin() + (one - saved.begin()));
    expect(name, "a program without a verdict");
    report->bodies = saved;
  }
  if (!contains(formatLinkedBodies(built, {}), "NOT JUDGED: main")) {
    std::cerr << "a program that was not judged at all looks clean\n";
    ++failures;
  }
  return failures;
}

// What only a constant runs is not in the program and has no verdict. The
// report names it, once for each instance.
GTI_UNIT_TEST(region_check_constant_only_bodies) {
  const std::string source =
      "constexpr T both<T>(T value) { return value; }\n"
      "constexpr T early<T>(T value) { return value; }\n"
      "constexpr int plain(int value) { return value; }\n"
      "class Box<T> { T value; public:\n"
      "  constexpr Box(T value) : value(value) {}\n"
      "  constexpr T get() { return this.value; } };\n"
      "constexpr int many = early<int>(1) + early<int>(2) + plain(3) +\n"
      "    Box<int>(4).get();\n"
      "static_assert(both<int>(1) == 1 && both<bool>(true));\n"
      "int main() { return both<int>(many) - 10; }\n";
  std::optional<RegionCheckReport> report;
  ConstantBodies constants;
  FrontendOptions options;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  options.onConstantProgram = [&](const HirProgram &program,
                                  const FunctionDecl *entry) {
    constants.note(program, entry);
  };
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    report->constantOnly = constants.notIn(hir);
  };
  const FrontendResult checked = Frontend(options).analyze("main.gti", source);
  std::vector<std::string> names;
  if (report)
    for (const std::string &name : report->constantOnly)
      names.push_back(name.substr(0, name.find(" (")));
  const std::vector<std::string> expected{"both", "constructor Box", "early",
                                          "get"};
  if (!checked.canGenerateCode() || names != expected ||
      !contains(formatRegionReport(*report, false),
                "region-check constant only: bodies=4\n")) {
    for (const std::string &name : names)
      std::cerr << "constant only: " << name << '\n';
    return 1;
  }
  return 0;
}

namespace {

// The check's verdicts on `source`, as the report has them.
std::map<std::string, std::vector<RegionVerdict>>
verdictsOf(const std::string &source, FrontendResult *analysed = nullptr) {
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
  };
  FrontendResult result = Frontend(options).analyze("main.gti", source);
  std::map<std::string, std::vector<RegionVerdict>> found;
  if (report) {
    for (const RegionBodyReport &body : report->bodies)
      found[body.name].push_back(body.verdict);
  }
  if (analysed)
    *analysed = std::move(result);
  return found;
}

} // namespace

// The constructor of a class for one form of argument needs no arguments to be
// chosen, so it is judged even if nothing calls it. For a class whose argument
// is a borrow the checker says that it cannot judge the constructor yet.
GTI_UNIT_TEST(region_check_specialized_constructors) {
  const std::string classes =
      "class Reading<lifetime a> { int&<a> value; public:\n"
      "  Reading(int&<a> value) : value(value) {} };\n"
      "class Kept<lifetime a> { mut Reading<a> item; public:\n"
      "  Kept(Reading<a> item) : item(item) {}\n"
      "  void set(Reading<a> next) mut { this.item = next; } };\n"
      "namespace kit { struct Box<T> { T value; Box(T v) : value(v) {} }; }\n"
      "int main() { return 0; }\n";
  const std::string stores = "{ int local = 1; out.set(Reading<_>(local)); }";
  const std::string reads = "{ int local = 1; Reading<_> own{local}; }";
  const std::string whole =
      "struct kit::Box<int> { int n = 0; Box(mut Kept<_>& out) ";
  const std::string borrow = "struct Fixed<int&<source>> { int&<source> value;"
                             " Fixed(int&<source> input, mut Kept<_>& out)"
                             " : value(input) ";
  int failures = 0;
  const auto expect = [&](const std::string &name, const std::string &text,
                          RegionVerdict verdict) {
    const auto found = verdictsOf(classes + text + " };\n");
    const auto one = found.find(name + "::constructor");
    if (one == found.end() || one->second != std::vector{verdict}) {
      std::cerr << text << (one == found.end() ? ": missing" : ": other")
                << '\n';
      ++failures;
    }
  };
  expect("Box", whole + reads, RegionVerdict::Accepted);
  expect("Box", whole + stores, RegionVerdict::Rejected);
  expect("Fixed", borrow + reads, RegionVerdict::Unsupported);
  expect("Fixed", borrow + stores, RegionVerdict::Unsupported);
  return failures;
}

// Today's checker refuses `put` after its MIR is complete, so this check judges
// it: the relation that it needs is published, and the callers meet it or not.
// It stops the lowering of `lost`, whose statement is then missing.
GTI_UNIT_TEST(region_check_refused_bodies) {
  const std::string source =
      "class Reading<lifetime a> { int&<a> value; public:\n"
      "  Reading(int&<a> value) : value(value) {}\n"
      "  int get() { return this.value; } };\n"
      "class Kept<lifetime a> { mut Reading<a> item; public:\n"
      "  Kept(Reading<a> item) : item(item) {}\n"
      "  void set(Reading<a> next) mut { this.item = next; }\n"
      "  int get() { return this.item.get(); } };\n"
      "void put(mut Kept<_>& kept, int& value) { kept.set(Reading<_>(value)); "
      "}\n"
      "int twice() { mut int x = 1; mut int& a = x; mut int& b = x; a = 2; b = "
      "3; return a; }\n"
      "class Own { public: int& other; mut int number = 1;\n"
      "  Own(int& other) : other(other) {}\n"
      "  mut int& lost() mut { mut Own own{this.other};\n"
      "    mut int& first = own.number; mut int& second = first;\n"
      "    return second; } };\n"
      "int asks(mut Own& own) { own.lost() = 2; return 1; }\n"
      "int size() { int one = 1; return one; }\n"
      "int main() { int x = 1; mut Kept<_> kept{Reading<_>(x)}; put(kept, x); "
      "return kept.get() + size() + twice(); "
      "}\n";
  FrontendResult result;
  auto found = verdictsOf(source, &result);
  int failures = 0;
  if (std::ranges::count(result.diagnostics, DiagnosticSeverity::Error,
                         &Diagnostic::severity) != 3) {
    std::cerr << "the program does not have its three errors\n";
    ++failures;
  }
  for (const auto &[name, verdict] :
       {std::pair("put", RegionVerdict::Accepted),
        std::pair("Own::lost", RegionVerdict::Unsupported),
        std::pair("asks", RegionVerdict::Unsupported),
        std::pair("size", RegionVerdict::Accepted),
        std::pair("twice", RegionVerdict::Rejected),
        std::pair("main", RegionVerdict::Accepted)})
    if (found[name] != std::vector{verdict}) {
      std::cerr << name << ": another verdict\n";
      ++failures;
    }
  return failures;
}

// One closure called with several types is several bodies, and only the first
// has a name of its own.
// Nothing says which of them has no verdict, so none is accounted for then.
GTI_UNIT_TEST(region_check_shared_names) {
  const std::string source =
      "int tick(mut int& calls) { calls += 1; return 1; }\n"
      "int main() { mut int n = 0;\n"
      "  mut auto next = [mut seen = tick(n)](x) { seen += 1; return seen; };\n"
      "  int a = next(true); int b = next(42);\n"
      "  int c = next(7u64); return c - b - a + n; }\n";
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.lowerReachableOnly = true;
  const FrontendResult built = Frontend(options).analyze("main.gti", source);
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    settleRegionBodies(hir, mir, *report);
  };
  const FrontendResult checked = Frontend(options).analyze("main.gti", source);
  const auto linked = [&] {
    return formatLinkedBodies(built, accountedRegionBodies(checked, &*report));
  };
  if (!built.canGenerateCode() || !report) {
    std::cerr << "the program was not analysed\n";
    return 1;
  }
  int failures = 0;
  const auto expect = [&](std::string_view counts, std::string_view what) {
    if (const std::string text = linked(); !contains(text, counts)) {
      std::cerr << what << ": " << text;
      ++failures;
    }
  };
  expect(" by-declaration=2 unaccounted=0\n", "all judged");
  const auto one =
      std::ranges::max_element(report->bodies, {}, [](const auto &body) {
        return body.address.kind == MirBodyKind::Lambda ? body.address.owner
                                                        : 0;
      });
  report->unjudged.push_back(one->address);
  report->bodies.erase(one);
  expect(" by-declaration=2 unaccounted=2\n", "one without a verdict");
  return failures;
}
