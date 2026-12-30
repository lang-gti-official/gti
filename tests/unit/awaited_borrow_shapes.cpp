// Where the earlier checker cannot follow what an awaited result borrows, the
// refusal says which of three things stopped it. No source program is known
// that gets there, so the MIR of a valid one loses what the checker follows.
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace lang;

struct Await {
  MirBody *body = nullptr;
  MirInstruction *take = nullptr;
  MirInstruction *move = nullptr;
  MirInstruction *start = nullptr;
};

Await awaitIn(MirProgram &mir) {
  Await found;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir)) {
    auto *const body = const_cast<MirBody *>(findMirBody(mir, address));
    const auto defines = [&](MirValueId value) -> MirInstruction * {
      for (MirBlock &block : body->blocks)
        for (MirInstruction &one : block.instructions)
          if (one.result == value)
            return &one;
      return nullptr;
    };
    for (MirBlock &block : body->blocks)
      for (MirInstruction &one : block.instructions)
        if (one.intrinsic == IntrinsicKind::AsyncTaskTake &&
            one.operands.size() == 1) {
          MirInstruction *const move = defines(one.operands.front().value);
          const MirPlace *const task =
              move && move->operands.size() == 1
                  ? body->findPlace(move->operands.front().place)
                  : nullptr;
          MirInstruction *const start =
              task && task->root == MirPlaceRootKind::Value
                  ? defines(task->value)
                  : nullptr;
          if (start)
            found = {body, &one, move, start};
        }
  }
  return found;
}
} // namespace

GTI_UNIT_TEST(awaited_borrow_shapes) {
  gti_unit::useEarlierBorrowCheck("the earlier checker's loans");
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  // Without the call, the flow of carriers does not know what the task holds,
  // and the checker looks at the call itself.
  const auto forget = [](Await &one) { one.start->tombstone = true; };
  struct Case {
    const char *name, *lender, *await;
    std::function<void(Await &)> edit;
    std::optional<MirAwaitedBorrow> reason;
  };
  const std::vector<Case> cases{
      {"a number", "int n = 1;", "get(n)", [](Await &) {}, std::nullopt},
      {"a number's owner is seen at the call", "int n = 1;", "get(n)", forget,
       std::nullopt},
      {"no call", "int n = 1;", "get(n)",
       [](Await &one) { one.move->operands.front().place = 0; },
       MirAwaitedBorrow::Task},
      {"an object with a borrow", "int n = 1; Holds<_> h{n};", "through(h)",
       forget, MirAwaitedBorrow::Object},
      {"an object with text", "Text t{\"abc\"};", "number(t)", forget,
       MirAwaitedBorrow::Text},
  };
  int failures = 0;
  for (const Case &one : cases) {
    const FrontendResult built = Frontend().analyze(
        std::filesystem::current_path() / "awaits.gti",
        std::string(R"(import std.async;
import std.string_view;
struct Holds<lifetime a> { int&<a> n; Holds(int&<a> n) : n(n) {} };
struct Text {
  std::string_view<static> t;
  int n;
  Text(std::string_view<static> t) : t(t), n(1) {}
};
async int&<a> get<lifetime a>(int&<a> n) { return n; }
async int&<a> through<lifetime a, lifetime b>(Holds<a>&<b> h) { return h.n; }
async int& number(Text& t) { return t.n; }
async int all() { )") +
            one.lender + " auto r = await " + one.await +
            "; return 0; }\n"
            "int main() { return std::async::run(all()); }\n",
        {root / "prelude.gti"}, {}, {root});
    MirProgram mir = built.mir;
    Await found = awaitIn(mir);
    if (!built.canGenerateCode() || !found.start) {
      std::cerr << one.name << ": the valid program has no such await\n";
      for (const Diagnostic &error : built.diagnostics)
        std::cerr << "  " << error.message << '\n';
      ++failures;
      continue;
    }
    one.edit(found);
    std::vector<MirAwaitedBorrow> reasons;
    for (const MirVerificationError &error : verifyMirProgram(mir).errors)
      if (error.borrow.kind == MirBorrowRejectionKind::AwaitedBorrow)
        reasons.push_back(error.borrow.awaited);
    if (reasons != (one.reason ? std::vector{*one.reason}
                               : std::vector<MirAwaitedBorrow>{})) {
      std::cerr << one.name << ": another reason or none\n";
      for (const MirVerificationError &error : verifyMirProgram(mir).errors)
        std::cerr << "  " << error.message << '\n';
      ++failures;
    }
  }
  return failures != 0;
}
