// Exact staged projected places retain source, entry and parent identities.
#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(mir_projected_stage_origins) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool condition, const char *name) {
    if (!condition) {
      std::cerr << name << '\n';
      ++failures;
    }
  };
  const auto analyze = [&](const char *source) {
    return Frontend().analyze("projected-stages.gti", source,
                              {library / "prelude.gti"}, {}, {library});
  };
  const auto array = analyze(R"gti(
import std.string;
class Holder {
public:
  std::string& r;
  Holder(std::string& r) : r(r) {}
  std::string& get() { return this.r; }
};
int main() {
  std::string x{"ab"};
  std::string y{"cd"};
  Holder[2] a = {Holder(x), Holder(y)};
  return int(a[0].get().size() + a[1].get().size()) - 4;
}
)gti");
  require(array.canGenerateCode() && lang::verifyMirProgram(array.mir).valid(),
          "array projected receiver did not verify");
  if (!array.canGenerateCode()) {
    for (const auto &diagnostic : array.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    return failures;
  }
  MirBodyAddress arrayBody{};
  MirInstructionId arrayCall = 0, arrayStage = 0;
  MirLoanId arrayLoan = 0;
  MirPlaceId sibling = 0;
  for (const auto &function : array.mir.functionInstances()) {
    const auto &body = function.body;
    for (const auto &block : body.blocks)
      for (const auto &call : block.instructions) {
        if (arrayCall || call.kind != MirInstructionKind::Call || !call.loan ||
            !call.receiver || call.receiver->kind != MirOperandKind::Value)
          continue;
        const auto *loan = body.findLoan(*call.loan);
        const auto *place = loan ? body.findPlace(loan->source) : nullptr;
        if (!place || place->projections.size() != 1 ||
            place->projections.front().kind != MirProjectionKind::Index ||
            place->projections.front().constantIndex != 0)
          continue;
        for (const auto &candidate : body.places)
          if (candidate.root == place->root &&
              candidate.binding == place->binding &&
              candidate.type == place->type &&
              candidate.projections.size() == 1 &&
              candidate.projections.front().kind == MirProjectionKind::Index &&
              candidate.projections.front().constantIndex == 1)
            sibling = candidate.id;
        for (const auto &b : body.blocks)
          for (const auto &stage : b.instructions)
            if (stage.result == call.receiver->value &&
                stage.kind == MirInstructionKind::CallInput)
              arrayStage = stage.id;
        arrayBody = {MirBodyKind::Function, function.id};
        arrayCall = call.id;
        arrayLoan = loan->id;
      }
  }
  require(arrayCall && arrayStage && sibling,
          "missing actual array test identities");
  if (!arrayCall || !arrayStage || !sibling)
    return failures;
  const auto check = [&](const FrontendResult &built, MirBodyAddress address,
                         const auto &mutate, const char *name,
                         const char *message = nullptr) {
    auto changed = built.mir;
    auto *body = findMirBody(changed, address);
    require(body != nullptr, "missing copied body");
    if (!body)
      return;
    mutate(*body);
    const auto result = lang::verifyMirProgram(changed);
    // Only the identical code shows that these are harmless: the sibling
    // source, the missing dependency, the swapped fields, the erased links and
    // the second entry. A changed stage is refused.
    require(gti_test::refusedOrWithoutEffect(built, changed, name), name);
    if (message && !result.valid()) {
      const bool reason =
          std::ranges::any_of(result.errors, [&](const auto &error) {
            return error.message.find(message) != std::string::npos;
          });
      if (!reason) {
        std::cerr << name << ": ";
        for (const auto &error : result.errors)
          std::cerr << error.message << "; ";
      }
      require(reason, "wrong verifier reason for changed source");
    }
  };
  check(
      array, arrayBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(arrayLoan))->source = sibling;
      },
      "same-typed sibling loan source accepted", "source identity");
  check(
      array, arrayBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks)
          for (auto &stage : block.instructions)
            if (stage.id == arrayStage)
              stage.operands.front().place = sibling;
      },
      "same-typed sibling stage accepted");
  check(
      array, arrayBody,
      [&](MirBody &body) {
        for (auto &block : body.blocks)
          for (auto &stage : block.instructions)
            if (stage.id == arrayStage)
              ++stage.callSite;
      },
      "wrong receiver stage site accepted");

  check(
      array, arrayBody,
      [&](MirBody &body) {
        const auto *loan = body.findLoan(arrayLoan);
        auto *place = const_cast<MirPlace *>(body.findPlace(loan->source));
        place->projections.front().constantIndex = 1;
      },
      "constant index disagrees with actual SSA index");

  const auto field = analyze(R"gti(
struct View<lifetime a> { int&<a> value; View(int&<a> value) : value(value) {} };
struct Pair<lifetime a> { View<a> view; Pair(int&<a> value) : view(View<a>(value)) {} };
void store<lifetime a>(mut View<a>& out, Pair<a>& pair, Pair<a>& other) {
  View<_> view = View<_>(pair.view.value);
  out = view;
}
int main() {
  int x = 0; int y = 1;
  Pair<_> pair{x}; mut View<_> out{y};
  Pair<_> other{y}; store(out, pair, other); return out.value;
}
)gti");
  require(field.canGenerateCode() && lang::verifyMirProgram(field.mir).valid(),
          "entry-field construction did not verify");
  if (!field.canGenerateCode())
    return failures;
  MirBodyAddress fieldBody{};
  MirLoanId resultLoan = 0, parentLoan = 0, storedLoan = 0;
  for (const auto &function : field.mir.functionInstances())
    for (const auto &block : function.body.blocks)
      for (const auto &call : block.instructions) {
        if (resultLoan || call.kind != MirInstructionKind::Construct ||
            !call.loan)
          continue;
        const auto *loan = function.body.findLoan(*call.loan);
        const auto *place =
            loan ? function.body.findPlace(loan->source) : nullptr;
        if (!loan || !loan->parent || !loan->storedDependency || !place ||
            place->projections.size() != 4)
          continue;
        fieldBody = {MirBodyKind::Function, function.id};
        resultLoan = loan->id;
        parentLoan = loan->parent;
        storedLoan = loan->storedDependency;
      }
  require(resultLoan && parentLoan && storedLoan,
          "missing actual entry test identities");
  if (!resultLoan || !parentLoan || !storedLoan)
    return failures;
  check(
      field, fieldBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(resultLoan))->parent = 0;
      },
      "missing original Parameter parent accepted");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(resultLoan))->storedDependency = 0;
      },
      "missing original stored dependency accepted");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(parentLoan))->entry = false;
      },
      "damaged Parameter entry accepted");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        auto *held = const_cast<MirLoan *>(body.findLoan(storedLoan));
        std::reverse(held->designatedFields.begin(),
                     held->designatedFields.end());
      },
      "swapped actual designated fields accepted");
  for (int removed = 1; removed <= 3; ++removed)
    check(
        field, fieldBody,
        [&](MirBody &body) {
          auto *result = const_cast<MirLoan *>(body.findLoan(resultLoan));
          result->source = body.findLoan(parentLoan)->source;
          if (removed & 1)
            result->parent = 0;
          if (removed & 2)
            result->storedDependency = 0;
        },
        "whole formal plus erased links accepted",
        removed == 1 ? "stored shell dependency requires an exact "
                       "carrier-reference construction or publication"
                     : "inexact staged shared entry-field publication");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        const auto *parent = body.findLoan(parentLoan);
        const auto *root = body.findPlace(parent->source);
        MirPlaceId other = 0;
        for (const auto &place : body.places)
          if (place.id != root->id && place.type == root->type &&
              place.root == root->root && place.projections.empty() &&
              place.initiallyAvailable)
            other = place.id;
        require(other != 0, "no real same-typed other formal");
        auto *result = const_cast<MirLoan *>(body.findLoan(resultLoan));
        result->source = other;
        result->parent = 0;
        result->storedDependency = 0;
      },
      "same-typed owner plus erased links accepted",
      "inexact staged shared entry-field publication");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(storedLoan))->escapes = true;
      },
      "escaping stored entry accepted");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        auto duplicate = *body.findLoan(storedLoan);
        duplicate.id = body.loans.size() + 1;
        body.loans.push_back(duplicate);
      },
      "non-unique stored entry accepted");
  check(
      field, fieldBody,
      [&](MirBody &body) {
        const_cast<MirLoan *>(body.findLoan(resultLoan))->access =
            AccessMode::Mutable;
      },
      "upgraded result access accepted");
  return failures;
}
