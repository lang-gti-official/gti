// The edit comparison's canonical MIR text forgives only program-wide
// numbering. One changed operand, callee or block edge must still differ.
#include "../../src/driver/edit_comparison.h"
#include "../../src/driver/redone_functions.h"
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "unit_test.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <set>
#include <string>

namespace {
using namespace lang;

struct Analysed {
  FrontendResult result;
  PersistentInstanceIdentities ids;
};

Analysed analyse(const std::string &text) {
  const auto path = std::filesystem::current_path() / "edit_comparison.gti";
  Analysed analysed{Frontend().analyze(path, text), {}};
  analysed.ids = persistentInstanceIdentities(analysed.result.semantics,
                                              analysed.result.hir);
  return analysed;
}

HirFunctionInstanceId function(const Analysed &analysed,
                               const std::string &name) {
  for (const auto &f : analysed.result.hir.functionInstances())
    if (const auto *info =
            analysed.result.semantics.findFunction(f.declaration);
        info && info->qualifiedName == name)
      return f.id;
  return 0;
}

std::string canonical(const Analysed &analysed, const MirBody &body) {
  return driver::detail::canonicalMirText(MirPrinter().print(body),
                                          analysed.ids);
}

void expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << message << "\n";
    std::exit(1);
  }
}
} // namespace

GTI_UNIT_TEST(edit_comparison_canonical_mir) {
  const std::string text =
      "int g(int x) { return x + 1; }\n"
      "int h(int x) { return x + 2; }\n"
      "int f(int x, int y) { if (x > 0) { return g(x); } return h(y) + 3; }\n"
      "int main() { return f(1, 2); }\n";
  // Renumbering between an edited and a whole program is covered by the
  // GTI_EDIT_COMPARE project tests; here two analyses must agree.
  const auto first = analyse(text);
  const auto second = analyse(text);
  if (!first.result.canGenerateCode() || !second.result.canGenerateCode()) {
    std::cerr << "the program does not compile\n";
    return 1;
  }
  const auto *original = findMirBody(
      first.result.mir, {MirBodyKind::Function, function(first, "f")});
  const auto *again = findMirBody(
      second.result.mir, {MirBodyKind::Function, function(second, "f")});
  if (!original || !again) {
    std::cerr << "f has no body\n";
    return 1;
  }
  const auto expected = canonical(first, *original);
  if (canonical(second, *again) != expected) {
    std::cerr << "two analyses of one program differ\n";
    return 1;
  }
  const auto g = function(first, "g");
  const auto h = function(first, "h");
  bool operand = false, callee = false, edge = false;
  {
    auto changed = *original;
    for (auto &block : changed.blocks)
      for (auto &inst : block.instructions)
        if (!operand && inst.functionTarget == g && !inst.operands.empty()) {
          ++inst.operands.front().value;
          operand = true;
        }
    if (!operand || canonical(first, changed) == expected) {
      std::cerr << "a changed operand was not caught\n";
      return 1;
    }
  }
  {
    auto changed = *original;
    for (auto &block : changed.blocks)
      for (auto &inst : block.instructions)
        if (!callee && inst.functionTarget == g) {
          inst.functionTarget = h;
          callee = true;
        }
    if (!callee || canonical(first, changed) == expected) {
      std::cerr << "a changed callee was not caught\n";
      return 1;
    }
  }
  {
    auto changed = *original;
    for (auto &block : changed.blocks)
      if (!edge && block.terminator.target && block.terminator.elseTarget &&
          block.terminator.target != block.terminator.elseTarget) {
        std::swap(block.terminator.target, block.terminator.elseTarget);
        edge = true;
      }
    if (!edge || canonical(first, changed) == expected) {
      std::cerr << "a changed block edge was not caught\n";
      return 1;
    }
  }
  {
    using driver::detail::canonicalMirText;
    PersistentInstanceIdentities part, whole;
    part.functions = {"first"};
    whole.functions = {"second", "first"};
    const auto item = [](int id) {
      return "type(28;class=0;enum=0;parameter=0;native-c=0;function=" +
             std::to_string(id) + ";lambda=0)";
    };
    // The same declaration may index an unrelated row or no row at all.
    // Conversely, different declarations must not collapse to the same row.
    if (canonicalMirText(item(1), part) != canonicalMirText(item(1), whole) ||
        canonicalMirText(item(2), part) != canonicalMirText(item(2), whole) ||
        canonicalMirText(item(1), part) == canonicalMirText(item(2), whole) ||
        canonicalMirText("signature(parameters=[];function=1)", part) !=
            canonicalMirText("signature(parameters=[];function=2)", whole) ||
        canonicalMirText("call function=1", part) ==
            canonicalMirText("call function=1", whole)) {
      std::cerr << "function declaration confused with an instance\n";
      return 1;
    }
    const std::string cleanup = "step(polymorphic-cleanup=0;field=17;base=-)";
    if (canonicalMirText("binding=17 " + cleanup, part) !=
            canonicalMirText("binding=42 " + cleanup, whole) ||
        canonicalMirText(cleanup, part) ==
            canonicalMirText("step(polymorphic-cleanup=0;field=18;base=-)",
                             whole)) {
      std::cerr << "cleanup field confused with a local binding\n";
      return 1;
    }
    part.classes = {"Base", "Other"};
    whole.classes = {"Other", "Base"};
    // A base class is an instance, which each program numbers.
    const std::string drop = "(field=0;base=1;capture=-) unique-base=1 "
                             "projection(6;field=0;selection=1)";
    const std::string moved = "(field=0;base=2;capture=-) unique-base=2 "
                              "projection(6;field=0;selection=2)";
    // So is the value that an index selects, but a variant is itself.
    const std::string index = "projection(1;field=0;selection=";
    const std::string field = "projection(0;field=0;selection=";
    if (canonicalMirText(drop, part) != canonicalMirText(moved, whole) ||
        canonicalMirText(drop, part) == canonicalMirText(drop, whole) ||
        canonicalMirText(index + "24)", part) !=
            canonicalMirText(index + "25)", part) ||
        canonicalMirText(index + "24)" + index + "24)", part) ==
            canonicalMirText(index + "24)" + index + "25)", part) ||
        canonicalMirText(field + "1)", part) ==
            canonicalMirText(field + "2)", part)) {
      std::cerr << "a class, an index or a variant was not compared\n";
      return 1;
    }
  }
  return 0;
}

// An edit is checked in rounds. A reason that says what something does changed
// is given in the round that saw it, and has to be true in the last one.
GTI_UNIT_TEST(redone_reason_holds_in_last_round) {
  using driver::detail::RedoneCause;
  const std::set<std::string> changed{"function b", "view d"};
  RedoneCause passing{.reason = "what 'a' does changed",
                      .facts = {"function a"}};
  RedoneCause lasting{.reason = "what 'b' does changed",
                      .facts = {"function b"}};
  RedoneCause either{.reason =
                         "what an implementation of an interface does changed",
                     .facts = {"view c", "view d"}};
  RedoneCause own{.reason = "its own code changed"};
  driver::detail::RedoneFunctions found;
  for (auto *cause : {&passing, &lasting, &either, &own}) {
    cause->confirm(changed);
    found.rows.push_back({.kind = "function",
                          .reason = cause->reason,
                          .accepted = cause->accepted});
  }
  expect(!passing.accepted && lasting.accepted && either.accepted &&
             own.accepted,
         "a reason was kept that the last round does not bear out");
  expect(found.unaccepted() == 1 &&
             found.summary().find("1 redone needlessly: 1 (what 'a' does "
                                  "changed, but only until") !=
                 std::string::npos,
         "a function redone for a change that did not last is not counted");
  // Without any difference in the last round, none of them holds.
  lasting.confirm({});
  either.confirm({});
  expect(!lasting.accepted && !either.accepted,
         "a reason outlived the facts that it names");
  return 0;
}

// The comparison forgives a kept body that is worse than in a whole build only
// if an implementation is gone, and only where that one can be the cause.
GTI_UNIT_TEST(edit_comparison_assumed_views) {
  using driver::detail::assumedViews;
  using Views = std::set<std::string>;
  const ImplementationFacts free{true, true, {}, {}};
  const ImplementationFacts borrows{false, true, {}, {}};
  const ImplementationFacts holdsInner{true, true, {"Inner"}, {}};
  const ImplementationFacts holdsSlot{true, true, {"Slot"}, {}};
  const ApplicationInventory whole{.implementations = {
                                       {"Inner", {{"Pure", free}}},
                                       {"Slot", {{"Plain", holdsInner}}},
                                       {"Plain", {{"Plain", holdsInner}}},
                                       {"Other", {{"Other", free}}},
                                       {"Outer", {{"Cover", holdsSlot}}},
                                       {"Far", {{"Far", free}}},
                                   }};
  // Nothing is gone: no stricter fact is forgiven, on the path or off it.
  auto recorded = whole;
  for (auto &[view, rows] : recorded.implementations)
    for (auto &[type, facts] : rows)
      facts.borrowFree = false;
  auto views = assumedViews(recorded, whole);
  expect(views.gone.empty() && views.behind.empty(),
         "a stricter fact is forgiven though no implementation is gone");

  // One is gone. What holds it through a view is forgiven, a step further too,
  // and nothing else.
  recorded.implementations.at("Inner").emplace("Borrowing", borrows);
  views = assumedViews(recorded, whole);
  expect(views.gone == Views{"Inner"} &&
             views.behind == Views{"Slot", "Plain", "Outer"},
         "the views behind one that lost an implementation are not these");

  // Other implements Slot like Plain, which makes the users of Slot worse, but
  // not those of Other.
  auto shared = whole;
  shared.implementations.at("Slot").emplace("Other", free);
  recorded.implementations.at("Slot").emplace("Other", borrows);
  views = assumedViews(recorded, shared);
  expect(views.behind.contains("Slot") && !views.behind.contains("Other") &&
             !views.gone.contains("Other"),
         "a view is forgiven for sharing an interface with one that is");

  // One that is no worse than it was has nothing to forgive.
  auto same = whole;
  same.implementations.at("Inner").emplace("Borrowing", borrows);
  views = assumedViews(same, whole);
  expect(views.gone == Views{"Inner"} && views.behind.empty(),
         "a view is forgiven without a worse fact");
  return 0;
}
