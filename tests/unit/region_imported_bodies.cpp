// An editor lowers the open file and what it reaches. The lifetime check can
// need more: code of an imported file that a call runs without naming it. Then
// the editor has to judge with all bodies, as a build does (RFC 0021).
#include "gti/frontend.h"
#include "unit_test.h"

#include <atomic>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>
#include <vector>

using namespace lang;

namespace {
struct Answer {
  bool valid = false;
  // Of the open file, as "LINE CODE".
  std::set<std::string> errors;
  std::size_t passes = 0;
  std::size_t left = 0;
  std::size_t functions = 0;
  bool cancelled = false;
  // Whether code can be made of it.
  bool proven = false;
};

struct Setup {
  bool editor = true;
  bool openImport = false;
  ProgressObserver *progress = nullptr;
  std::atomic<bool> *cancellation = nullptr;
  FrontendWorkMetrics *metrics = nullptr;
};

Answer analyze(const std::string &imported, const std::string &open,
               const Setup &setup = {}) {
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const auto root = std::filesystem::current_path() / "imported-bodies";
  const auto keeper = root / "keeper.gti", mainFile = root / "main.gti";
  const SourceOwnerDescriptor owner{.identity = "test",
                                    .name = "test",
                                    .packageRoot = root,
                                    .sourceRoot = root,
                                    .modules = {{"keeper", keeper}}};
  FrontendWorkMetrics own;
  FrontendWorkMetrics &work = setup.metrics ? *setup.metrics : own;
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  options.trustedBodies = TrustedBodyAnalysis::Reachable;
  options.stopAfter = FrontendPhase::Mir;
  options.workMetrics = &work;
  options.progress = setup.progress;
  options.cancellation = setup.cancellation;
  if (setup.editor) {
    options.lowerEntryUnitOnly = true;
    options.analyzeRecoveredProgram = true;
    options.analyzeRecoveredSourceGraph = true;
    options.lowerLibraryOnlyInstanceBodies = false;
    options.synthesizeTestEntry = false;
    options.requireEntryPoint = !setup.openImport;
  } else {
    options.lowerReachableOnly = true;
    options.lowerLibraryReachableOnly = true;
    options.lowerExecutableRootsOnly = true;
  }
  const auto &file = setup.openImport ? keeper : mainFile;
  std::unordered_map<std::string, std::string> others;
  if (!setup.openImport)
    others.emplace(keeper.string(), imported);
  const auto result = Frontend(options).analyze(
      file, setup.openImport ? imported : open, {library / "prelude.gti"},
      others, {library}, {owner});
  Answer answer{.valid = result.mirValid,
                .passes = work.importedBodyPasses,
                .left = result.leftToBuild,
                .functions = work.hirFunctionInstances,
                .cancelled = result.cancelled,
                .proven = result.canGenerateCode()};
  for (const Diagnostic &found : result.diagnostics)
    if (found.severity == DiagnosticSeverity::Error &&
        found.primary.source == file.string())
      answer.errors.insert(std::to_string(found.primary.line) + " " +
                           found.code);
  return answer;
}

std::string shown(const Answer &answer) {
  std::string text = answer.valid ? "valid" : "invalid";
  for (const auto &error : answer.errors)
    text += ", " + error;
  return text + ", " + std::to_string(answer.passes) + " passes, " +
         std::to_string(answer.left) + " left" +
         (answer.proven ? ", proven" : "");
}

struct Row {
  const char *name;
  std::string imported;
  std::string open;
  // Nothing in a valid program.
  const char *error = nullptr;
  const char *second = nullptr;
};

const std::string keeper = R"(export module keeper;
import std.functional;
import std.memory;
import std.utility;
export mut int state = 1;
)";
const std::string opened = R"(import keeper;
import std.functional;
import std.memory;
import std.utility;
)";
const std::string step = keeper + R"(
export class Step { public: Step() {} virtual void go() {} };
)";
const std::string runStep = opened + R"(
int run(Step& s) { int& r = state; s.go(); return r; }
int main() { return 0; }
)";
const std::string runPointer = opened + R"(
int run(std::function_ptr<void(int)> f) { int& r = state; f(1); return r; }
int main() { return 0; }
)";
const std::string runFunction = opened + R"(
int run(std::function<void(int)>& f) { int& r = state; f(1); return r; }
int main() { return 0; }
)";
const std::string base = keeper + R"(
export interface Base { int id(); };
)";
const std::string dropBase = opened + R"(
int drop(std::unique_ptr<Base> value) {
  int& seen = state;
  { std::unique_ptr<Base> v = std::move(value); }
  return seen;
}
int main() { return 0; }
)";
// `Indirect` can write a callable through its pointer, so a `Simple` that has
// one behind `slot` takes only callables for any lifetime.
const std::string calls = R"(export module keeper;
import std.functional;
import std.memory;
export class V<lifetime a> { public: int&<a> n; V(int&<a> n) : n(n) {} };
export interface Call<A> { int call(A x); };
export class Simple<R(A)> {
public:
  std::unique_ptr<Call<A>> slot;
  Simple() {}
};
export class Indirect<A> : public Call<A> {
  mut std::function_ptr<int(A)>* at = nullptr;
public:
  Indirect() {}
  int call(A x) override { return 1; }
};
export class Direct<A> : public Call<A> {
public:
  Direct() {}
  int call(A x) override { return 1; }
};
)";
const std::string narrows = R"(import keeper;
int apply<T>(Simple<int(T)>& s, T x) { return 1; }
int narrow<lifetime a>(Simple<int(V<_>)>& s, V<a> x) { return apply(s, x); }
int main() {
  int here = 3;
  Simple<int(V<_>)> value{};
  return narrow(value, V<_>(here)) - 1;
}
)";

const std::vector<Row> &rows() {
  static const std::vector<Row> all{
      {"an override that nobody makes",
       step + "export class Up : public Step { public: Up() : Step() {} "
              "void go() override { state = 5; } };",
       runStep, "6 GTI-S2045"},
      {"an override that changes nothing",
       step + "export class Up : public Step { public: Up() : Step() {} "
              "void go() override { int n = 5; } };",
       runStep},
      {"a function given to a pointer",
       keeper + "export void bump(int n) { state = state + n; }\n"
                "export std::function_ptr<void(int)> pick() { "
                "std::function_ptr<void(int)> c{bump}; return c; }",
       runPointer, "6 GTI-S2045"},
      {"a function that changes nothing given to a pointer",
       keeper + "export void bump(int n) { int m = n; }\n"
                "export std::function_ptr<void(int)> pick() { "
                "std::function_ptr<void(int)> c{bump}; return c; }",
       runPointer},
      {"a destructor behind an owner",
       base + "export class Loud : public Base { public: Loud() {} "
              "~Loud() { state = state + 1; } int id() override { return 2; } "
              "};",
       dropBase, "8 GTI-S2045"},
      {"a destructor that changes nothing",
       base + "export class Loud : public Base { public: Loud() {} "
              "~Loud() { int n = 1; } int id() override { return 2; } };",
       dropBase},
      {"a closure in a function object",
       keeper + "export std::function<void(int)> pick() { return "
                "std::function<void(int)>([](int n) -> void { state = state + "
                "n; }); }",
       runFunction, "6 GTI-S2045"},
      {"a closure that changes nothing",
       keeper + "export std::function<void(int)> pick() { return "
                "std::function<void(int)>([](int n) -> void { int m = n; }); }",
       runFunction},
      {"a function in a function object",
       keeper + "export void bump(int n) { state = state + n; }\n"
                "export std::function<void(int)> pick() { return "
                "std::function<void(int)>(bump); }",
       runFunction, "6 GTI-S2045"},
      {"a function that changes nothing in a function object",
       keeper + "export void bump(int n) { int m = n; }\n"
                "export std::function<void(int)> pick() { return "
                "std::function<void(int)>(bump); }",
       runFunction},
      {"a closure given to a pointer",
       keeper + "export std::function_ptr<void(int)> pick() { "
                "std::function_ptr<void(int)> c{[](int n) -> void { state = "
                "state + n; }}; return c; }",
       runPointer, "6 GTI-S2045"},
      {"a closure that changes nothing given to a pointer",
       keeper + "export std::function_ptr<void(int)> pick() { "
                "std::function_ptr<void(int)> c{[](int n) -> void { int m = n; "
                "}}; return c; }",
       runPointer},
      {"a class that can write a callable",
       calls + "export void other() { Indirect<V<_>> i{}; }", narrows,
       "3 GTI-S2127", "4 GTI-S2145"},
      {"a class that cannot write a callable",
       calls + "export void other() { Direct<V<_>> i{}; }", narrows},
  };
  return all;
}
} // namespace

// The open file can ask for three things: what a call changes that names no
// body, what an override needs of whoever calls it through its base, and which
// classes derive from one. No program was found that shows the second one
// alone: another rule refused each attempt first. The editor asks anyway at
// each virtual call that such an override could affect.
GTI_UNIT_TEST(region_imported_bodies_decide) {
  int failures = 0;
  for (const Row &row : rows()) {
    const Answer build = analyze(row.imported, row.open, {.editor = false});
    const Answer editor = analyze(row.imported, row.open);
    std::set<std::string> expected;
    if (row.error)
      expected.insert(row.error);
    if (row.second)
      expected.insert(row.second);
    if (build.valid == !row.error && build.errors == expected &&
        editor.valid == build.valid && editor.errors == build.errors &&
        editor.passes != 0 && editor.left == 0)
      continue;
    ++failures;
    std::cerr << row.name << ": build " << shown(build) << "; editor "
              << shown(editor) << '\n';
  }
  return failures;
}

// Counted, since a time says little: a file that asks nothing about code it
// does not see costs what it did before.
GTI_UNIT_TEST(region_imported_bodies_are_left_alone) {
  const std::string imported = step + R"(
export class Up : public Step { public: Up() : Step() {} void go() override { state = 5; } };
export int unused() { return 1; }
export int alsoUnused() { return unused(); }
)";
  int failures = 0;
  const auto expect = [&](const char *name, const Answer &answer,
                          std::size_t passes) {
    if (answer.valid && answer.errors.empty() && answer.passes == passes &&
        answer.left == 0)
      return;
    ++failures;
    std::cerr << name << ": " << shown(answer) << '\n';
  };
  const Answer plain =
      analyze(imported, opened + "int main() { return state - 1; }\n");
  expect("no call through a base", plain, 0);
  // The same question, but nothing borrowed that the answer could end.
  const Answer harmless = analyze(
      imported,
      opened +
          "int run(std::function_ptr<void(int)> f) { f(1); return state; }\n"
          "int main() { return 0; }\n");
  expect("a call that ends nothing", harmless, 0);
  // An override can need something of whoever calls it through its base. No
  // program shows that alone, but the editor has to ask.
  const Answer dispatched =
      analyze(imported, opened + "int run(Step& s) { s.go(); return state; }\n"
                                 "int main() { return 0; }\n");
  expect("a virtual call", dispatched, 1);
  return failures;
}

// Without the other bodies the editor does not know. It must not accept, and
// must not blame the open file either.
GTI_UNIT_TEST(region_imported_bodies_that_cannot_be_judged) {
  int failures = 0;
  const auto undecided = [&](const char *name, const Answer &answer) {
    if (answer.left != 0 && answer.errors.empty())
      return;
    ++failures;
    std::cerr << name << ": " << shown(answer) << '\n';
  };
  const std::string up =
      "export class Up : public Step { public: Up() : Step() {} "
      "void go() override { int n = 5; } };\n";
  undecided("an open file that others import",
            analyze(keeper + "export class Step { public: Step() {} virtual "
                             "void go() {} };\n"
                             "export int run(Step& s) { int& r = state; "
                             "s.go(); return r; }\n",
                    "", {.openImport = true}));

  // A program with an error elsewhere is not accepted, whatever the open file
  // asks.
  const auto refused = [&](const char *name, const Answer &answer) {
    if (!answer.valid || answer.left != 0)
      return;
    ++failures;
    std::cerr << name << ": " << shown(answer) << '\n';
  };
  refused("an import with a wrong type",
          analyze(step + up + "export int wrong() { return \"text\"; }\n",
                  runStep));
  refused("an import with a wrong borrow",
          analyze(step + up +
                      "export int wrong(Step& s) { int& r = state; state = 2; "
                      "return r; }\n",
                  runStep));
  refused("an import that is not found",
          analyze("import nowhere;\n" + step + up, runStep));
  refused("an import that ends too early",
          analyze(step + up + "export int wrong() {\n", runStep));

  // Cancel at the start of each later lowering in turn.
  struct Stop final : ProgressObserver {
    std::atomic<bool> cancelled = false;
    ProgressPhase phase;
    std::size_t after;
    std::size_t seen = 0;
    Stop(ProgressPhase phase, std::size_t after) : phase(phase), after(after) {}
    void onProgress(const ProgressEvent &event) noexcept override {
      if (event.kind == ProgressKind::Begin && event.phase == phase &&
          ++seen > after)
        cancelled = true;
    }
  };
  for (const auto phase :
       {ProgressPhase::HirLowering, ProgressPhase::MirLowering}) {
    Stop stop(phase, 1);
    const Answer answer =
        analyze(step + up, runStep,
                {.progress = &stop, .cancellation = &stop.cancelled});
    if (stop.cancelled && answer.cancelled && answer.left != 0 &&
        answer.errors.empty())
      continue;
    ++failures;
    std::cerr << "cancelled in phase " << int(phase) << " (seen " << stop.seen
              << "): " << shown(answer) << '\n';
  }
  return failures;
}

// All that `main` reaches is lowered from the imports too. So the editor's
// analysis proves the program, unless code that it does not see can decide
// what a call runs. The bodies that answered the question are not in the
// program that is proven.
GTI_UNIT_TEST(region_imported_bodies_and_the_proof) {
  int failures = 0;
  const auto expect = [&](const char *name, const Answer &answer, bool proven) {
    if (answer.valid && answer.errors.empty() && answer.proven == proven)
      return;
    ++failures;
    std::cerr << name << ": " << shown(answer) << '\n';
  };
  const std::string up =
      "export class Up : public Step { public: Up() : Step() {} "
      "void go() override { int n = 5; } };\n";
  expect("an import that decides nothing",
         analyze(step + up + "export int one() { return state; }\n",
                 opened + "int main() { return one() - 1; }\n"),
         true);
  expect("a call that an import can answer", analyze(step + up, runStep),
         false);
  expect("the same with all bodies",
         analyze(step + up, runStep, {.editor = false}), true);
  expect("a module that others import",
         analyze(keeper + "export int one() { return state; }\n", "",
                 {.openImport = true}),
         false);
  return failures;
}
