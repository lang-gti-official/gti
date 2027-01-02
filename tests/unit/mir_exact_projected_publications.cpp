// Accessor-relative fields and returned direct shared entry-field ancestry.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(mir_exact_projected_publications) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool ok, const char *name) {
    if (!ok) {
      ++failures;
      std::cerr << name << '\n';
    }
  };
  const auto analyze = [&](const char *source) {
    return Frontend().analyze("projected-publication.gti", source,
                              {library / "prelude.gti"}, {}, {library});
  };
  const auto rejects = [&](const FrontendResult &built, MirBodyAddress address,
                           const auto &mutate, const char *name) {
    auto copy = built.mir;
    auto *body = findMirBody(copy, address);
    require(body != nullptr, "missing copied body");
    if (!body)
      return;
    mutate(*body);
    // For the changed owners, parents and links of a loan, only the identical
    // code shows that they are harmless.
    require(gti_test::refusedOrWithoutEffect(built, copy, name), name);
  };
  const auto accessor = analyze(R"gti(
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
  mut Spans<_> sibling{};
  sibling.keep(texts.as_span());
  int other = int(sibling.kept[0u64][0u64].size());
  return int(s.kept[0u64][0u64].size()) - 43;
}
)gti");

  require(accessor.canGenerateCode() &&
              lang::verifyMirProgram(accessor.mir).valid(),
          "accessor-relative field fixture failed");
  if (!accessor.canGenerateCode())
    return failures;
  MirBodyAddress accessorBody{};
  MirLoanId resultLoan = 0, accessorLoan = 0;
  MirInstructionId mappedCall = 0;
  MirPlaceId projected = 0;
  for (const auto &function : accessor.mir.functionInstances())
    for (const auto &block : function.body.blocks)
      for (const auto &call : block.instructions) {
        const auto *owner =
            accessor.semantics.findFunction(function.declaration);
        if (!owner || owner->qualifiedName != "main")
          continue;
        if (mappedCall || call.kind != MirInstructionKind::Call || !call.loan ||
            call.borrowFields.size() != 1 ||
            call.borrowFields.front().sourceFields.size() != 2 ||
            !call.receiver || call.receiver->kind != MirOperandKind::BorrowRead)
          continue;
        const auto *input = function.body.findPlace(call.receiver->place);
        const auto *loan = function.body.findLoan(*call.loan);
        if (!input || input->root != MirPlaceRootKind::Loan || !loan ||
            loan->parent != input->loan)
          continue;
        accessorBody = {MirBodyKind::Function, function.id};
        mappedCall = call.id;
        resultLoan = loan->id;
        accessorLoan = loan->parent;
        projected = loan->source;
      }
  require(mappedCall && resultLoan && accessorLoan && projected,
          "missing actual accessor field identities");
  if (!mappedCall || !resultLoan || !accessorLoan || !projected)
    return failures;
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(resultLoan))->source =
            body.findLoan(accessorLoan)->source;
      },
      "flattened accessor owner accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        auto *result = const_cast<MirLoan *>(body.findLoan(resultLoan));
        result->source = body.findLoan(accessorLoan)->source;
        result->parent = 0;
      },
      "flattened accessor owner without parent accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(resultLoan))->parent = 0;
      },
      "missing accessor parent accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks)
          for (auto &call : block.instructions)
            if (call.id == mappedCall)
              std::reverse(call.borrowFields.front().sourceFields.begin(),
                           call.borrowFields.front().sourceFields.end());
      },
      "swapped declared source fields accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        auto *place = const_cast<MirPlace *>(body.findPlace(projected));
        place->projections.erase(place->projections.begin());
      },
      "missing actual projected field accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(accessorLoan))->escapes = true;
      },
      "escaping accessor authority accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks)
          std::erase_if(block.instructions, [&](const auto &call) {
            return call.result && call.loan == accessorLoan;
          });
      },
      "deleted accessor producer accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(accessorLoan))
            ->additionalDependencies.push_back(
                {.source = body.findLoan(accessorLoan)->source,
                 .access = AccessMode::ReadOnly});
      },
      "added parent alternative accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks) {
          const auto at = std::find_if(
              block.instructions.begin(), block.instructions.end(),
              [&](const auto &call) { return call.id == mappedCall; });
          if (at == block.instructions.end())
            continue;
          MirInstructionId id = 1;
          for (const auto &b : body.blocks)
            for (const auto &call : b.instructions)
              id = std::max(id, call.id + 1);
          block.instructions.insert(at, {.id = id,
                                         .kind = MirInstructionKind::EndBorrow,
                                         .loan = accessorLoan});
          break;
        }
      },
      "ended accessor referent accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(accessorLoan))->producedBy += 1;
      },
      "stale accessor source identity accepted");
  MirPlaceId otherOwner = 0;
  {
    const auto *body = findMirBody(accessor.mir, accessorBody);
    const auto *source = body->findPlace(body->findLoan(accessorLoan)->source);
    for (const auto &place : body->places)
      if (place.type == source->type && place.root == source->root &&
          place.binding != source->binding && !place.projections.empty())
        otherOwner = place.id;
  }
  require(otherOwner != 0, "missing actual same-type physical owner");
  if (!otherOwner)
    return failures;
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(accessorLoan))->source = otherOwner;
      },
      "same-type accessor owner swapped");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks)
          for (auto &call : block.instructions)
            if (call.result && call.loan && *call.loan != accessorLoan &&
                call.kind == MirInstructionKind::Call) {
              const auto *candidate = body.findLoan(*call.loan);
              if (candidate && candidate->source == otherOwner) {
                call.loan = accessorLoan;
                return;
              }
            }
        require(false, "missing competing real producer");
      },
      "competing live producer accepted");
  rejects(
      accessor, accessorBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks) {
          const auto at = std::find_if(
              block.instructions.begin(), block.instructions.end(),
              [&](const auto &call) { return call.id == mappedCall; });
          if (at == block.instructions.end())
            continue;
          MirInstructionId id = 1;
          for (const auto &b : body.blocks)
            for (const auto &call : b.instructions)
              id = std::max(id, call.id + 1);
          const auto target = body.findLoan(accessorLoan)->source;
          block.instructions.insert(
              at, {.id = id,
                   .kind = MirInstructionKind::Assign,
                   .destination = target,
                   .operands = {{.kind = MirOperandKind::Move,
                                 .place = otherOwner,
                                 .type = body.findPlace(otherOwner)->type}}});
          break;
        }
      },
      "replaced accessor owner accepted");
  {
    auto copy = accessor.mir;
    auto *body = findMirBody(copy, accessorBody);
    MirInstruction stale;
    MirInstructionId next = 1;
    bool found = false;
    for (const auto &block : body->blocks)
      for (const auto &call : block.instructions) {
        next = std::max(next, call.id + 1);
        if (call.result && call.loan == accessorLoan) {
          stale = call;
          found = true;
        }
      }
    require(found, "missing producer for stale-row control");
    if (found) {
      stale.id = next;
      stale.tombstone = true;
      body->blocks.back().instructions.push_back(stale);
      require(!lang::verifyMirProgram(copy).valid(),
              "noncanonical stale producer row accepted");
    }
  }
  const auto returned = analyze(R"gti(
// #1508: The function gives out the reference that the owner was given.
import std.vector;
class Own<lifetime a> {
public:
  int&<a> link;
  mut std::vector<int> numbers{};
  Own(int&<a> link) : link(link) { this.numbers.push_back(3); }
};
struct View<lifetime a> {
  int&<a> value;
  View(int&<a> value) : value(value) {}
};
View<a> make<lifetime a>(Own<a>& own) { return View<_>(own.link); }
int main() {
  int n = 3;
  mut Own<_> own{n};
  View<_> result = make(own);
  for (mut int i = 0; i < 100; ++i) { own.numbers.push_back(i); }
  return result.value - 3;
}
)gti");

  require(returned.canGenerateCode() &&
              lang::verifyMirProgram(returned.mir).valid(),
          "returned shared field fixture failed");
  if (!returned.canGenerateCode())
    return failures;
  MirBodyAddress returnedBody{};
  MirLoanId storedResult = 0, entryParent = 0;
  for (const auto &function : returned.mir.functionInstances())
    for (const auto &block : function.body.blocks)
      for (const auto &call : block.instructions) {
        const auto *owner =
            returned.semantics.findFunction(function.declaration);
        if (!owner || owner->qualifiedName != "make")
          continue;
        if (storedResult || call.kind != MirInstructionKind::Construct ||
            !call.loan)
          continue;
        const auto *loan = function.body.findLoan(*call.loan);
        const auto *place =
            loan ? function.body.findPlace(loan->source) : nullptr;
        const auto *parent =
            loan ? function.body.findLoan(loan->parent) : nullptr;
        if (!loan || !parent || parent->kind != MirLoanKind::Parameter ||
            !parent->entry || !loan->storedDependency || !place ||
            place->projections.size() != 3)
          continue;
        returnedBody = {MirBodyKind::Function, function.id};
        storedResult = loan->id;
        entryParent = parent->id;
      }
  require(storedResult && entryParent, "missing returned result ancestry");
  if (!storedResult || !entryParent)
    return failures;
  for (int removed = 1; removed <= 3; ++removed)
    rejects(
        returned, returnedBody,
        [&](MirBody &body) {
          auto *result = const_cast<MirLoan *>(body.findLoan(storedResult));
          result->source = body.findLoan(entryParent)->source;
          if (removed & 1)
            result->parent = 0;
          if (removed & 2)
            result->storedDependency = 0;
        },
        "returned construction lost exact source/entry links");
  rejects(
      returned, returnedBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(storedResult))->access =
            AccessMode::Mutable;
      },
      "shared returned result upgraded access");
  return failures;
}
