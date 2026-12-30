// Exact accessor child retention survives replacement and parent retirement.
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <iostream>
GTI_UNIT_TEST(mir_accessor_replacement_lifetime) {
  gti_unit::useEarlierBorrowCheck(
      "loan records, which the native check does not read");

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
  const auto before = common + R"gti(
  s.kept[0u64] = texts.as_span();
  return int(kept.size());
}
)gti";
  const auto after = common + R"gti(
  int n = int(kept.size());
  s.kept[0u64] = texts.as_span();
  return n;
}
)gti";
  for (const auto name : {"accessor_before", "accessor_after"}) {
    bool visited = false;
    FrontendOptions options;
    if (std::string(name) == "accessor_before")
      options.overlook = [](const Diagnostic &d) {
        return d.code == "GTI-S2017";
      };
    options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &,
                             const MirProgram &mir) {
      visited = true;
      auto v = gti_test::verifyMir(mir);
      std::cout << name << " original errors=" << v.errors.size() << '\n';
      for (const auto &e : v.errors)
        std::cout << "kind=" << int(e.borrow.kind) << " " << e.message << '\n';
      if (std::string(name) == "accessor_before") {
        int conflicts = 0;
        for (const auto &e : v.errors) {
          if (e.borrow.kind == MirBorrowRejectionKind::Conflict &&
              e.message.starts_with(
                  "write of a place conflicts with active read-only loan ") &&
              e.message.ends_with(" in a receiver"))
            ++conflicts;
          else if (e.borrow.kind != MirBorrowRejectionKind::None ||
                   e.message != "MIR program is marked invalid")
            ++failures;
        }
        if (conflicts != 1)
          ++failures;
      } else if (!v.valid())
        ++failures;
      if (std::string(name) != "accessor_after")
        return;
      auto copy = mir;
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
      auto m = gti_test::verifyMir(copy);
      std::cout << "parent end after child: changed=" << changed
                << " errors=" << m.errors.size() << '\n';
      for (const auto &e : m.errors)
        std::cout << "kind=" << int(e.borrow.kind) << " " << e.message << '\n';
      if (!changed || m.errors.size() != 1 ||
          m.errors.front().message.find("is ended before its child reborrow") ==
              std::string::npos)
        ++failures;
    };
    auto result = Frontend(options).analyze(
        std::string(name) + ".gti",
        std::string(name) == "accessor_before" ? before : after,
        {lib / "prelude.gti"}, {}, {lib});
    if (!visited) {
      std::cout << "inspection missing\n";
      ++failures;
    }
  }
  return failures;
}
