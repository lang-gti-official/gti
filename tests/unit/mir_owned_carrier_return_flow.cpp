#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(mir_owned_carrier_return_flow) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool okay, const char *message) {
    if (!okay) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  const auto result =
      Frontend().analyze("owned-relay.gti", R"gti(
struct Box { mut int value; Box(int n):value(n){} };
struct Pair<lifetime a, lifetime b> {
 Box&<a> first; Box&<b> second;
 Pair(Box&<a> x, Box&<b> y):first(x),second(y){}
};
Box&<a> through<lifetime a,lifetime b>(Pair<a,b> pair) { return pair.first; }
class Outer<lifetime a, lifetime b> {
 Pair<a,b> pair;
public:
 Outer(Box&<a> x,Box&<b> y):pair(Pair(x,y)){}
 int&<a> get(){return through(this.pair).value;}
};
int main(){Box x{3};Box y{4};Outer outer{x,y};return outer.get()-3;}
)gti",
                         {library / "prelude.gti"}, {}, {library});
  require(result.canGenerateCode() &&
              lang::verifyMirProgram(result.mir).valid(),
          "safe multi-owner relay did not verify");
  if (!result.canGenerateCode()) {
    for (const auto &d : result.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    return failures;
  }
  const MirFunctionInstance *through = nullptr;
  for (const auto &function : result.mir.functionInstances()) {
    const auto *decl = result.semantics.findFunction(function.declaration);
    if (decl && decl->qualifiedName == "through")
      through = &function;
  }
  require(through && through->completeReturnBorrow, "missing through contract");
  if (!through || !through->completeReturnBorrow)
    return failures;
  const MirInstruction *borrow = nullptr;
  const MirLoan *entry = nullptr;
  for (const auto &block : through->body.blocks)
    for (const auto &instruction : block.instructions)
      if (instruction.kind == MirInstructionKind::Borrow && instruction.loan)
        if (const auto *loan = through->body.findLoan(*instruction.loan);
            loan && loan->kind == MirLoanKind::Return)
          borrow = &instruction;
  for (const auto &loan : through->body.loans)
    if (loan.entry && loan.kind == MirLoanKind::Stored)
      entry = &loan;
  require(borrow && borrow->operands.size() == 1 && entry &&
              entry->additionalDependencies.size() == 1,
          "missing exact relay authorities");
  if (!borrow || borrow->operands.size() != 1 || !entry ||
      entry->additionalDependencies.size() != 1)
    return failures;
  const auto *selected =
      through->body.findPlace(borrow->operands.front().place);
  const auto sibling = entry->additionalDependencies.front().designatedFields;
  MirPlaceId siblingPlace = 0;
  for (const auto &place : through->body.places)
    if (selected && place.root == MirPlaceRootKind::Binding &&
        place.binding == selected->binding && place.type == selected->type &&
        place.projections.size() == 2 &&
        place.projections.front().kind == MirProjectionKind::Field &&
        sibling.size() == 1 &&
        place.projections.front().field == sibling.front() &&
        place.projections.back().kind == MirProjectionKind::Dereference)
      siblingPlace = place.id;
  require(selected && siblingPlace,
          "missing complete entry referent inventory");
  const auto reject = [&](auto change, const char *message) {
    auto copy = result.mir;
    auto *body = findMirBody(copy, {MirBodyKind::Function, through->id});
    change(*body);
    // For the missing sibling and the invented permission, only the identical
    // code shows that they are harmless.
    require(gti_test::refusedOrWithoutEffect(result, copy, message), message);
  };
  if (siblingPlace)
    reject(
        [&](auto &body) {
          for (auto &block : body.blocks)
            for (auto &step : block.instructions)
              if (step.id == borrow->id)
                step.operands.front().place = siblingPlace;
        },
        "wrong executed reference address accepted");
  reject(
      [&](auto &body) {
        const_cast<MirLoan *>(body.findLoan(entry->id))
            ->additionalDependencies.clear();
      },
      "missing retained entry sibling accepted");
  reject(
      [&](auto &body) {
        const_cast<MirLoan *>(body.findLoan(entry->id))->access =
            AccessMode::Mutable;
      },
      "invented entry permission accepted");
  reject(
      [&](auto &body) {
        for (auto &block : body.blocks)
          for (auto &step : block.instructions)
            if (step.id == borrow->id)
              step.operands.front().place = entry->source;
      },
      "carrier shell substituted for executed reference accepted");
  reject(
      [&](auto &body) {
        const_cast<MirLoan *>(body.findLoan(entry->id))->id =
            body.loans.size() + 1;
      },
      "malformed loan identity accepted");
  return failures;
}
