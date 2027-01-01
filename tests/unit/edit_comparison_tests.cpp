// The edit comparison's canonical MIR text forgives only program-wide
// numbering. One changed operand, callee or block edge must still differ.
#include "../../src/driver/edit_comparison.h"
#include "gti/frontend.h"
#include "gti/mir_printer.h"
#include "unit_test.h"

#include <filesystem>
#include <iostream>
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
