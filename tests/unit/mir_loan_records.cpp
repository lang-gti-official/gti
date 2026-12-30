// Code generation takes some addresses from what a loan notes, and not from an
// instruction. With the lifetime checker in force, a note that does not agree
// with the instructions has to stop the build.
#include "../../src/compiler/mir_loan_records.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <utility>

using namespace lang;

namespace {

using Change = std::function<bool(MirBody &)>;

// Changes the first body in which `change` finds its loan, and looks for the
// reason of the refusal.
int refused(const std::string &name, const std::string &source,
            const Change &change, const std::string &reason) {
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  const auto result = Frontend(options).analyze(
      name + ".gti", source, {(library / "prelude.gti").string()}, {},
      {library.string()});
  for (const auto &one : result.diagnostics)
    std::cerr << name << ": " << one.code << ": " << one.message << '\n';
  if (!result.mirValid || !result.mir.requiresNativeBorrowProof()) {
    std::cerr << "FAIL: " << name << ": the program has to be valid\n";
    return 1;
  }
  if (!gti_test::verifyMir(result.mir).valid()) {
    std::cerr << "FAIL: " << name << ": its records have to be valid\n";
    return 1;
  }
  auto forged = result.mir;
  bool changed = false;
  for (auto &one : forged.functionInstances())
    if (!changed && one.definitionKind == MirDefinitionKind::Source)
      changed = change(const_cast<MirBody &>(one.body));
  for (auto &one : forged.constructorInstances())
    if (!changed && one.definitionKind == MirDefinitionKind::Source)
      changed = change(const_cast<MirBody &>(one.body));
  if (!changed) {
    std::cerr << "FAIL: " << name << ": no loan of the wanted shape\n";
    return 1;
  }
  const auto verified = gti_test::verifyMir(forged);
  if (std::ranges::any_of(verified.errors, [&](const auto &error) {
        return error.message.contains(reason);
      }))
    return 0;
  std::cerr << "FAIL: " << name << ": expected \"" << reason << "\"\n";
  for (const auto &error : verified.errors)
    std::cerr << "  " << error.message << '\n';
  return 1;
}

const std::string pair = R"(
mut int&<a> larger<lifetime a>(mut int&<a> x, mut int&<a> y) {
  if (x > y) { return x; }
  return y;
}
int main() {
  mut int c = 5;
  mut int d = 6;
  larger(c, d) = 7;
  return c * 10 + d - 57;
}
)";

// Finds two loans of the caller's.
std::pair<MirLoan *, MirLoan *> twoEntries(MirBody &body) {
  MirLoan *first = nullptr;
  for (auto &loan : body.loans) {
    if (!loan.entry || loan.kind == MirLoanKind::Stored)
      continue;
    if (first)
      return {first, &loan};
    first = &loan;
  }
  return {};
}

} // namespace

GTI_UNIT_TEST(mir_loan_records) {
  int failures = 0;
  failures += refused(
      "swapped-parameters", pair,
      [](MirBody &body) {
        const auto [first, second] = twoEntries(body);
        if (!second)
          return false;
        std::swap(first->source, second->source);
        return true;
      },
      "does not name the parameter that brings it in");
  failures += refused(
      "swapped-arguments", pair,
      [](MirBody &body) {
        const auto [first, second] = twoEntries(body);
        if (!second)
          return false;
        std::swap(first->carriers, second->carriers);
        return true;
      },
      "does not name the parameter that brings it in");
  // A field takes the reference that a call returns, not one of its inputs.
  failures += refused(
      "another-loan", R"(
mut int&<a> pick<lifetime a>(mut int&<a> x, mut int&<a> y, bool first) {
  if (first) { return x; }
  return y;
}
class One<lifetime a> {
public:
  mut int&<a> value;
  One(mut int&<a> x, mut int&<a> y) : value(pick(x, y, false)) {}
};
int main() {
  mut int c = 5;
  mut int d = 6;
  mut One<_> one{c, d};
  one.value = 1;
  return c * 10 + d - 51;
}
)",
      [](MirBody &body) {
        for (auto &block : body.blocks)
          for (auto &instruction : block.instructions) {
            if (instruction.kind != MirInstructionKind::Borrow ||
                !instruction.loan ||
                body.loans[*instruction.loan - 1].storedField == 0)
              continue;
            for (const auto &loan : body.loans)
              if (loan.entry && loan.id != instruction.operands.front().loan) {
                instruction.operands.front().loan = loan.id;
                return true;
              }
          }
        return false;
      },
      "is not borrowed from the loan of its value");
  // A loop variable borrows what the iterator's reference designates.
  failures += refused(
      "another-element", R"(
import std.vector;
int main() {
  mut std::vector<int> v{}; v.push_back(1); v.push_back(2);
  for (mut int& x : v) { x = x + 1; }
  return v[0] + v[1] - 5;
}
)",
      [](MirBody &body) {
        for (const auto &block : body.blocks)
          for (const auto &instruction : block.instructions) {
            if (instruction.kind != MirInstructionKind::Borrow ||
                !instruction.loan || instruction.operands.size() != 1)
              continue;
            auto &loan = body.loans[*instruction.loan - 1];
            if (!mir_detail::referentBehindCarrier(
                    body, instruction.operands.front(), loan))
              continue;
            const auto &type = body.findPlace(loan.source)->type;
            for (const auto &place : body.places)
              if (place.id != loan.source && place.type == type) {
                loan.source = place.id;
                return true;
              }
          }
        return false;
      },
      "does not name the place that its first store keeps");
  // A borrow of a payload, and a borrow of that borrow, both keep its value.
  const std::string payloads = R"(
enum Reading { empty, item(mut int& value) };
int inspect(mut Reading a, mut Reading b) {
  mut int sum = 0;
  switch (a) {
  case Reading::item(mut auto& value): {
    auto& kept = value;
    sum = sum + kept;
    break;
  }
  case Reading::empty: sum = sum + 1; break;
  }
  switch (b) {
  case Reading::item(mut auto& value): {
    auto& kept = value;
    sum = sum + kept * 10;
    break;
  }
  case Reading::empty: sum = sum + 2; break;
  }
  return sum;
}
int main() {
  mut int x = 7;
  mut int y = 2;
  return inspect(Reading::item(x), Reading::item(y)) - 27;
}
)";
  for (const bool inherited : {false, true})
    failures += refused(
        inherited ? "another-inherited-payload" : "another-payload", payloads,
        [inherited](MirBody &body) {
          for (const auto &block : body.blocks)
            for (const auto &instruction : block.instructions) {
              if (instruction.kind != MirInstructionKind::Borrow ||
                  !instruction.loan || instruction.operands.size() != 1 ||
                  (instruction.operands.front().place == 0) != inherited)
                continue;
              auto &selection =
                  body.loans[*instruction.loan - 1].referenceSelection;
              if (!selection)
                continue;
              for (const auto &loan : body.loans)
                if (loan.referenceSelection &&
                    loan.referenceSelection->value != selection->value) {
                  selection->value = loan.referenceSelection->value;
                  return true;
                }
            }
          return false;
        },
        "has no exact stored-reference selection producer");
  return failures == 0 ? 0 : 1;
}
