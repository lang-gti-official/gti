// Which programs the report of the RFC 0021 check counts as judged.
#include "../../src/driver/compilation_pipeline.h"
#include "gti/frontend.h"
#include "gti/frontend_work.h"
#include "gti/instance_analysis_cache.h"
#include "gti/mir_printer.h"
#include "gti/mir_verification_cache.h"
#include "gti/region_check.h"
#include "gti/source_loader.h"
#include "unit_test.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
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

// The analysis of an instance finds some of these errors. With one overlooked
// the instances still count as lowered, and otherwise it stays an error.
GTI_UNIT_TEST(region_check_overlooked_in_instance) {
  const std::string source =
      "class Field<T> { public: T item; Field(T item) : item(item) {} };\n"
      "int first<lifetime a>(int&<a> x) { Field<int&<a>> f{x}; return 1; }\n"
      "int main() { int n = 1; return first(n); }\n";
  int failures = 0;
  for (const bool overlooking : {false, true}) {
    std::size_t overlooked = 0;
    bool inspectedMir = false;
    bool structuralReachedCallback = false;
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &,
                             const MirProgram &) { inspectedMir = true; };
    if (overlooking)
      options.overlook = [&](const Diagnostic &error) {
        if (error.code != "GTI-S2017")
          return false;
        structuralReachedCallback |=
            error.continuation != DiagnosticContinuation::BorrowConstraintOnly;
        ++overlooked;
        return true;
      };
    const FrontendResult result = Frontend(options).analyze("main.gti", source);
    const bool reported =
        std::ranges::any_of(result.diagnostics, [](const Diagnostic &error) {
          return error.code == "GTI-S2017";
        });
    if (result.hirValid != overlooking || reported == overlooking ||
        inspectedMir != overlooking || structuralReachedCallback ||
        (overlooked != 0) != overlooking) {
      std::cerr << "overlooking=" << overlooking << " hir=" << result.hirValid
                << " reported=" << reported << '\n';
      ++failures;
    }
  }
  return failures;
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
      "int never() { return 4; }\n"
      "int part() { return same<int>(1) + same<Held>(Held(2)).get(); }\n"
      "int main() { nothing(); return part() - 3; }\n";
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.lowerReachableOnly = true;
  const FrontendResult built = Frontend(options).analyze("main.gti", source);
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    settleRegionBodies(hir, mir, schemes, *report);
  };
  const FrontendResult checked = Frontend(options).analyze("main.gti", source);
  int failures = 0;
  const auto expect = [&](std::string_view missing, std::string_view what) {
    const std::string text =
        formatLinkedBodies(built, accountedRegionBodies(&*report));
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
  // A build after an edit also links a new function that nothing calls yet.
  FrontendOptions complete;
  const FrontendResult edited = Frontend(complete).analyze("main.gti", source);
  if (const std::string text =
          formatLinkedBodies(edited, accountedRegionBodies(&*report));
      !contains(text, " unaccounted=0\n") ||
      !contains(formatLinkedBodies(edited, {}), "NOT JUDGED: never")) {
    std::cerr << "a function that nothing calls: " << text;
    ++failures;
  }
  if (!contains(formatLinkedBodies(built, {}), "NOT JUDGED: main")) {
    std::cerr << "a program that was not judged at all looks clean\n";
    ++failures;
  }
  return failures;
}

namespace {

// The check's verdicts on `source`, as the report has them.
std::map<std::string, std::vector<RegionVerdict>>
verdictsOf(const std::string &source, FrontendResult *analysed = nullptr) {
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.lowerReachableOnly = true;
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

// Generic code gets no MIR where nothing instantiates it, and the report says
// which bodies that leaves without a verdict.
GTI_UNIT_TEST(region_check_uninstantiated_bodies) {
  const std::string source = R"(
T used<T>(T x) { return x; }
T unused<T>(T x) { return x; }
int plain() { return 1; }
class Box<T> {
public:
  T item;
  Box(T item) : item(item) {}
  T get() { return this.item; }
  T other() { return this.item; }
};
class Never<T> {
public:
  int item;
  Never() : item(1) {}
  ~Never() {}
};
class Plain { public: Plain() {} T of<T>(T x) { return x; } };
int main() { return used<int>(1) + Box<int>(2).get(); }
)";
  int failures = 0;
  for (const bool inside : {true, false}) {
    RegionCheckReport report;
    FrontendOptions options;
    options.lowerReachableOnly = true;
    options.inspectionOnly = !inside;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      report = checkRegions(hir, mir, schemes);
    };
    const FrontendResult result = Frontend(options).analyze("main.gti", source);
    std::string names;
    for (const std::string &one : report.uninstantiated)
      names += one.substr(0, one.find(' ')) + ' ';
    const std::string expected = "Box::other Never::constructor "
                                 "Never::destructor Plain::of unused ";
    const std::string brief = formatRegionReport(report, false);
    if (names != expected ||
        !contains(brief, "uninstantiated: 5 generic bodies") ||
        contains(brief, "Never::constructor") ||
        !contains(formatRegionReport(report, true),
                  "uninstantiated: Never::constructor (")) {
      std::cerr << (inside ? "in a build: " : "apart: ") << names << '\n';
      ++failures;
    }
  }
  return failures;
}

// What only a constant runs is judged like everything else, once for each
// instance and with what it calls.
GTI_UNIT_TEST(region_check_constant_instances) {
  // The use comes in a branch that the evaluation does not take: today's
  // evaluator refuses every reference that it meets.
  const std::string wrong = "mut int y = x; int& r = y; y = 5; result = r;";
  const std::string right = "mut int y = x; int& r = y; result = r; y = 5;";
  struct Case {
    std::string_view what, name, before, after;
  };
  const Case cases[] = {
      {"a function", "part", "constexpr int part<T>(int x) {",
       "constexpr int four = part<int>(4);\n"
       "int main() { return four - 4; }"},
      {"a method", "Box::part",
       "class Box<T> { public: int v; constexpr Box(int v) : v(v) {}\n"
       "  constexpr int part(int x) {",
       "};\nconstexpr int four = Box<int>(1).part(4);\n"
       "int main() { return four - 4; }"},
      {"a constructor", "Box::constructor",
       "class Box<T> { public: mut int v = 0;\n  constexpr Box(int x) {",
       "};\nconstexpr int four = Box<int>(4).v;\n"
       "int main() { return four; }"},
      {"static_assert", "part", "constexpr int part<T>(int x) {",
       "static_assert(part<int>(4) == 4);\nint main() { return 0; }"},
      // An extent names a constant and cannot call a function itself.
      {"an array's extent", "part", "constexpr int part<T>(int x) {",
       "constexpr int two = part<int>(2);\n"
       "int main() { int[two] values = {0, 0}; return values[0]; }"},
      {"if constexpr", "part", "constexpr int part<T>(int x) {",
       "int main() { if constexpr (part<int>(4) == 4) { return 0; }\n"
       "  return 1; }"},
      {"consteval", "part", "consteval int part<T>(int x) {",
       "int main() { return part<int>(4) - 4; }"},
      {"consteval that nothing calls", "part", "consteval int part(int x) {",
       "int main() { return 0; }"},
      {"what an evaluation did not reach", "part",
       "constexpr int part<T>(int x) {",
       "constexpr int outer<T>(int x) {\n"
       "  if (x == 1000) { return part<T>(x); } return x; }\n"
       "constexpr int four = outer<int>(4);\n"
       "int main() { return four - 4; }"},
  };
  int failures = 0;
  for (const Case &one : cases)
    for (const bool unsafe : {true, false}) {
      const bool constructs = one.name.ends_with("constructor");
      const std::string source =
          std::string(one.before) + " mut int result = x; if (x == 1000) { " +
          (unsafe ? wrong : right) + " } " +
          (constructs ? "this.v = result;" : "return result;") + " }\n" +
          std::string(one.after) + "\n";
      FrontendResult analysed;
      const auto found = verdictsOf(source, &analysed);
      const auto body = found.find(std::string(one.name));
      const std::vector<RegionVerdict> expected{
          unsafe ? RegionVerdict::Rejected : RegionVerdict::Accepted};
      // Today's evaluator refuses these two, so nothing has their MIR.
      if (unsafe && (constructs || one.what == "consteval")) {
        if (analysed.canGenerateCode()) {
          std::cerr << one.what << " is evaluated now, so test its verdict\n";
          ++failures;
        }
        continue;
      }
      if (!analysed.canGenerateCode() || body == found.end() ||
          body->second != expected) {
        std::cerr << one.what << (unsafe ? ", unsafe" : ", safe") << '\n';
        for (const Diagnostic &diagnostic : analysed.diagnostics)
          std::cerr << "  " << diagnostic.message << '\n';
        for (const auto &[name, verdicts] : found)
          std::cerr << "  " << name << " x" << verdicts.size() << '\n';
        ++failures;
      }
    }
  return failures;
}

// A closure cannot run in a constant today. When it can, its body has to be
// judged as well.
GTI_UNIT_TEST(region_check_constant_closure_refused) {
  FrontendResult analysed;
  (void)verdictsOf("constexpr int apply<F>(F f) { return f(4); }\n"
                   "constexpr int four = apply([](int x) -> int {\n"
                   "  return x; });\n"
                   "int main() { return four - 4; }\n",
                   &analysed);
  return analysed.canGenerateCode() ? 1 : 0;
}

// Should the program lack what a constant runs, each such body counts as one
// that could not be checked.
GTI_UNIT_TEST(region_check_constant_instances_missing) {
  std::optional<RegionCheckReport> report;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &,
                           const MirProgram &) {
    report = checkRegions(HirProgram(), MirProgram(), schemes);
  };
  const FrontendResult checked = Frontend(options).analyze(
      "main.gti", "constexpr int part<T>(int x) { return x; }\n"
                  "static_assert(part<int>(4) == 4);\n"
                  "int main() { return 0; }\n");
  if (!checked.canGenerateCode() || !report)
    return 1;
  const std::string text = formatRegionReport(*report, false);
  if (contains(text, " unsupported=1 ") && contains(text, " unaccounted=0 ") &&
      contains(text, "region-check body constant part:1 ") &&
      contains(text, "a body that only a constant runs, without MIR: 1 "))
    return 0;
  std::cerr << text;
  return 1;
}

// The constructor of a class for one form of argument needs no arguments to be
// chosen, so it is judged even if nothing calls it. Even when the argument
// is a borrow, local use is valid and retaining a local in the caller is not.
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
  expect("Fixed", borrow + reads, RegionVerdict::Accepted);
  expect("Fixed", borrow + stores, RegionVerdict::Rejected);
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
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    report = checkRegions(hir, mir, schemes);
    settleRegionBodies(hir, mir, schemes, *report);
  };
  const FrontendResult checked = Frontend(options).analyze("main.gti", source);
  const auto linked = [&] {
    return formatLinkedBodies(built, accountedRegionBodies(&*report));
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

// Only `--emit-mir` needs the text of the checked program, and that of a large
// one takes gigabytes.
GTI_UNIT_TEST(region_check_keeps_no_text) {
  const char *before = std::getenv("GTI_REGION_CHECK");
  const std::string saved = before ? before : "";
  setenv("GTI_REGION_CHECK", "1", 1);
  const auto run = [] {
    const auto root = std::filesystem::path(__FILE__)
                          .parent_path()
                          .parent_path()
                          .parent_path() /
                      "stdlib";
    printRegionCheck({}, [&](const FrontendOptions &options) {
      return Frontend(options).analyze(
          std::filesystem::current_path() / "text.gti",
          "int main() { return 0; }", {root / "prelude.gti"}, {}, {root});
    });
    return checkedMirText().contains("main");
  };
  const bool kept = run();
  keepCheckedMir();
  const bool wanted = run();
  if (before)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  if (kept)
    std::cerr << "the text is kept for nobody\n";
  if (!wanted)
    std::cerr << "the text that was asked for is missing\n";
  return int(kept) + int(!wanted);
}

// The analysis for the check looks at no more of the library's bodies than the
// analysis of the build does. A plain check looks at all of them.
GTI_UNIT_TEST(region_check_analyses_what_is_reached) {
  const char *before = std::getenv("GTI_REGION_CHECK");
  const std::string saved = before ? before : "";
  setenv("GTI_REGION_CHECK", "1", 1);
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto run = [&](FrontendOptions options) {
    FrontendWorkMetrics work;
    options.workMetrics = &work;
    const FrontendResult result = Frontend(options).analyze(
        std::filesystem::current_path() / "reached.gti", R"(
import std.vector;
class Box<T> {
public:
  mut T value;
  Box(T value) : value(value) {}
  int uncalled() { return 1; }
};
int alone() { return Box<int>(1).value; }
int main() { mut auto v = std::vector<int>(); v.push_back(1); return v[0]; }
)",
        {root / "prelude.gti"}, {}, {root});
    if (!result.canGenerateCode())
      throw std::runtime_error(result.diagnostics.empty()
                                   ? "the program is not valid"
                                   : result.diagnostics.front().message);
    return std::pair{work.semanticDeferredBodies,
                     work.semanticAnalyzedDeferredBodies};
  };
  int failures = 0;
  for (const bool artifact : {true, false}) {
    FrontendOptions options;
    options.lowerLibraryReachableOnly = artifact;
    std::pair<std::size_t, std::size_t> judged;
    const auto bodies =
        printRegionCheck(options, [&](const FrontendOptions &checked) {
          judged = run(checked);
          FrontendOptions own = checked;
          own.workMetrics = nullptr;
          return Frontend(own).analyze(
              std::filesystem::current_path() / "text.gti",
              "int main() { return 0; }", {root / "prelude.gti"}, {}, {root});
        });
    if (artifact)
      options.trustedBodies = TrustedBodyAnalysis::Reachable;
    const auto built = run(options);
    std::cerr << (artifact ? "artifact" : "check") << ": deferred "
              << judged.first << " analysed " << judged.second
              << ", in the build " << built.first << " and " << built.second
              << '\n';
    // A plain check defers nothing, so that every body is judged.
    if (!bodies || judged.first != built.first ||
        judged.second > built.second || (judged.first == 0) == artifact)
      ++failures;
  }
  if (before)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  return failures;
}

// Behind an error that is overlooked, the MIR can still be refused. What the
// check says of such MIR is shown, marked, when both are asked for.
GTI_UNIT_TEST(region_check_past_refusal_beside_error) {
  const char *before = std::getenv("GTI_REGION_CHECK");
  const std::string saved = before ? before : "";
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const auto run = [&](const char *asked) {
    setenv("GTI_REGION_CHECK", asked, 1);
    std::ostringstream text;
    auto *const errors = std::cerr.rdbuf(text.rdbuf());
    printRegionCheck({}, [&](const FrontendOptions &options) {
      return Frontend(options).analyze(
          std::filesystem::current_path() / "twice.gti",
          "class Item { public: mut int n = 1; Item() = default;\n"
          "  void operator+=(Item& other) mut { this.n += other.n; } };\n"
          "void twice(mut Item& x) { x += x; }\n"
          "int main() { return 0; }\n",
          {root / "prelude.gti"}, {}, {root});
    });
    std::cerr.rdbuf(errors);
    return text.str();
  };
  const std::string shown = run("all,past-refusals,beside-errors");
  const std::string hidden = run("all,past-refusals");
  if (before)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  const bool ok =
      contains(shown, "region-check NOT JUDGED: refused today: ") &&
      contains(shown, "past-refusal overlooked GTI-S2017 at line 3") &&
      contains(shown, "past-refusal NOT JUDGED: internal error: ") &&
      contains(shown, "beside-error body twice") &&
      contains(shown, "beside-error reject: "
                      "kind=mutably-borrowed-while-borrowed function=twice") &&
      !contains(shown, "region-check body") &&
      !contains(hidden, "beside-error") && !contains(hidden, "body twice");
  if (!ok)
    std::cerr << shown << hidden;
  return ok ? 0 : 1;
}

// The check in the build's own analysis leaves the result as it is: the
// program that is compiled, the messages and the statistics. The constructors
// that nothing calls are judged all the same.
GTI_UNIT_TEST(region_check_in_the_build) {
  const char *outer = std::getenv("GTI_REGION_CHECK");
  const std::string saved = outer ? outer : "";
  setenv("GTI_REGION_CHECK", "all", 1);
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  int failures = 0;
  const auto fail = [&](std::string_view why) {
    std::cerr << why << '\n';
    ++failures;
  };
  const std::string source = R"(
import std.vector;
class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
int read(V<_> v) { return v.n; }
class Box<T> { public: mut T value; Box(T value) : value(value) {} };
class Uncalled {
public:
  mut int kept;
  Uncalled(int by) : kept(by) {
    mut int here = by;
    mut int& alias = here;
    here = 2;
    alias = 3;
    kept = Box<uint8_t>(uint8_t(4)).value == 4 ? 1 : 0;
  }
};
int main() {
  auto f = [](V<_> v) -> int { return read(v); };
  int k = 1;
  return f(V<_>(k)) + Box<int>(1).value - 2;
}
)";
  const auto analyze = [&](BuildRegionCheck *check, FrontendWorkMetrics &work) {
    FrontendOptions options;
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
    options.trustedBodies = TrustedBodyAnalysis::Reachable;
    options.workMetrics = &work;
    if (check && !check->attach(options))
      fail("the check does not apply");
    return Frontend(options).analyze(
        std::filesystem::current_path() / "own.gti", source,
        {root / "prelude.gti"}, {}, {root});
  };
  FrontendWorkMetrics plainWork, checkedWork;
  BuildRegionCheck check;
  const WorkCensus start = workCensus();
  const FrontendResult plain = analyze(nullptr, plainWork);
  const WorkCensus middle = workCensus();
  const FrontendResult checked = analyze(&check, checkedWork);
  const WorkCensus end = workCensus();
  for (std::size_t kind = 0; kind < end.counts.size(); ++kind)
    if (middle.counts[kind] - start.counts[kind] !=
        end.counts[kind] - middle.counts[kind])
      fail("the work counts differ: " + std::to_string(kind));
  std::ostringstream text;
  auto *const errors = std::cerr.rdbuf(text.rdbuf());
  check.print(checked);
  std::cerr.rdbuf(errors);
  if (outer)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  if (!plain.canGenerateCode() || !checked.canGenerateCode())
    fail("the program is not valid");
  if (MirPrinter().print(plain.mir) != MirPrinter().print(checked.mir))
    fail("the MIR to compile differs");
  if (plain.hir.constructorInstances().size() !=
          checked.hir.constructorInstances().size() ||
      plain.hir.functionInstances().size() !=
          checked.hir.functionInstances().size())
    fail("the build has an instance that only the check needs");
  if (plain.diagnostics.size() != checked.diagnostics.size())
    fail("the messages differ");
  if (plainWork.hirFunctionInstances != checkedWork.hirFunctionInstances ||
      plainWork.semanticAnalyzedDeferredBodies !=
          checkedWork.semanticAnalyzedDeferredBodies)
    fail("the statistics differ");
  if (!contains(text.str(), "body Uncalled::constructor") ||
      !contains(text.str(), "function=Uncalled::constructor") ||
      contains(text.str(), "NOT JUDGED"))
    fail(text.str());
  return failures;
}

// Whatever the program itself says is judged in the build, though nothing
// calls it. Only instances exist of what is generic. The build leaves out
// copies of field initializers of the standard library's classes, which no
// code runs and the library's own check judges.
GTI_UNIT_TEST(region_check_in_the_build_uncalled) {
  const char *outer = std::getenv("GTI_REGION_CHECK");
  const std::string saved = outer ? outer : "";
  setenv("GTI_REGION_CHECK", "all", 1);
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  const std::string wrong = "mut int v = 1; int& q = v; v = 2; ";
  const std::string source =
      "import std.string;\n"
      "int uncalled() { " +
      wrong +
      "return q; }\n"
      "class User { public: mut int k = 0; User() = default;\n"
      "  int method() { " +
      wrong +
      "return q; }\n"
      "  static int fixed() { " +
      wrong +
      "return q; } };\n"
      "class Made { public: mut int k = 0; Made() { " +
      wrong +
      "this.k = q; } };\n"
      "class Ended { public: mut int k = 0; Ended() = default;\n"
      "  ~Ended() { " +
      wrong +
      "this.k = q; } };\n"
      "class Lambda { public: int n = []() { " +
      wrong +
      "return q; }(); };\n"
      "class Text { public: std::string_view s = std::string(\"x\").view(); "
      "};\n"
      "class TextMade { public: std::string_view s = "
      "std::string(\"x\").view(); TextMade() {} };\n"
      "class Box<T> { public: mut int k = 0; Box() = default;\n"
      "  Box(T x) { " +
      wrong +
      "this.k = q; }\n"
      "  int never() { " +
      wrong +
      "return q; } };\n"
      "T generic<T>(T x) { " +
      wrong +
      "int z = q; return x; }\n"
      "int instance() { return generic<int>(1) + Box<int>(1).k; }\n"
      "int main() { return 0; }\n";
  FrontendOptions options;
  options.lowerReachableOnly = true;
  options.lowerLibraryReachableOnly = true;
  options.trustedBodies = TrustedBodyAnalysis::Reachable;
  options.overlook = [](const Diagnostic &error) {
    return error.code == "GTI-S2045" || error.code == "GTI-S2017";
  };
  BuildRegionCheck check;
  int failures = check.attach(options) ? 0 : 1;
  const FrontendResult checked =
      Frontend(options).analyze(std::filesystem::current_path() / "own.gti",
                                source, {root / "prelude.gti"}, {}, {root});
  std::ostringstream text;
  auto *const errors = std::cerr.rdbuf(text.rdbuf());
  const auto accounted = check.print(checked);
  std::cerr.rdbuf(errors);
  if (outer)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  for (const std::string_view name :
       {"uncalled", "User::method", "User::fixed", "Made::constructor",
        "Ended::destructor", "closure-1", "TextMade::constructor",
        "Box::constructor", "generic"})
    if (!contains(text.str(), "function=" + std::string(name) + " ")) {
      std::cerr << "not rejected: " << name << '\n';
      ++failures;
    }
  // Not decided: the end of a temporary in an initializer outside of any
  // constructor.
  for (const std::string_view name : {"Text::fields", "TextMade::fields"}) {
    const std::string report = text.str();
    const std::size_t at = report.find("body " + std::string(name) + " ");
    if (at == std::string::npos ||
        !contains(report.substr(at, report.find('\n', at) - at),
                  ": unsupported ")) {
      std::cerr << "judged otherwise: " << name << '\n';
      ++failures;
    }
  }
  // These bodies were inspected past an actual refusal. They must all
  // remain visible, without crediting them to a successful build.
  if (!accounted.empty() ||
      !contains(text.str(), "region-check NOT JUDGED: refused today:") ||
      contains(text.str(), "past-refusal NOT JUDGED") || failures != 0) {
    std::cerr << text.str();
    ++failures;
  }
  return failures;
}

// Only the build's own successful check may publish a record. Comparison
// runs can print evidence, including errors, without leaving a reusable row.
GTI_UNIT_TEST(region_check_record_admission) {
  const char *outer = std::getenv("GTI_REGION_CHECK");
  const std::string saved = outer ? outer : "";
  int failures = 0;
  const auto run = [&](const char *setting, const char *what, bool attach,
                       bool publish, const auto &edit) {
    setenv("GTI_REGION_CHECK", setting, 1);
    FrontendOptions options;
    BuildRegionCheck check;
    const bool attached = check.attach(options);
    if (attached != attach) {
      std::cerr << what << ": unexpected analysis mode\n";
      ++failures;
    }
    if (!attached)
      return;
    FrontendResult result =
        Frontend(options).analyze(std::filesystem::current_path() / "proof.gti",
                                  "int main() { return 1; }\n");
    if (!result.canGenerateCode() || result.hir.functionInstances().empty()) {
      std::cerr << what << ": no program\n";
      ++failures;
      return;
    }
    const MirBodyAddress main{MirBodyKind::Function,
                              result.hir.functionInstances().front().id};
    edit(result);
    std::ostringstream text;
    auto *const errors = std::cerr.rdbuf(text.rdbuf());
    check.record(result, false);
    std::cerr.rdbuf(errors);
    const auto *row = result.mir.regionRelations(main);
    if (bool(row && row->determined) != publish ||
        !contains(text.str(), "region-check record: accepted main")) {
      std::cerr << what << ": unexpected saved result or missing comparison\n"
                << text.str();
      ++failures;
    }
  };
  const auto unchanged = [](FrontendResult &) {};
  run("records", "build", true, true, unchanged);
  run("all,records", "verbose build", true, true, unchanged);
  run("records,second", "second analysis", false, false, unchanged);
  run("past-refusals,records", "overlooked errors", false, false, unchanged);
  run("records,beside-errors", "diagnostic analysis", true, false, unchanged);
  run("records", "cancelled", true, false,
      [](FrontendResult &r) { r.cancelled = true; });
  run("records", "suppressed diagnostics", true, false,
      [](FrontendResult &r) { r.hadSuppressedDiagnostics = true; });
  run("records", "missing analysis", true, false,
      [](FrontendResult &r) { r.inspectionGap = "unlowered constructor"; });
  run("records", "invalid MIR", true, false,
      [](FrontendResult &r) { r.mirValid = false; });
  run("records", "reported error", true, false, [](FrontendResult &r) {
    Diagnostic error;
    error.severity = DiagnosticSeverity::Error;
    r.diagnostics.push_back(error);
  });
  // The real driver decides warning suppression after the MIR inspection.
  // A disabled warning therefore exercises the ordering of those two steps.
  for (const bool warn : {false, true}) {
    setenv("GTI_REGION_CHECK", "records", 1);
    const auto path = std::filesystem::current_path() / "admit.gti";
    const driver::CompilationRequest request(
        path, {}, TargetInfo::host(), OptimizationLevel::O0, CppStandard::Cpp20,
        {}, {}, {}, WarningPolicy({"unused-mut"}));
    SourceLoader loader;
    driver::CompilationInputs inputs;
    inputs.sourceGraph =
        loader.load(path, warn ? "int main() { mut int n = 1; return n; }\n"
                               : "int main() { int n = 1; return n; }\n");
    inputs.sources = loader.sources();
    inputs.sourceValid = !loader.hadError();
    std::ostringstream text;
    auto *const errors = std::cerr.rdbuf(text.rdbuf());
    const auto result =
        driver::detail::analyzeForArtifact(request, std::move(inputs), nullptr);
    std::cerr.rdbuf(errors);
    if (!result.canGenerateCode() || !result.diagnostics.empty() ||
        result.hadSuppressedDiagnostics != warn ||
        result.hir.functionInstances().empty() ||
        !contains(text.str(), "region-check record: accepted main")) {
      std::cerr << "unexpected driver analysis, warning=" << warn << '\n'
                << text.str();
      ++failures;
      continue;
    }
    const auto *row = result.mir.regionRelations(
        {MirBodyKind::Function, result.hir.functionInstances().front().id});
    if (bool(row && row->determined) == warn) {
      std::cerr << "unexpected driver row, warning=" << warn << '\n';
      ++failures;
    }
  }
  if (outer)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  return failures;
}

// One stable body identity must correspond to one accepted judgment. A
// report that also names an unjudged sibling cannot certify that instance.
GTI_UNIT_TEST(region_check_record_identity) {
  int failures = 0;
  const auto run = [&](const char *what, bool expectRow, const auto &edit) {
    FrontendOptions options;
    std::optional<RegionCheckReport> checked;
    options.inspectMir = [&](RegionSchemeProvider &schemes,
                             const HirProgram &hir, const MirProgram &mir) {
      checked = checkRegions(hir, mir, schemes, true);
      settleRegionBodies(hir, mir, schemes, *checked);
    };
    FrontendResult built =
        Frontend(options).analyze("identity.gti", "int main() { return 0; }\n");
    if (!built.canGenerateCode() || !checked ||
        built.hir.functionInstances().empty()) {
      std::cerr << what << ": no checked program\n";
      ++failures;
      return;
    }
    const MirBodyAddress address{MirBodyKind::Function,
                                 built.hir.functionInstances().front().id};
    const auto main = std::ranges::find_if(checked->bodies, [&](const auto &b) {
      return b.address.kind == address.kind && b.address.owner == address.owner;
    });
    if (main == checked->bodies.end() || !main->row.determined) {
      std::cerr << what << ": missing control judgment\n";
      ++failures;
      return;
    }
    edit(*checked, *main);
    const std::string log =
        recordRegionRows(built, *checked, false, RegionRecordMode::Store);
    const auto *row = built.mir.regionRelations(address);
    if (bool(row && row->determined) != expectRow) {
      std::cerr << what << ": incorrect proof admission\n" << log;
      ++failures;
    }
  };
  run("unique", true, [](auto &, auto &) {});
  run("rejection", false,
      [](auto &, auto &body) { body.verdict = RegionVerdict::Rejected; });
  run("unsupported", false,
      [](auto &, auto &body) { body.verdict = RegionVerdict::Unsupported; });
  run("unverified", false, [](auto &, auto &body) {
    body.verification = "solution did not verify";
  });
  run("duplicate judgment", false,
      [](auto &report, auto &body) { report.bodies.push_back(body); });
  run("conflicting bookkeeping", false, [](auto &report, auto &body) {
    report.unjudged.push_back(body.address);
  });
  run("unjudged sibling", false, [](auto &report, auto &body) {
    const auto [kind, owner] = body.address;
    report.names[{kind, owner + 1}] = report.names.at({kind, owner});
    report.unjudged.push_back({kind, owner + 1});
  });
  return failures;
}

// Spelling evidence for a resolved reference never supplies a missing referent
// or constructor dependency. Keep the other producers of S2017/S2045 closed.
GTI_UNIT_TEST(region_check_reference_spelling_keeps_structure) {
  const std::vector<std::pair<std::string, std::string>> cases{
      {"void referent", R"(
class Field<T> { public: T item; Field(T item) : item(item) {} };
int inspect(Field<void&>& value) { return 1; }
int main() { return 0; }
)"},
      {"missing field supplier", R"(
class Field<T> { public: T item; Field() {} };
int first<lifetime a>(int&<a> x) { Field<int&<a>> f{}; return 1; }
int main() { int n = 1; return first(n); }
)"},
      {"unknown nested referent", R"(
class Field<T> { public: T item; Field(T item) : item(item) {} };
int inspect(Field<Missing&>& value) { return 1; }
int main() { return 0; }
)"}};
  int failures = 0;
  for (const auto &[name, source] : cases) {
    const auto ordinary = Frontend().analyze("field-structure.gti", source);
    bool inspectedMir = false;
    bool structuralReachedCallback = false;
    FrontendOptions options;
    options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &,
                             const MirProgram &) { inspectedMir = true; };
    options.overlook = [&](const Diagnostic &diagnostic) {
      if (diagnostic.code != "GTI-S2017" && diagnostic.code != "GTI-S2045" &&
          diagnostic.code != "GTI-S2127")
        return false;
      structuralReachedCallback |= diagnostic.continuation !=
                                   DiagnosticContinuation::BorrowConstraintOnly;
      return true;
    };
    const auto comparison =
        Frontend(options).analyze("field-structure.gti", source);
    // Preserve each unmarked error, with duplicate count and exact source site.
    std::vector<bool> matched(comparison.diagnostics.size(), false);
    std::size_t required = 0;
    bool retained = true;
    for (const auto &diagnostic : ordinary.diagnostics) {
      if (diagnostic.severity != DiagnosticSeverity::Error ||
          diagnostic.continuation ==
              DiagnosticContinuation::BorrowConstraintOnly)
        continue;
      ++required;
      bool found = false;
      for (std::size_t index = 0; index < comparison.diagnostics.size();
           ++index) {
        const auto &other = comparison.diagnostics[index];
        if (!matched[index] && other.code == diagnostic.code &&
            other.message == diagnostic.message &&
            other.primary == diagnostic.primary &&
            other.continuation == DiagnosticContinuation::RequiresStructure) {
          matched[index] = true;
          found = true;
          break;
        }
      }
      retained &= found;
    }
    const bool internal = std::ranges::any_of(
        comparison.diagnostics, [](const Diagnostic &diagnostic) {
          return diagnostic.code == "GTI-B0001";
        });
    if (required == 0 || !retained || ordinary.hirValid ||
        comparison.hirValid || inspectedMir || structuralReachedCallback ||
        internal) {
      std::cerr << name << ": comparison lost structural refusal\n";
      ++failures;
    }
  }
  return failures;
}

// A refusal inspected inside a generic callee can never vouch for its
// consumers, even when the comparison is explicitly asked for records.
GTI_UNIT_TEST(region_check_past_refusal_has_no_caller_records) {
  const char *before = std::getenv("GTI_REGION_CHECK");
  const std::string saved = before ? before : "";
  setenv("GTI_REGION_CHECK", "all,past-refusals,records", 1);
  int failures = 0;
  for (const bool invalid : {false, true}) {
    const std::string source = invalid ? R"(
T& local<T>(T value) { return (value); }
int forward() { return local<int>(2); }
int main() { return forward(); }
)"
                                       : "int main() { return 0; }";
    std::ostringstream text;
    auto *const errors = std::cerr.rdbuf(text.rdbuf());
    const auto bodies =
        printRegionCheck({}, [&](const FrontendOptions &options) {
          return Frontend(options).analyze("main.gti", source);
        });
    std::cerr.rdbuf(errors);
    const auto report = text.str();
    if (!bodies ||
        (invalid &&
         (!bodies->empty() || !contains(report, "region-check NOT JUDGED") ||
          !contains(report, "past-refusal overlooked GTI-S2017") ||
          contains(report, "region-check record:"))) ||
        (!invalid && !contains(report, "region-check record: accepted main"))) {
      std::cerr << report;
      ++failures;
    }
  }
  if (before)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  return failures;
}

// Preset inspection callbacks must not turn a partial comparison into a
// successful build record, even without an explicit past-refusals setting.
GTI_UNIT_TEST(region_check_preset_overlook_records) {
  const char *before = std::getenv("GTI_REGION_CHECK");
  const std::string saved = before ? before : "";
  setenv("GTI_REGION_CHECK", "all,records", 1);
  const std::string source = "int& local(int value) { return value; }\n"
                             "int main() { return local(1); }\n";
  int failures = 0;
  for (bool attached : {false, true}) {
    FrontendOptions options;
    options.overlook = [](const Diagnostic &d) {
      return d.code == "GTI-S2017";
    };
    std::ostringstream text;
    auto *errors = std::cerr.rdbuf(text.rdbuf());
    std::optional<std::set<std::string>> bodies;
    if (attached) {
      BuildRegionCheck check;
      if (check.attach(options)) {
        auto result = Frontend(options).analyze("main.gti", source);
        bodies = check.print(result);
        check.record(result, false);
        for (const auto &function : result.hir.functionInstances())
          if (result.mir.regionRelations({MirBodyKind::Function, function.id}))
            ++failures;
      }
    } else {
      bodies = printRegionCheck(options, [&](const FrontendOptions &opts) {
        return Frontend(opts).analyze("main.gti", source);
      });
    }
    std::cerr.rdbuf(errors);
    if (!bodies || !bodies->empty() ||
        !contains(text.str(), "past-refusal overlooked GTI-S2017") ||
        contains(text.str(), "region-check record:")) {
      std::cerr << text.str();
      ++failures;
    }
  }
  if (before)
    setenv("GTI_REGION_CHECK", saved.c_str(), 1);
  else
    unsetenv("GTI_REGION_CHECK");
  return failures;
}

// Comparison-only error filtering must neither warm a shared cache nor hide
// the same refusal on a normal request in either order.
GTI_UNIT_TEST(region_check_filter_cache_isolation) {
  const std::string source = "int& local(int value) { return value; }\n"
                             "int main() { return local(1); }\n";
  int failures = 0;
  for (bool compareFirst : {false, true}) {
    FrontendOptions shared;
    shared.cache = std::make_shared<FrontendCache>();
    shared.instanceCache = std::make_shared<InstanceAnalysisCache>();
    shared.preambleCache = std::make_shared<SemanticPreambleCache>();
    shared.mirVerificationCache = std::make_shared<MirVerificationCache>();
    for (bool compare : {compareFirst, !compareFirst, false}) {
      auto options = shared;
      const auto parsed = shared.cache->stats().entries;
      const auto instances = shared.instanceCache->stats().entries;
      bool inspected = false, filtered = false;
      if (compare) {
        options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &,
                                 const MirProgram &) { inspected = true; };
        options.overlook = [&](const Diagnostic &d) {
          filtered |= d.code == "GTI-S2017";
          return true;
        };
      }
      const auto result = Frontend(options).analyze("isolated.gti", source);
      const bool refused =
          std::ranges::any_of(result.diagnostics, [](const auto &d) {
            return d.code == "GTI-S2017";
          });
      // The independent MIR check must still reject the escaping local
      // even when comparison stepped past the earlier semantic error.
      const bool mirRejection =
          std::ranges::any_of(result.diagnostics, [](const auto &d) {
            return d.code == "GTI-S2017" &&
                   d.message.starts_with("A returned borrow does not outlive");
          });
      if (inspected != compare || filtered != compare ||
          result.hirValid != compare || !refused || mirRejection != compare ||
          (compare && (parsed != shared.cache->stats().entries ||
                       instances != shared.instanceCache->stats().entries))) {
        std::cerr << "shared cache affected by comparison, compare=" << compare
                  << '\n';
        ++failures;
      }
    }
    shared.inspectionOnly = false;
    shared.inspectMir = [](RegionSchemeProvider &, const HirProgram &,
                           const MirProgram &) {};
    shared.overlook = [](const Diagnostic &) { return true; };
    const auto build = Frontend(shared).analyze("isolated.gti", source);
    if (build.hirValid ||
        std::ranges::none_of(build.diagnostics, [](const auto &d) {
          return d.code == "GTI-S2017";
        })) {
      std::cerr << "a build used an inspection-only filter\n";
      ++failures;
    }
  }
  return failures;
}

// A resolved lifetime conflict in the callee and an unrepresentable
// temporary binding in its caller are independent. Only the former can be
// compared, and only in a program with a complete call plan.
GTI_UNIT_TEST(region_check_temporary_caller_and_result_relation) {
  int failures = 0;
  for (bool badResult : {false, true}) {
    for (bool temporary : {false, true}) {
      const std::string source =
          "struct View<lifetime a> { int&<a> held; int own = 0;\n"
          "  View(int&<a> held) : held(held) {} };\n"
          "int&<a> get<lifetime a>(View<a>& view) { return view." +
          std::string(badResult ? "own" : "held") +
          "; }\nint main() { int owner = 1; View<_> v{owner};\n"
          "  int& r = get(" +
          (temporary ? "View<_>(owner)" : "v") + "); return r; }\n";
      FrontendOptions options;
      std::optional<RegionCheckReport> report;
      options.inspectMir = [&](RegionSchemeProvider &schemes,
                               const HirProgram &hir, const MirProgram &mir) {
        report = checkRegions(hir, mir, schemes);
      };
      options.overlook = [](const Diagnostic &) { return true; };
      const auto ordinary = Frontend().analyze("main.gti", source);
      const auto comparison = Frontend(options).analyze("main.gti", source);
      const auto argument = [](const FrontendResult &result) {
        for (const auto &d : result.diagnostics)
          if (d.code == "GTI-S2017" && d.primary.line == 5 &&
              contains(d.message, "Argument 1 cannot borrow a temporary") &&
              !permitsBorrowComparisonContinuation(d))
            return &d;
        return static_cast<const Diagnostic *>(nullptr);
      };
      for (const auto *result : {&ordinary, &comparison})
        for (const auto &d : result->diagnostics)
          failures += d.code == "GTI-B0001";
      bool relation = false;
      for (const auto &d : ordinary.diagnostics)
        relation |= d.code == "GTI-S2127" && d.primary.line == 3;
      failures += relation != badResult;
      failures += ordinary.semanticValid != (!badResult && !temporary);
      if (temporary) {
        const auto *before = argument(ordinary);
        const auto *after = argument(comparison);
        failures += !before || !after || before->primary != after->primary ||
                    before->message != after->message || report.has_value() ||
                    comparison.semanticValid || comparison.hirValid;
        for (const auto &function : comparison.hir.functionInstances())
          if (comparison.mir.regionRelations(
                  {MirBodyKind::Function, function.id}))
            ++failures;
        continue;
      }
      if (!report || !comparison.hirValid) {
        ++failures;
        continue;
      }
      bool found = false;
      for (const auto &body : report->bodies) {
        found |= body.name == "get";
        if (badResult && body.name == "get") {
          failures += body.verdict != RegionVerdict::Rejected ||
                      body.errors.empty() ||
                      body.errors.front().kind != "relation-missing" ||
                      !body.errors.front().source ||
                      body.errors.front().source->line != 3;
        } else {
          failures += body.verdict != RegionVerdict::Accepted;
        }
      }
      failures += !found;
    }
  }
  return failures;
}
