// Intermediate MIR verification rejects the same body edits and program-level
// contract changes as a full verification, with the same diagnostics.
#include "../../src/compiler/mir_verification_support.h"
#include "../lowered_program_test_support.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>

GTI_UNIT_TEST(mir_unchanged_body_verification) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  const FrontendResult frontend = Frontend().analyze(
      "reuse.gti",
      "int f(int n) { return n + 1; } int main() { return f(3); }");
  const MirProgram &input = frontend.mir;
  if (!frontend.canGenerateCode() || !gti_test::verifyMir(input).valid() ||
      input.functionInstances().size() != 2 ||
      !mir_detail::verifyMirProgramWithVerifiedBodies(input, &input).valid())
    return 1;

  const auto id = input.functionInstances().front().id;
  const MirBodyAddress address{MirBodyKind::Function, id};
  const auto rejectedLikeFull = [&](const MirProgram &candidate) {
    const auto full = gti_test::verifyMir(candidate);
    const auto edited =
        mir_detail::verifyMirProgramWithVerifiedBodies(candidate, &input);
    return !full.valid() &&
           std::ranges::equal(
               full.errors, edited.errors, [](const auto &a, const auto &b) {
                 return a.bodyKind == b.bodyKind && a.owner == b.owner &&
                        a.block == b.block && a.instruction == b.instruction &&
                        a.message == b.message && a.borrow == b.borrow;
               });
  };

  MirProgram changed = input;
  findMirBody(changed, address)->entry = 0;
  if (!rejectedLikeFull(changed)) {
    std::cerr << "missed a changed entry block\n";
    return 1;
  }

  changed = input;
  auto &debug = findMirBody(changed, address)->sourceDebug;
  debug.collection = SourceDebugCollection::CollectedLexicalV1;
  debug.tables.reset();
  if (!rejectedLikeFull(changed)) {
    std::cerr << "missed a change confined to debug tables\n";
    return 1;
  }

  changed = input;
  auto *callee =
      const_cast<MirFunctionInstance *>(changed.findFunctionInstance(id));
  callee->returnType = SemanticType::Void;
  if (!rejectedLikeFull(changed)) {
    std::cerr << "missed a program contract change with all bodies identical\n";
    return 1;
  }
  return 0;
}

GTI_UNIT_TEST(mir_optimizer_owns_verified_input) {
  gti_unit::useEarlierBorrowCheck(
      "MIR that the test edits, for which there is no native proof");

  using namespace lang;
  const auto frontend =
      Frontend().analyze("source.gti", "int main() { return 0; }");
  if (!frontend.canGenerateCode())
    return 1;
  auto optimize = [&](MirProgram input) {
    return OptimizationPipeline().run(
        OptimizationRequest{.hir = frontend.hir,
                            .mir = std::move(input),
                            .level = OptimizationLevel::O3});
  };
  MirProgram input = frontend.mir;
  const auto *functions = input.functionInstances().data();
  const auto accepted = optimize(std::move(input));
  if (!accepted.valid() || accepted.sourceMir() != frontend.mir ||
      accepted.sourceMir().functionInstances().data() != functions ||
      accepted.mir.functionInstances().data() == functions) {
    std::cerr
        << "optimizer must keep the submitted MIR as its immutable source\n";
    return 1;
  }

  MirProgram forged = frontend.mir;
  const auto address = MirBodyAddress{MirBodyKind::Function,
                                      forged.functionInstances().front().id};
  findMirBody(forged, address)->entry = 0;

  // Track ownership of a different, previously rejected program. The input
  // cache miss below must release it even when optimization exits on error.
  std::weak_ptr<const GenericValueExpression> obsolete;
  {
    auto previous = forged;
    auto expression = std::make_shared<GenericValueExpression>();
    obsolete = expression;
    auto &type = findMirBody(previous, address)->returnType;
    type.valueArguments.push_back({.expression = std::move(expression)});
    if (gti_test::verifyMir(previous).valid())
      return 1;
  }
  const auto cold = optimize(forged);
  if (!obsolete.expired()) {
    std::cerr << "optimizer retained an obsolete verifier snapshot\n";
    return 1;
  }
  const auto full = gti_test::verifyMir(forged);
  const auto cached = optimize(forged);
  const auto sameError = [](const auto &a, const auto &b) {
    return a.bodyKind == b.bodyKind && a.owner == b.owner &&
           a.block == b.block && a.instruction == b.instruction &&
           a.message == b.message && a.borrow == b.borrow;
  };
  if (full.valid() ||
      !std::ranges::equal(full.errors, cold.report.inputVerification.errors,
                          sameError) ||
      !std::ranges::equal(full.errors, cached.report.inputVerification.errors,
                          sameError) ||
      cold.mir != forged || cached.sourceMir() != forged)
    return 1;
  return 0;
}

namespace {
auto valueGenericFrontend() {
  return lang::Frontend().analyze(
      "transient.gti", "class Box<uint64_t N> { public: Box() = default; "
                       "int get() { return int(N); } }; "
                       "int main() { Box<3> box{}; mut int value = box.get(); "
                       "return value + 0; }");
}

// A concrete value has no deferred expression. A null alias preserves the
// exact value while making copies of this particular type observable.
std::weak_ptr<int> trackCopies(const lang::SemanticType &type) {
  if (type.valueArguments.size() != 1 || type.valueArguments.front().expression)
    throw std::logic_error("expected a concrete generic value");
  auto marker = std::make_shared<int>(0);
  std::weak_ptr<int> lifetime = marker;
  auto &value = const_cast<lang::SemanticType &>(type).valueArguments.front();
  value.expression = std::shared_ptr<const lang::GenericValueExpression>(
      std::move(marker), nullptr);
  return lifetime;
}
} // namespace

GTI_UNIT_TEST(mir_diagnostic_lowering_releases_program) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  std::weak_ptr<int> lifetime;
  {
    auto frontend = valueGenericFrontend();
    if (!frontend.canGenerateCode() ||
        frontend.hir.classInstances().size() != 1 ||
        !mir_detail::verifyMirOptimizationInput(frontend.mir).valid())
      return 1;
    lifetime = trackCopies(frontend.hir.classInstances().front().type);
    auto lowered = MirLowerer().lowerForDiagnostics(frontend.hir,
                                                    frontend.failureMetadata);
    if (!lowered.valid() || lowered.program != frontend.mir)
      return 1;
  }
  if (!lifetime.expired()) {
    std::cerr << "verifier retained the diagnostic-only program\n";
    return 1;
  }
  return 0;
}

GTI_UNIT_TEST(mir_native_admission_releases_verifier_snapshots) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  std::weak_ptr<int> lifetime;
  {
    auto frontend = valueGenericFrontend();
    if (!frontend.canGenerateCode())
      return 1;
    auto lowered = gti_test::lowerOptimizedProgram(frontend);
    if (lowered.mir().classInstances().size() != 1 ||
        !mir_detail::verifyMirOptimizationInput(lowered.mir()).valid())
      return 1;
    lifetime = trackCopies(lowered.mir().classInstances().front().type);
    std::vector<LoweredProgramIssue> issues;
    auto admitted = verifiedLoweredProgram(std::move(lowered), issues);
    if (!admitted || !issues.empty() || lifetime.expired())
      return 1;
  }
  if (!lifetime.expired()) {
    std::cerr << "verifier retained the program after backend admission\n";
    return 1;
  }
  return 0;
}

GTI_UNIT_TEST(mir_replay_releases_optimized_program) {
  gti_unit::useEarlierBorrowCheck(
      "MIR that the test edits, for which there is no native proof");

  using namespace lang;
  std::weak_ptr<int> lifetime;
  {
    auto frontend = valueGenericFrontend();
    if (!frontend.canGenerateCode())
      return 1;
    auto optimized = gti_test::optimizeProgram(frontend, OptimizationLevel::O3);
    if (optimized.mir == optimized.sourceMir() ||
        optimized.mir.classInstances().size() != 1 ||
        !mir_detail::verifyMirOptimizationInput(optimized.mir).valid()) {
      std::cerr << "expected an optimized program with a transformed body\n";
      return 1;
    }
    lifetime = trackCopies(optimized.mir.classInstances().front().type);
    const auto replay = gti_test::verifyMirRewrites(
        optimized.sourceMir(), optimized.mir, optimized.report.transformations);
    if (!replay.valid())
      return 1;
  }
  if (!lifetime.expired()) {
    std::cerr << "replay retained a copy of the optimized program\n";
    return 1;
  }
  return 0;
}
