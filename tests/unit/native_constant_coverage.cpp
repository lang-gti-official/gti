// Supplemental proof coverage is exact, transaction-bound and not extensible.
#include "../../src/compiler/native_region_proof_support.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <iostream>
#include <type_traits>

namespace lang {
struct NativeConstantCoverageTestAccess {
  static auto make(const RegionSchemeProvider &provider,
                   std::vector<HirConstantInstances::Instance> instances) {
    return NativeConstantCoverage(provider, std::move(instances));
  }
};
} // namespace lang
static_assert(!std::is_default_constructible_v<lang::NativeConstantCoverage>);

GTI_UNIT_TEST_OWN_CHECK(native_constant_coverage) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  bool observed = false;
  FrontendOptions options;
  options.inspectMir = [&](RegionSchemeProvider &first, const HirProgram &hir,
                           const MirProgram &) {
    observed = true;
    const FunctionDecl *one = nullptr, *two = nullptr;
    for (const auto &function : hir.functionInstances()) {
      if (!function.source)
        continue;
      if (function.source->name().lexeme == "one")
        one = function.source;
      if (function.source->name().lexeme == "two")
        two = function.source;
    }
    require(one && two, "missing distinct source declarations");
    if (!one || !two)
      return;
    HirConstantInstances::Instance known{
        .source = one,
        .owner = SemanticType::Int32,
        .types = {SemanticType::Int32},
        .values = {CompileTimeValue::uint64(1)}};
    std::vector<HirConstantInstances::Instance> noted{known};
    auto coverage = NativeConstantCoverageTestAccess::make(first, noted);
    require(coverage.covers(known, first), "exact instance was not covered");
    bool foreignObserved = false;
    FrontendOptions foreign;
    foreign.inspectMir = [&](RegionSchemeProvider &other, const HirProgram &,
                             const MirProgram &) {
      foreignObserved = true;
      require(!coverage.covers(known, other),
              "foreign provider reused coverage");
    };
    (void)Frontend(foreign).analyze("foreign.gti", "int main(){return 0;}");
    require(foreignObserved, "foreign provider control was not visited");
    auto changed = known;
    changed.source = two;
    require(!coverage.covers(changed, first),
            "declaration identity was ignored");
    changed = known;
    changed.owner = SemanticType::Bool;
    require(!coverage.covers(changed, first), "owner substitution was ignored");
    changed = known;
    changed.types = {SemanticType::Bool};
    require(!coverage.covers(changed, first), "type substitution was ignored");
    changed = known;
    changed.values = {CompileTimeValue::uint64(2)};
    noted.push_back(changed);
    require(!coverage.covers(changed, first),
            "late constant instance mutated frozen coverage");
    auto empty = NativeConstantCoverageTestAccess::make(first, {});
    require(!empty.covers(known, first), "unproved instance was covered");

    // The inventory itself must not treat a declaration-only body as present.
    HirConstantInstances inventory;
    inventory.note(hir, nullptr);
    auto omitted = hir;
    auto *row = const_cast<HirFunctionInstance *>(
        omitted.findFunctionInstance(hir.functionInstances().front().id));
    require(row != nullptr, "missing omitted-body control");
    if (row) {
      row->bodyOmitted = true;
      const auto missing = inventory.missingFrom(omitted);
      require(std::ranges::any_of(missing,
                                  [&](const auto &instance) {
                                    return instance.source ==
                                           decltype(instance.source)(
                                               row->source);
                                  }),
              "omitted HIR body counted as present constant coverage");
    }
  };
  auto source = Frontend(options).analyze(
      "constant.gti", "int one(){return 1;} int two(){return 2;} int "
                      "main(){return one()+two();}");
  require(observed && source.hirValid, "constant identity source failed");
  return failures;
}
