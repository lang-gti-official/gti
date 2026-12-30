// What a constant or a macro runs is judged before it runs (RFC 0021).
#include "../../src/compiler/staged_region_check.h"
#include "../../src/compiler/verified_macro_unit.h"
#include "../../src/lsp/staged_macro_store.h"
#include "gti/frontend.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <string_view>

namespace lang {
struct StagedRegionCheckTestAccess {
  // The decision about a program that has no message from the checker.
  static std::vector<Diagnostic> decide(RegionSchemeProvider &schemes,
                                        const RegionCheckReport &report,
                                        const HirProgram &hir,
                                        const MirProgram &mir) {
    const SourceManager sources;
    StagedRegionCheck check(schemes, sources, "main.gti");
    const bool accepted = check.decide(report, {}, hir, mir);
    auto errors = check.errors();
    // A refusal without a message, or a message without a refusal.
    if (accepted != errors.empty())
      errors.push_back({});
    return errors;
  }
};
} // namespace lang

using namespace lang;

namespace {

// `wrong` changes storage that a view still borrows. `right` does it before.
constexpr const char *common = R"gti(
struct Pair<lifetime a> {
  int&<a> held;
  mut int count = 1;
  constexpr Pair(int&<a> held) : held(held) {}
};
struct View {
  int& value;
  constexpr View(int& value) : value(value) {}
};
constexpr int& own_of<lifetime a>(Pair<a>& pair) { return pair.count; }
constexpr void keep(mut std::vector<View>& out, Pair& pair) {
  out.push_back(View(own_of(pair)));
}
)gti";
constexpr const char *wrongBody = R"gti(
constexpr int wrong() {
  int a = 1;
  mut std::vector<View<_>> views{};
  mut Pair<_> pair{a};
  keep(views, pair);
  pair.count = 5;
  return views[0u64].value;
}
)gti";
constexpr const char *rightBody = R"gti(
constexpr int right() {
  int a = 1;
  mut std::vector<View<_>> views{};
  mut Pair<_> pair{a};
  pair.count = 5;
  keep(views, pair);
  return views[0u64].value;
}
)gti";

FrontendResult analyze(const std::string &main, const std::string &library = {},
                       FrontendPhase stop = FrontendPhase::Mir) {
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-region-constants-" + std::to_string(std::random_device{}()));
  std::filesystem::create_directory(directory);
  if (!library.empty())
    std::ofstream(directory / "library.gti") << library;
  std::ofstream(directory / "main.gti") << main;
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  options.stopAfter = stop;
  auto result =
      Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                {standard / "prelude.gti"}, {}, {standard});
  std::filesystem::remove_all(directory);
  return result;
}

bool reports(const FrontendResult &result, std::string_view text) {
  return std::ranges::any_of(result.diagnostics, [&](const Diagnostic &one) {
    return one.severity == DiagnosticSeverity::Error &&
           (one.code == text || one.message.contains(text));
  });
}

constexpr std::string_view reason =
    "Cannot assign to storage while an overlapping borrow";
constexpr std::string_view refused =
    "The lifetime check refused code that this constant runs.";

int check(bool ok, const char *what, const FrontendResult &result) {
  if (ok)
    return 0;
  std::cerr << what << '\n';
  for (const Diagnostic &one : result.diagnostics)
    std::cerr << "  " << one.code << ' ' << one.message << '\n';
  return 1;
}

} // namespace

// Every place that needs a constant refuses the body, and none has its value.
GTI_UNIT_TEST(region_constants_run_after_the_check) {
  const std::string source =
      std::string("import std.vector;") + common + wrongBody;
  const std::string good =
      std::string("import std.vector;") + common + rightBody;
  int failures = 0;
  // Semantic analysis alone refuses it: no later phase has to.
  const auto wrong =
      analyze(source + "static_assert(wrong() == 6);\nint main() { return 0; }",
              {}, FrontendPhase::Semantics);
  failures += check(reports(wrong, reason) && reports(wrong, refused) &&
                        !reports(wrong, "GTI-S2079"),
                    "a wrong body gave an assertion its value", wrong);
  const auto extent = analyze(
      source + "constexpr int size = wrong();\nint main() { return 0; }", {},
      FrontendPhase::Semantics);
  failures += check(reports(extent, reason) && reports(extent, refused),
                    "a wrong body gave a variable its value", extent);
  const auto branch =
      analyze(source + "int main() { if constexpr (wrong() == 5) { return 1; } "
                       "return 0; }",
              {}, FrontendPhase::Semantics);
  failures += check(reports(branch, reason) && reports(branch, refused),
                    "a wrong body chose a branch", branch);
  const auto value =
      analyze(good + "static_assert(right() == 6);\nint main() { return 0; }",
              {}, FrontendPhase::Semantics);
  failures += check(reports(value, "GTI-S2079") && !reports(value, refused),
                    "a right body did not run", value);
  const auto right =
      analyze(good + "static_assert(right() == 5);\nint main() { return 0; }");
  failures += check(right.canGenerateCode(), "a right body was refused", right);
  return failures;
}

GTI_UNIT_TEST(region_constants_in_macros) {
  const auto library = [](const std::string &body, const std::string &call) {
    return std::string(
               "export module library;\nimport std.macro;\nimport std.string;\n"
               "import std.syntax;\nimport std.vector;\n") +
           common + body +
           "export #macro(proc) std::syntax::expr five(std::syntax::tokens "
           "input) {\n  int n = " +
           call +
           ";\n  if (n == 5) { return std::syntax::parse(std::syntax::literal("
           "\"5\", std::syntax::location(input, 0u64, 1u64))); }\n  return "
           "std::syntax::parse(std::syntax::literal(\"6\", "
           "std::syntax::location(input, 0u64, 1u64)));\n}\n";
  };
  const std::string main =
      "import \"library.gti\";\nstatic_assert(five!({1}) == 5);\n"
      "int main() { return 0; }\n";
  int failures = 0;
  const auto wrong =
      analyze(main, library(wrongBody, "wrong()"), FrontendPhase::Semantics);
  failures += check(!wrong.semanticValid && reports(wrong, reason),
                    "a macro ran a wrong body", wrong);
  const auto right = analyze(main, library(rightBody, "right()"));
  failures +=
      check(right.canGenerateCode(), "a right macro was refused", right);
  return failures;
}

// The decision rests on the verdicts and on the bodies that the program has. A
// body without a proof refuses it, also if the checker has no message for it.
GTI_UNIT_TEST(region_check_staged_acceptance) {
  int failures = 0;
  bool ran = false;
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    const RegionCheckReport whole = checkRegions(hir, mir, schemes);
    const auto expect = [&](const char *what, bool accepted, auto change) {
      RegionCheckReport report = whole;
      settleRegionBodies(hir, mir, schemes, report);
      change(report);
      const auto errors =
          StagedRegionCheckTestAccess::decide(schemes, report, hir, mir);
      const bool right =
          accepted ? errors.empty()
                   : errors.size() == 1 && !errors.front().message.empty();
      if (!right) {
        std::cerr << what << '\n';
        for (const Diagnostic &one : errors)
          std::cerr << "  " << one.code << ' ' << one.message << '\n';
        ++failures;
      }
    };
    ran = whole.bodies.size() > 1;
    if (!ran || mir.isStagedForNativeCheck())
      return;
    expect("an accepted program", true, [](auto &) {});
    expect("a refused body", false, [](auto &report) {
      report.bodies.back().verdict = RegionVerdict::Rejected;
    });
    expect("an unsupported body", false, [](auto &report) {
      report.bodies.back().verdict = RegionVerdict::Unsupported;
    });
    expect("an accepted body with an open question", false, [](auto &report) {
      report.bodies.back().unsupported["something"] = 1;
    });
    expect("an accepted body without its relations", false,
           [](auto &report) { report.bodies.back().row.determined = false; });
    expect("a body that the report lacks", false,
           [](auto &report) { report.bodies.pop_back(); });
    expect("a body that the report calls empty", false, [](auto &report) {
      report.settled.push_back(report.bodies.back().address);
      report.bodies.pop_back();
    });
  };
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-region-acceptance-" + std::to_string(std::random_device{}()));
  std::filesystem::create_directory(directory);
  std::ofstream(directory / "library.gti")
      << "export module library;\nint first(int& x) { return x; }\n"
         "int second(int& x) { return first(x); }\n";
  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto result =
      Frontend(options).analyze(directory / "library.gti", std::nullopt,
                                {standard / "prelude.gti"}, {}, {standard});
  std::filesystem::remove_all(directory);
  return failures + check(ran, "the program was not judged", result);
}

// The earlier checker accepts what these programs run. The programs it judged,
// their proofs and their results must not answer for the lifetime check, and
// the other way round. An editor keeps both kinds of analysis in one process.
GTI_UNIT_TEST_OWN_ENGINE(region_constants_from_no_store) {
  static std::map<std::string, std::string, std::less<>> proofs;
  static std::size_t reads = 0, writes = 0, hits = 0;
  static const MacroProofAccess host{
      [] { return true; },
      [](std::string_view key, std::string_view) {
        ++reads;
        const auto found = proofs.find(key);
        hits += found != proofs.end();
        return found == proofs.end() ? std::string{} : found->second;
      },
      [](std::string_view key, std::string_view, std::string_view bytes,
         MacroProofAccess::Reach) {
        ++writes;
        proofs.insert_or_assign(std::string(key), std::string(bytes));
      },
      [] { return MacroProofAccess::Reach::Shared; }};
  installProceduralExecutor(
      [](std::shared_ptr<const VerifiedMacroUnit> unit,
         MirProceduralRequest &request, size_t steps, size_t depth,
         std::uint64_t, bool *) {
        bool nativeLayout = false;
        return unit->evaluate(request, steps, depth, nativeLayout);
      },
      &host);

  const auto standard = std::filesystem::path(__FILE__)
                            .parent_path()
                            .parent_path()
                            .parent_path() /
                        "stdlib";
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("gti-region-stores-" + std::to_string(std::random_device{}()));
  std::filesystem::create_directory(directory);
  const auto macro = [](const std::string &body, const std::string &call) {
    return std::string("export module library;\nimport std.macro;\n"
                       "import std.syntax;\nimport std.vector;\n") +
           common + body +
           "export #macro(proc) std::syntax::expr pick(std::syntax::tokens t) "
           "{\n  if (" +
           call +
           " != 5) { return std::syntax::fail(std::syntax::location(t, 1u64, "
           "2u64), \"bad value\"); }\n"
           "  return std::syntax::parse(std::syntax::slice(t, 1u64, 2u64));\n"
           "}\n";
  };
  // What an editor keeps between analyses. Its own table of macro proofs is
  // tested with the real state in frontend_cache_tests.
  struct EditorState {
    std::shared_ptr<FrontendCache> cache = std::make_shared<FrontendCache>();
    std::shared_ptr<InstanceAnalysisCache> instances =
        std::make_shared<InstanceAnalysisCache>();
    std::shared_ptr<MirVerificationCache> facts =
        std::make_shared<MirVerificationCache>();
    std::shared_ptr<SemanticPreambleCache> preambles =
        std::make_shared<SemanticPreambleCache>();
    EditorState() {
      facts->setStagedMacroStore(std::make_shared<lsp::EditorMacroStore>());
    }
  };
  int failures = 0;
  // Without editor state the earlier check's proof has the very key that an
  // analysis without stores asks for.
  for (const bool editor : {false, true}) {
    const auto run = [&](EditorState &state, bool native) {
      FrontendOptions options;
      options.borrowCheck = {};
      options.borrowCheck.enforce = native;
      options.stopAfter = FrontendPhase::Semantics;
      if (editor) {
        options.cache = state.cache;
        options.instanceCache = state.instances;
        options.mirVerificationCache = state.facts;
        options.preambleCache = state.preambles;
      }
      reads = writes = hits = 0;
      return Frontend(options).analyze(directory / "main.gti", std::nullopt,
                                       {standard / "prelude.gti"}, {},
                                       {standard});
    };
    const auto expect = [&](bool ok, const char *what,
                            const FrontendResult &result) {
      if (!ok)
        std::cerr << (editor ? "editor: " : "plain: ") << reads << " reads, "
                  << writes << " writes, " << hits << " hits: ";
      failures += check(ok, what, result);
    };
    for (const bool constant : {false, true}) {
      const auto write = [&](const std::string &body, const std::string &call) {
        std::ofstream(directory / "library.gti") << macro(body, call);
        std::ofstream(directory / "main.gti")
            << (constant ? "import std.vector;" + std::string(common) + body +
                               "static_assert(" + call +
                               " == 5);\nint main() { return 0; }\n"
                         : "import \"library.gti\";\n"
                           "int main() { return pick!({7}) - 7; }\n");
      };
      // Filled by the earlier check, then read by the lifetime check.
      write(wrongBody, "wrong()");
      proofs.clear();
      EditorState filled;
      const auto off = run(filled, false);
      expect(off.semanticValid, "the earlier check refused it", off);
      expect(constant || writes != 0, "the store was not filled", off);
      const auto again = run(filled, false);
      expect(again.semanticValid && (constant || editor || hits != 0),
             "the store was not used", again);
      const auto on = run(filled, true);
      expect(!on.semanticValid && reports(on, reason) && !reads && !writes,
             "a stored program answered for the lifetime check", on);
      const auto after = run(filled, false);
      expect(after.semanticValid, "the lifetime check spoiled a store", after);

      // Filled by the lifetime check, which leaves nothing.
      proofs.clear();
      EditorState fresh;
      const auto first = run(fresh, true);
      expect(!first.semanticValid && reports(first, reason) && !reads &&
                 !writes,
             "the lifetime check accepted it", first);
      const auto second = run(fresh, false);
      expect(second.semanticValid && !hits,
             "the refusal answered for the earlier check", second);
      write(rightBody, "right()");
      proofs.clear();
      const auto right = run(fresh, true);
      expect(right.semanticValid && !reads && !writes && proofs.empty(),
             "the lifetime check filled a store", right);
      const auto last = run(fresh, false);
      expect(last.semanticValid && !hits,
             "the earlier check used what the other one accepted", last);
    }
  }
  std::filesystem::remove_all(directory);
  return failures;
}
