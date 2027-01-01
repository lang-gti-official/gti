// Changing a function's implementation leaves callers alone only when their
// complete input summary stays equal. Verification still checks the callee.
#include "../../src/compiler/mir_function_summary.h"
#include "../../src/compiler/mir_body_verification_key.h"
#include "gti/frontend.h"
#include "gti/mir_verification_cache.h"
#include "unit_test.h"
#include <algorithm>
#include <iostream>

GTI_UNIT_TEST(mir_function_summary) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  using namespace lang::mir_detail;

  MirFunctionInstance function;
  MirFunctionSummary input{.contract = function};
  if (!functionSummaryKey(input).empty())
    return 1;
  input.retention.emplace();
  const auto key = functionSummaryKey(input);
  if (key.empty())
    return 1;
  const auto changes = [&](auto mutate) {
    auto changed = function;
    MirFunctionSummary summary{.contract = changed};
    summary.retention.emplace();
    mutate(changed, summary);
    const auto result = functionSummaryKey(summary);
    return !result.empty() && result != key;
  };
  if (!changes([](auto &f, auto &) { f.returnType = SemanticType::Void; }) ||
      !changes([](auto &f, auto &) {
        f.parameterTypes.push_back(SemanticType::Void);
      }) ||
      !changes([](auto &f, auto &) { f.linkage = LanguageLinkage::C; }) ||
      !changes([](auto &f, auto &) { f.requiresUnsafe = true; }) ||
      !changes([](auto &f, auto &) { f.neverReturns = true; }) ||
      !changes([](auto &f, auto &) { f.tracksCaller = true; }) ||
      !changes([](auto &f, auto &) { f.mayRaiseDefinedFailure = false; }) ||
      !changes([](auto &f, auto &) {
        f.returnBorrowOrigin = BorrowOriginKind::Argument;
      }) ||
      !changes([](auto &f, auto &) { f.returnBorrowParameter = 1; }) ||
      !changes([](auto &f, auto &) {
        f.returnBorrowAccess = AccessMode::Mutable;
      }) ||
      !changes([](auto &f, auto &) { f.completeReturnBorrow.emplace(); }) ||
      !changes([](auto &f, auto &) {
        f.publishedTextFields.push_back({.field = 4});
      }) ||
      !changes([](auto &f, auto &) {
        f.effectSummary.argumentsEscape.push_back(true);
      }) ||
      !changes(
          [](auto &f, auto &) { f.effectSummary.receiverEscapes = true; }) ||
      !changes([](auto &f, auto &) {
        f.effectSummary.traits.maySynchronize = true;
      }) ||
      !changes([](auto &, auto &s) { s.copiedReferenceParameter = 0; }) ||
      !changes([](auto &, auto &s) { s.ownedContents.receiver = true; }) ||
      !changes(
          [](auto &, auto &s) { s.ownedContents.parameters.push_back(0); }) ||
      !changes([](auto &, auto &s) { s.retention->complete = true; }) ||
      !changes(
          [](auto &, auto &s) { s.retention->returnedOrigins.emplace(); }) ||
      !changes([](auto &, auto &s) {
        s.retention->formals[{.identity = 1, .packElement = 0}] = 0;
      }) ||
      !changes([](auto &, auto &s) {
        s.retention->effects.push_back({.source = {.identity = 2}});
      }) ||
      !changes([](auto &, auto &s) { s.storage.unknown = false; }) ||
      !changes([](auto &, auto &s) {
        s.storage.accesses.push_back({.symbol = 3});
      })) {
    std::cerr << "A callable contract change was absent from the summary.\n";
    return 1;
  }
  input.storage.accesses = {{.symbol = 1}, {.symbol = 2}};
  input.retention->returnedOrigins =
      std::vector<MirCarrierRoot>{{.identity = 1}, {.identity = 2}};
  const auto ordered = functionSummaryKey(input);
  std::swap(input.storage.accesses[0], input.storage.accesses[1]);
  std::swap(input.retention->returnedOrigins->front(),
            input.retention->returnedOrigins->back());
  if (ordered.empty() || ordered != functionSummaryKey(input))
    return 1;
  input.storage.accesses[0].access = AccessMode::Mutable;
  if (ordered == functionSummaryKey(input))
    return 1;

  std::string priorSummary, priorCaller, priorBody;
  for (const std::string leaf : {"11", "22", "10/n"}) {
    auto result =
        Frontend(FrontendOptions{})
            .analyze("summary.gti", "int leaf(int n) { return " + leaf +
                                        "; } int use(int n) { return leaf(n); "
                                        "} int main() { return use(5); }");
    if (!result.mirValid || !result.diagnostics.empty()) {
      for (const auto &d : result.diagnostics)
        std::cerr << d.message << '\n';
      return 1;
    }
    auto &program = result.mir;
    MirCarrierAnalysis analysis(program);
    const auto storage = functionStorageSummaries(program);
    std::string summary, caller, body;
    for (const auto &hir : result.hir.functionInstances()) {
      if (!hir.source)
        continue;
      const auto *target = program.findFunctionInstance(hir.id);
      if (!target || hir.id > storage.size())
        return 1;
      if (hir.source->name().lexeme == "leaf") {
        const auto facts = MirFunctionSummary::derive(*target, analysis,
                                                      storage[hir.id - 1], {});
        summary = functionSummaryKey(facts);
        body = functionBodyVerificationKey(target->body, &program, nullptr);
      } else if (hir.source->name().lexeme == "use") {
        caller = functionBodyVerificationKey(target->body, &program, nullptr);
      }
    }
    if (summary.empty() || caller.empty() || body.empty())
      return 1;
    if (!priorBody.empty()) {
      const bool different = leaf == "10/n";
      if (priorBody == body || (priorSummary != summary) != different ||
          (priorCaller != caller) != different) {
        std::cerr << "Unexpected change in summary or caller for " << leaf
                  << "\n";
        return 1;
      }
    }
    priorBody = body;
    priorSummary = summary;
    priorCaller = caller;
  }
  return 0;
}

GTI_UNIT_TEST(mir_recursive_component) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  // No user of the cycle, or independent function, should be retried.
  FrontendWorkMetrics work;
  FrontendOptions options;
  options.workMetrics = &work;
  options.mirVerificationCache = std::make_shared<MirVerificationCache>();
  auto result = Frontend(options).analyze(
      "cycle.gti",
      "int even(int n) { if (n == 0) { return 1; } return odd(n - 1); } "
      "int odd(int n) { if (n == 0) { return 0; } return even(n - 1); } "
      "int start(int n) { return even(n); } int other() { return 3; } "
      "int main() { return start(other()); }");
  const auto bodies = result.hir.functionInstances().size() + 1;
  if (!result.mirValid || !result.diagnostics.empty() ||
      work.mirRoundBodyLowerings != bodies + 2) {
    for (const auto &d : result.diagnostics)
      std::cerr << d.message << '\n';
    std::cerr << "Expected only two recursive retries, got "
              << work.mirRoundBodyLowerings << " lowerings for " << bodies
              << " bodies.\n";
    return 1;
  }
  return 0;
}

GTI_UNIT_TEST(mir_changed_return_supplier) {
  using namespace lang;
  FrontendOptions options;
  options.mirVerificationCache = std::make_shared<MirVerificationCache>();
  for (const bool escape : {false, true, false}) {
    auto source = std::string(escape ? "int&<b>" : "int&<a>") +
                  " select<lifetime a, lifetime b>(int&<a> keep, int&<b> temp) "
                  "{ return " +
                  (escape ? "temp" : "keep") +
                  "; } int& relay(int& keep) { int local = 42; return "
                  "select(keep, local); } int main() { return 0; }";
    auto result = Frontend(options).analyze("supplier.gti", source);
    if (escape ? !std::ranges::any_of(
                     result.diagnostics,
                     [](const auto &d) { return d.code == "GTI-S2017"; })
               : !result.mirValid || !result.diagnostics.empty()) {
      for (const auto &d : result.diagnostics)
        std::cerr << d.code << " " << d.message << '\n';
      return 1;
    }
  }
  return 0;
}
