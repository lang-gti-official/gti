// Exact accessor child retention survives replacement and parent retirement.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <iostream>
GTI_UNIT_TEST(mir_accessor_replacement_lifetime) {
  using namespace lang;
  int failures = 0;
  const auto lib = std::filesystem::path(__FILE__)
                       .parent_path()
                       .parent_path()
                       .parent_path() /
                   "stdlib";
  const std::string common = R"gti(
// #1456: The list is a local declared before the object.
import std.span;
import std.string;
import std.string_view;
import std.vector;
using Texts = std::vector<std::string_view>;
class Spans<lifetime a> { public: mut std::vector<std::span<std::string_view, a>> kept{}; Spans() {}
  void keep(std::span<std::string_view, a> texts) mut { this.kept.push_back(texts); } };
Texts texts_of(std::string_view text) { mut Texts made{}; made.push_back(text); return made; }
int main() {
  std::string owner{"a text that is long enough to need the heap"};
  Texts texts = texts_of(owner.view());
  mut Spans<_> s{};
  s.keep(texts.as_span());
  std::string_view& kept = s.kept[0u64][0u64];
)gti";
  // The text belongs to `texts`, not to the span that `s` keeps.
  const auto before = common + R"gti(
  s.kept[0u64] = texts.as_span();
  return int(kept.size());
}
)gti";
  auto changedOwner = common + R"gti(
  texts.push_back(owner.view());
  return int(kept.size());
}
)gti";
  changedOwner.insert(changedOwner.find("Texts texts = "), "mut ");
  const auto after = common + R"gti(
  int n = int(kept.size());
  s.kept[0u64] = texts.as_span();
  return n;
}
)gti";
  const auto analyze = [&](const char *name, const std::string &source) {
    return Frontend().analyze(name, source, {lib / "prelude.gti"}, {}, {lib});
  };
  if (!analyze("accessor_before.gti", before).canGenerateCode()) {
    std::cerr << "the span may be replaced while the text is still used\n";
    ++failures;
  }
  const auto refused = analyze("accessor_owner.gti", changedOwner);
  if (refused.canGenerateCode() ||
      std::ranges::none_of(refused.diagnostics, [](const Diagnostic &one) {
        return one.code == "GTI-S2017";
      })) {
    std::cerr << "the list changes while one of its texts is still used\n";
    ++failures;
  }
  const auto accepted = analyze("accessor_after.gti", after);
  if (!accepted.canGenerateCode()) {
    std::cerr << "the element may be replaced after the last use\n";
    return failures + 1;
  }
  // The parent ends right after the call that borrows from it.
  auto copy = accepted.mir;
  bool changed = false;
  for (auto &fn : copy.functionInstances())
    for (auto &block : const_cast<MirBody &>(fn.body).blocks) {
      if (changed)
        continue;
      for (size_t i = 0; i < block.instructions.size(); ++i) {
        auto &call = block.instructions[i];
        if (call.kind != MirInstructionKind::Call || !call.loan ||
            !call.receiver || call.borrowFields.size() != 1 ||
            call.borrowFields[0].sourceFields.size() != 2)
          continue;
        const auto *child = fn.body.findLoan(*call.loan);
        const auto *place = fn.body.findPlace(call.receiver->place);
        if (!child || !place || place->root != MirPlaceRootKind::Loan ||
            child->parent != place->loan)
          continue;
        MirInstructionId id = 1;
        for (const auto &b : fn.body.blocks)
          for (const auto &c : b.instructions)
            id = std::max(id, c.id + 1);
        if (block.terminator.kind == MirTerminatorKind::Invoke) {
          auto *next = const_cast<MirBlock *>(
              fn.body.findBlock(block.terminator.target));
          if (!next)
            continue;
          next->instructions.insert(next->instructions.begin(),
                                    {.id = id,
                                     .kind = MirInstructionKind::EndBorrow,
                                     .loan = child->parent});
        } else
          block.instructions.insert(block.instructions.begin() + i + 1,
                                    {.id = id,
                                     .kind = MirInstructionKind::EndBorrow,
                                     .loan = child->parent});
        changed = true;
        break;
      }
    }
  // Only the identical code shows that this is harmless: the lifetime check
  // finds the last use itself.
  if (!changed ||
      !gti_test::refusedOrWithoutEffect(accepted, copy, "parent's end")) {
    std::cerr << "the parent's end has an effect\n";
    ++failures;
  }
  return failures;
}
