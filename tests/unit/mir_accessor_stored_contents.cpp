#include "../verified_mir_test_access.h"
#include "forged_mir.h"
#include "gti/frontend.h"
#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <iostream>

GTI_UNIT_TEST(mir_accessor_stored_contents) {
  using namespace lang;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  int failures = 0;
  const auto require = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  const auto result =
      Frontend().analyze("accessor-contents.gti", R"gti(
import std.span;
import std.vector;
int main() {
 mut std::vector<int> first{}; first.push_back(7);
 mut std::vector<int> second{}; second.push_back(9);
 mut std::vector<std::span<int>> left{}; left.push_back(first.as_span());
 mut std::vector<std::span<int>> right{}; right.push_back(second.as_span());
 return left[0u64][0u64] + right[0u64][0u64] - 16;
}
)gti",
                         {library / "prelude.gti"}, {}, {library});
  require(result.canGenerateCode() &&
              lang::verifyMirProgram(result.mir).valid(),
          "nested accessor contents failed verification");
  if (!result.canGenerateCode()) {
    for (const auto &d : result.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    return failures;
  }
  const MirFunctionInstance *main = nullptr;
  for (const auto &fn : result.mir.functionInstances()) {
    const auto *decl = result.semantics.findFunction(fn.declaration);
    if (decl && decl->qualifiedName == "main")
      main = &fn;
  }
  require(main, "missing main body");
  if (!main)
    return failures;
  std::vector<const MirLoan *> accessors;
  for (const auto &loan : main->body.loans)
    if (loan.kind == MirLoanKind::CallResult && loan.storedDependency)
      accessors.push_back(&loan);
  require(accessors.size() == 2, "expected two independent accessor contents");
  if (accessors.size() != 2)
    return failures;
  const auto *first = accessors.front();
  const auto *second = accessors.back();
  require(first->storedDependency != second->storedDependency,
          "owners collapsed");
  const auto reject = [&](auto mutate, const char *message) {
    auto copy = result.mir;
    auto *body = findMirBody(copy, {MirBodyKind::Function, main->id});
    mutate(*body);
    // Only the identical code shows that this is harmless: nothing reads the
    // owners noted in these loans any more.
    require(gti_test::refusedOrWithoutEffect(result, copy, message), message);
  };
  reject(
      [&](auto &body) {
        const_cast<MirLoan *>(body.findLoan(first->id))->storedDependency = 0;
      },
      "missing live accessor owner accepted");
  reject(
      [&](auto &body) {
        const_cast<MirLoan *>(body.findLoan(first->id))->storedDependency =
            second->storedDependency;
      },
      "unrelated live accessor owner accepted");
  reject(
      [&](auto &body) {
        const_cast<MirLoan *>(body.findLoan(first->id))->source =
            second->source;
      },
      "unrelated physical container accepted");
  const MirLoan *element = nullptr;
  for (const auto &loan : main->body.loans)
    if (loan.kind == MirLoanKind::CallResult &&
        loan.parent == first->storedDependency)
      element = &loan;
  require(element, "missing external element owner");
  if (element) {
    reject(
        [&](auto &body) {
          const_cast<MirLoan *>(body.findLoan(element->id))->parent =
              second->storedDependency;
        },
        "unrelated result lender accepted");
    reject(
        [&](auto &body) {
          const_cast<MirLoan *>(body.findLoan(first->id))->storedDependency =
              second->storedDependency;
          auto *loan = const_cast<MirLoan *>(body.findLoan(element->id));
          loan->parent = second->storedDependency;
          loan->source = body.findLoan(second->storedDependency)->source;
        },
        "coherently substituted unrelated result owner accepted");
  }
  return failures;
}
