// Materialized owning receiver storage survives borrowed-result formation.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <iostream>
GTI_UNIT_TEST(mir_temporary_receiver_storage) {
  using namespace lang;
  const auto lib = std::filesystem::path(__FILE__)
                       .parent_path()
                       .parent_path()
                       .parent_path() /
                   "stdlib";
  int failures = 0;
  const auto require = [&](bool ok, const char *message) {
    if (!ok) {
      ++failures;
      std::cerr << message << '\n';
    }
  };
  const auto analyze = [&](const char *source) {
    return Frontend().analyze("temporary-receiver.gti", source,
                              {lib / "prelude.gti"}, {}, {lib});
  };
  const auto negative = analyze(
      R"gti(// #1456: An object with a written lifetime keeps a span of a temporary list.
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
  mut Spans<_> s{};
  s.keep(texts_of(owner.view()).as_span());
  return int(s.kept[0u64][0u64].size()) - 43;
}
)gti");
  const auto negativeFunction =
      analyze(R"gti(// #1456: A function does the same.
import std.span;
import std.string;
import std.string_view;
import std.vector;
using Texts = std::vector<std::string_view>;
class Spans<lifetime a> { public: mut std::vector<std::span<std::string_view, a>> kept{}; Spans() {}
};
void keep_in<lifetime a>(mut Spans<a>& spans, std::span<std::string_view, a> texts) { spans.kept.push_back(texts); }
Texts texts_of(std::string_view text) { mut Texts made{}; made.push_back(text); return made; }
int main() {
  std::string owner{"a text that is long enough to need the heap"};
  mut Spans<_> s{};
  keep_in(s, texts_of(owner.view()).as_span());
  return int(s.kept[0u64][0u64].size()) - 43;
}
)gti");
  const auto positive = analyze(
      R"gti(// #1456: An object with a written lifetime keeps a span of a temporary list.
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
  return int(texts_of(owner.view()).as_span().size());
}
)gti");
  const auto named =
      analyze(R"gti(// #1456: The list is a local declared before the object.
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
  return int(s.kept[0u64][0u64].size()) - 43;
}
)gti");
  const auto namedFunction =
      analyze(R"gti(// #1456: The list is a local declared before the object.
import std.span;
import std.string;
import std.string_view;
import std.vector;
using Texts = std::vector<std::string_view>;
class Spans<lifetime a> { public: mut std::vector<std::span<std::string_view, a>> kept{}; Spans() {}
};
void keep_in<lifetime a>(mut Spans<a>& spans, std::span<std::string_view, a> texts) { spans.kept.push_back(texts); }
Texts texts_of(std::string_view text) { mut Texts made{}; made.push_back(text); return made; }
int main() {
  std::string owner{"a text that is long enough to need the heap"};
  Texts texts = texts_of(owner.view());
  mut Spans<_> s{};
  keep_in(s, texts.as_span());
  return int(s.kept[0u64][0u64].size()) - 43;
}
)gti");
  for (const auto *result : {&negative, &negativeFunction}) {
    require(!result->canGenerateCode(), "temporary retention must reject");
    require(std::any_of(result->diagnostics.begin(), result->diagnostics.end(),
                        [](const auto &d) {
                          return d.code == "GTI-S2045" &&
                                 d.message ==
                                     "Borrowed value is derived from temporary "
                                     "storage that is destroyed while the "
                                     "borrow may still be live.";
                        }),
            "missing temporary lifetime diagnostic");
    require(std::none_of(result->diagnostics.begin(), result->diagnostics.end(),
                         [](const auto &d) { return d.code == "GTI-B0001"; }),
            "temporary retention produced an internal error");
  }
  for (const auto *result : {&positive, &named, &namedFunction})
    require(result->canGenerateCode() &&
                lang::verifyMirProgram(result->mir).valid(),
            "live owning receiver control failed");
  if (!positive.canGenerateCode())
    return failures;
  MirBodyAddress address{};
  MirLoanId resultLoan = 0;
  MirPlaceId temporary = 0;
  MirInstructionId producer = 0;
  for (const auto &fn : positive.mir.functionInstances()) {
    const auto *owner = positive.semantics.findFunction(fn.declaration);
    if (!owner || owner->qualifiedName != "main")
      continue;
    for (const auto &b : fn.body.blocks)
      for (const auto &call : b.instructions) {
        if (!call.receiver || call.receiver->kind != MirOperandKind::Value ||
            !call.loan || call.borrowOrigin != BorrowOriginKind::Receiver ||
            !call.info.traits.containsBorrowedState)
          continue;
        const auto *v = fn.body.findValue(call.receiver->value);
        const auto *bb = v ? fn.body.findBlock(v->definitionBlock) : nullptr;
        if (!bb)
          continue;
        const auto stage =
            std::find_if(bb->instructions.begin(), bb->instructions.end(),
                         [&](const auto &i) { return i.id == v->definition; });
        if (stage == bb->instructions.end() ||
            stage->kind != MirInstructionKind::CallInput ||
            stage->callInputKind != HirCallInputKind::ReadTemporaryBorrow ||
            stage->operands.size() != 1 ||
            stage->info.traits.containsBorrowedState)
          continue;
        const auto *place = fn.body.findPlace(stage->operands.front().place);
        const auto *loan = fn.body.findLoan(*call.loan);
        const auto materialized = place ? findMirTemporaryMaterialization(
                                              fn.body, *place, stage->hirValue)
                                        : MirTemporaryMaterialization{};
        require(place && loan && loan->kind == MirLoanKind::Stored &&
                    loan->source == place->id && materialized,
                "view must retain exact independently materialized receiver");
        if (!place || !loan || !materialized)
          continue;
        require(!resultLoan, "ambiguous temporary control");
        address = {MirBodyKind::Function, fn.id};
        resultLoan = loan->id;
        temporary = place->id;
        producer = materialized.producer->id;
      }
  }
  require(resultLoan && temporary && producer, "missing exact temporary case");
  if (!resultLoan)
    return failures;
  auto malformed = positive.mir;
  auto *body = findMirBody(malformed, address);
  MirPlaceId external = 0;
  for (const auto &loan : body->loans)
    if (loan.id != resultLoan && loan.kind == MirLoanKind::Stored &&
        loan.source != temporary) {
      external = loan.source;
      break;
    }
  require(external != 0, "missing actual external element owner");
  if (!external)
    return failures;
  const_cast<MirLoan *>(body->findLoan(resultLoan))->source = external;
  auto verification = lang::verifyMirProgram(malformed);
  require(
      std::any_of(verification.errors.begin(), verification.errors.end(),
                  [](const auto &e) {
                    return e.message.find(
                               "temporary receiver input does not match its "
                               "exact ordinary target and producer contract") !=
                           std::string::npos;
                  }),
      "external owner substituted for temporary storage");
  malformed = positive.mir;
  body = findMirBody(malformed, address);
  for (auto &b : body->blocks)
    std::erase_if(b.instructions,
                  [&](const auto &i) { return i.id == producer; });
  require(!lang::verifyMirProgram(malformed).valid(),
          "missing actual temporary producer accepted");
  // A fabricated stored-dependency link must not use the alternate mapping
  // family to bypass the physical accessor proof.
  bool checkedStoredLink = false;
  for (const auto &fn : named.mir.functionInstances()) {
    const auto *owner = named.semantics.findFunction(fn.declaration);
    if (!owner || owner->qualifiedName != "main")
      continue;
    for (const auto &block : fn.body.blocks)
      for (const auto &call : block.instructions) {
        if (checkedStoredLink || call.borrowFields.size() != 1 ||
            call.borrowFields.front().sourceFields.size() != 2 ||
            !call.receiver)
          continue;
        const auto *place = fn.body.findPlace(call.receiver->place);
        const auto *parent = place && place->root == MirPlaceRootKind::Loan
                                 ? fn.body.findLoan(place->loan)
                                 : nullptr;
        if (!parent || parent->kind != MirLoanKind::CallResult ||
            parent->storedDependency)
          continue;
        const auto group = std::find_if(
            fn.body.loans.begin(), fn.body.loans.end(), [&](const auto &loan) {
              return loan.kind == MirLoanKind::Stored && loan.id != parent->id;
            });
        if (group == fn.body.loans.end())
          continue;
        auto copy = named.mir;
        auto *changed = findMirBody(copy, {MirBodyKind::Function, fn.id});
        const_cast<MirLoan *>(changed->findLoan(parent->id))->storedDependency =
            group->id;
        // Only the identical code shows that this is harmless: nothing reads
        // this link any more.
        require(gti_test::refusedOrWithoutEffect(named, copy, "stored link"),
                "fabricated accessor stored dependency accepted");
        checkedStoredLink = true;
      }
  }
  require(checkedStoredLink, "missing stored-dependency bypass control");
  return failures;
}
