// Comparison continuation retains every supplier and the exact selected call.
#include "../../src/compiler/semantic_comparison_suppliers.h"
#include "gti/frontend.h"
#include "unit_test.h"

#include <iostream>
#include <memory>
#include <utility>

using namespace lang;

GTI_UNIT_TEST(region_comparison_supplier_receipts) {
  ExprList arguments;
  arguments.push_back(std::make_unique<Variable>(Token{}));
  arguments.push_back(std::make_unique<Variable>(Token{}));
  Call call(std::make_unique<Variable>(Token{}), {}, Token{},
            std::move(arguments));
  Variable unrelated(Token{});
  detail::ComparisonCallSuppliers checked;
  checked.call = &call;
  checked.snapshot = 1;
  checked.selection.function = 10;
  checked.selection.returnType = SemanticType::referenceTo(SemanticType::Int32);
  checked.selection.parameterTypes = {checked.selection.returnType,
                                      checked.selection.returnType};
  checked.selection.borrowOrigin = BorrowOriginKind::Argument;
  checked.selection.borrowArgument = 0;
  checked.selection.borrowArguments = {0, 1};
  checked.selection.borrowFields = {{.resultFields = {20},
                                     .origin = BorrowOriginKind::Argument,
                                     .parameter = 0},
                                    {.resultFields = {21},
                                     .origin = BorrowOriginKind::Argument,
                                     .parameter = 1}};
  for (const auto &argument : call.arguments())
    checked.arguments.push_back({argument.get(), SemanticType::Int32,
                                 ValueCategory::Place, AccessMode::ReadOnly});
  int failures = 0;
  const auto expect = [&](const char *name, const auto &candidate, bool wanted,
                          bool inProgress = false) {
    if (detail::comparisonSupplierReceiptMatches(checked, candidate,
                                                 inProgress) != wanted) {
      std::cerr << name << '\n';
      ++failures;
    }
  };
  expect("both suppliers", checked, true);
  const auto mutate = [&](const char *name, auto change) {
    auto changed = checked;
    change(changed);
    expect(name, changed, false);
  };
  mutate("second argument missing", [](auto &v) { v.arguments.pop_back(); });
  mutate("second supplier omitted", [](auto &v) {
    v.selection.borrowArguments.pop_back();
    v.selection.borrowFields.pop_back();
  });
  mutate("equal typed actuals swapped",
         [](auto &v) { std::swap(v.arguments[0], v.arguments[1]); });
  mutate("coherent supplier substitution", [](auto &v) {
    std::swap(v.arguments[0], v.arguments[1]);
    v.selection.borrowArgument = 1;
    v.selection.borrowFields[0].parameter = 1;
    v.selection.borrowFields[1].parameter = 0;
  });
  mutate("same expression rebound", [](auto &v) { ++v.arguments[1].symbol; });
  mutate("same expression place changed",
         [](auto &v) { v.arguments[1].place = PlaceKey{.root = 91}; });
  mutate("selected target changed", [](auto &v) { ++v.selection.function; });
  mutate("selected pointer target changed",
         [](auto &v) { v.selection.functionPointerFunction = 12; });
  mutate("provisional requirement",
         [](auto &v) { v.selection.provisionalRequirement = true; });
  mutate("provisional text relay",
         [](auto &v) { v.selection.provisionalTextRelays = true; });
  mutate("no normal borrow result",
         [](auto &v) { v.selection.noNormalBorrowResult = true; });
  mutate("different snapshot", [](auto &v) { ++v.snapshot; });
  expect("reentrant target", checked, false, true);
  checked.selection.borrowOrigin = BorrowOriginKind::Receiver;
  checked.receiver = {call.callee().get(), SemanticType::classType(10),
                      ValueCategory::Place, AccessMode::ReadOnly};
  expect("exact receiver", checked, true);
  mutate("same typed unrelated receiver",
         [&](auto &v) { v.receiver.expression = &unrelated; });
  // Two text fields have the same type: the owning field/payload identity is
  // nevertheless part of the selected return relay. Exercise the exact
  // operator projection used by production, as well as ordinary receipts.
  ResolvedOperatorInfo text;
  text.returnType = SemanticType::referenceTo(SemanticType::StringView);
  text.parameterTypes = {text.returnType, text.returnType};
  text.borrowOrigin = BorrowOriginKind::Argument;
  text.returnedTextReference = OwnerlessTextField{
      .receiver = false, .parameter = 0, .field = 81, .payload = 82};
  checked.selection = detail::comparisonOperatorSupplierSelection(text);
  if (checked.selection.returnedTextReference != text.returnedTextReference)
    return failures + 1;
  expect("exact returned text owner", checked, true);
  mutate("same type text owner field substituted",
         [](auto &v) { ++v.selection.returnedTextReference->field; });
  mutate("same type text owner payload substituted",
         [](auto &v) { ++v.selection.returnedTextReference->payload; });
  mutate("text owner receiver substituted",
         [](auto &v) { v.selection.returnedTextReference->receiver = true; });
  mutate("text owner parameter substituted",
         [](auto &v) { v.selection.returnedTextReference->parameter = 1; });
  mutate("text owner relay omitted",
         [](auto &v) { v.selection.returnedTextReference.reset(); });
  auto changedOperator = text;
  changedOperator.returnedTextReference->field = 83;
  auto changed = checked;
  changed.selection =
      detail::comparisonOperatorSupplierSelection(changedOperator);
  expect("operator text owner substituted", changed, false);
  checked.selection.borrowOrigin = BorrowOriginKind::Global;
  checked.selection.borrowPlace = BorrowOriginPlace{.root = 70};
  expect("exact global", checked, true);
  mutate("different global", [](auto &v) { ++v.selection.borrowPlace->root; });
  return failures;
}

GTI_UNIT_TEST(region_comparison_constructor_supplier_inventory) {
  ConstructorDecl declaration({}, Token{}, {}, {}, {}, {}, {}, nullptr);
  ResolvedConstructionInfo selected;
  selected.constructor = 9;
  selected.constructedType = SemanticType::classType(30);
  selected.declaration = &declaration;
  selected.parameterTypes = {SemanticType::referenceTo(SemanticType::Int32),
                             SemanticType::referenceTo(SemanticType::Bool)};
  selected.borrowOrigin = BorrowOriginKind::Argument;
  selected.borrowArgument = 0;
  ConstructorInfo target;
  target.id = selected.constructor;
  target.owner = 30;
  target.declaration = &declaration;
  target.borrowParameter = 0;
  target.parameterTypes = selected.parameterTypes;
  const auto accepts = [&](const auto &v, bool inProgress = false) {
    return detail::comparisonSingleConstructionSupplier(v, target, inProgress);
  };
  if (!accepts(selected) || accepts(selected, true))
    return 1;
  target.parameterTypes.clear();
  if (accepts(selected))
    return 8;
  target.parameterTypes = selected.parameterTypes;
  std::swap(target.parameterTypes[0], target.parameterTypes[1]);
  if (accepts(selected))
    return 9;
  target.parameterTypes = selected.parameterTypes;
  auto missing = selected;
  missing.parameterTypes.pop_back();
  if (accepts(missing))
    return 10;
  missing = selected;
  std::swap(missing.parameterTypes[0], missing.parameterTypes[1]);
  if (accepts(missing))
    return 11;
  missing = selected;
  missing.borrowArguments = {0, 1};
  if (accepts(missing))
    return 2;
  selected.borrowFields = {{.resultFields = {20},
                            .origin = BorrowOriginKind::Argument,
                            .parameter = 0}};
  if (accepts(selected)) // A field mapping without the canonical contract.
    return 3;
  target.completeBorrow =
      FunctionBorrowDependencySummary{.dependencies = selected.borrowFields};
  if (!accepts(selected))
    return 4;
  missing = selected;
  missing.borrowFields.clear();
  if (accepts(missing))
    return 5;
  missing = selected;
  missing.borrowFields[0].parameter = 1;
  if (accepts(missing))
    return 6;
  target.completeBorrow->dependencies = missing.borrowFields;
  if (accepts(missing)) // Coherent field substitution still names input 2.
    return 7;
  return 0;
}

// These source controls exercise receipt issuance at the real call producer.
// The full region_check / region_check_report sets remain required companions.
GTI_UNIT_TEST(region_comparison_call_supplier_sources) {
  int failures = 0;
  const auto check = [&](const char *name, const char *source, bool marked) {
    FrontendOptions options;
    options.stopAfter = FrontendPhase::Semantics;
    options.inspectSemantics = [](SemanticVisitor &, const FrontendResult &) {};
    options.overlook = [](const Diagnostic &) { return false; };
    const auto result = Frontend(options).analyze(name, source);
    FrontendOptions ordinaryOptions;
    ordinaryOptions.stopAfter = FrontendPhase::Semantics;
    const auto ordinary = Frontend(ordinaryOptions).analyze(name, source);
    auto normalized = result.diagnostics;
    auto expected = ordinary.diagnostics;
    for (auto &diagnostic : normalized)
      diagnostic.continuation = DiagnosticContinuation::RequiresStructure;
    for (auto &diagnostic : expected)
      diagnostic.continuation = DiagnosticContinuation::RequiresStructure;
    if (normalized != expected ||
        result.semanticValid != ordinary.semanticValid) {
      std::cerr << name
                << ": comparison evidence changed ordinary diagnostics\n";
      ++failures;
    }
    for (const auto &diagnostic : ordinary.diagnostics)
      if (diagnostic.continuation ==
          DiagnosticContinuation::BorrowConstraintOnly) {
        std::cerr << name
                  << ": call proof was recorded without an inspection filter\n";
        ++failures;
      }
    bool found = false;
    for (const auto &diagnostic : result.diagnostics)
      if (diagnostic.code == "GTI-S2017" || diagnostic.code == "GTI-S2045")
        found |= diagnostic.continuation ==
                 DiagnosticContinuation::BorrowConstraintOnly;
    if (found != marked) {
      std::cerr << name << ": wrong continuation admission\n";
      ++failures;
    }
  };
  check("direct-supplier.gti", R"(
int&<a> first<lifetime a, lifetime b>(int&<a> x, int&<b> y) { return x; }
int& escaped() { int x = 1; int y = 2; return first(x, y); }
int main() { return 0; }
)",
        true);
  check("missing-supplier.gti", R"(
int&<a> first<lifetime a, lifetime b>(int&<a> x, int&<b> y) { return x; }
int& escaped() { int x = 1; return first(x); }
int main() { return 0; }
)",
        false);
  check("reentrant-supplier.gti", R"(
int& escaped() { return escaped(); }
int main() { return 0; }
)",
        false);
  return failures;
}

GTI_UNIT_TEST(region_comparison_consuming_body_settlement) {
  const auto check = [](const char *name, const char *source, bool complete) {
    FrontendOptions options;
    options.stopAfter = FrontendPhase::Semantics;
    options.inspectSemantics = [](SemanticVisitor &, const FrontendResult &) {};
    unsigned offered = 0;
    options.overlook = [&](const Diagnostic &diagnostic) {
      offered += diagnostic.code == "GTI-S2022";
      return false;
    };
    auto result = Frontend(options).analyze(name, source);
    unsigned refusals = 0;
    for (const auto &error : result.diagnostics)
      if (error.code == "GTI-S2022")
        ++refusals;
    if (refusals == 1 && offered == unsigned(complete))
      return 0;
    std::cerr << name << " refusals=" << refusals << " offered=" << offered
              << '\n';
    for (const auto &error : result.diagnostics)
      std::cerr << error.code << " " << error.message << '\n';
    return 1;
  };
  return check("concrete.gti", R"(
struct Holder {
  int value;
  int& take() && { return this.value; }
};
int main() { return 0; }
)",
               true) +
         check("deferred.gti", R"(
struct Holder {
  int value;
  int& take<uint64_t N>() && {
    if constexpr (N == 0) { return this.value; }
    else { return this.value; }
  }
};
int main() { return 0; }
)",
               false);
}
