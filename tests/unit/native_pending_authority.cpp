// What runs or builds a program needs the proof of the lifetime check. The
// program itself says so, and no flag of a caller replaces the proof.
#include "../../src/compiler/mir_staged_program_codec.h"
#include "../mir_proof_mark.h"
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/mir_verifier.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

GTI_UNIT_TEST(native_pending_authority) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool value, const char *why) {
    if (!value) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  const auto says = [](const auto &issues, std::string_view text) {
    return std::ranges::any_of(issues, [&](const auto &issue) {
      return issue.detail.find(text) != std::string::npos;
    });
  };
  auto frontend = Frontend().analyze(
      "pending.gti",
      "constexpr int value(){return 0;} int main(){return value();}");
  const auto proof = frontend.nativeRegionProof();
  require(frontend.canGenerateCode() && proof, "the program has no proof");
  if (!frontend.canGenerateCode() || !proof)
    return failures;
  HirFunctionInstanceId root = 0;
  for (const auto &function : frontend.hir.functionInstances())
    if (function.source && function.source->name().lexeme == "value")
      root = function.id;
  require(root != 0, "the constant function has no instance");
  if (!root)
    return failures;
  const MirProgram pending = frontend.mir;
  require(pending.requiresNativeBorrowProof() &&
              verifyMirProgram(pending).valid(),
          "the lowerer made a program that needs no proof");
  // The same program without the mark, which only a test can make. It is the
  // control: nothing but the missing proof stops the other one.
  const MirProgram unmarked = gti_test::needingNoProof(pending);
  require(unmarked != pending, "the mark is no part of the program");

  // 1. The constant evaluator.
  require(evaluateMirConstantFunction(unmarked, root, {}).value.has_value(),
          "the control constant does not run");
  const auto constant = evaluateMirConstantFunction(pending, root, {});
  require(!constant.value &&
              constant.failure != ConstantEvaluationFailure::None &&
              constant.detail.find("native borrow proof") != std::string::npos,
          "a constant ran without the proof");
  require(
      mir_detail::StagedProgramCodec::encode(pending, frontend.semantics, {})
          .empty(),
      "a saved program lost the mark");

  // 2. The optimizer.
  const auto optimize = [&](const auto &given) {
    return OptimizationPipeline().run({.hir = frontend.hir,
                                       .mir = pending,
                                       .options = {.verifyMir = false},
                                       .nativeProof = given});
  };
  require(optimize(proof).valid(), "the control does not optimize");
  require(!optimize(decltype(frontend.nativeRegionProof()){}).valid(),
          "the optimizer took a program without the proof");

  // 3. The builder of lowered programs, whatever its caller claims.
  const char *validation = std::getenv("GTI_COMPILER_VALIDATION");
  const bool hadValidation = validation != nullptr;
  const std::string savedValidation = validation ? validation : "";
  setenv("GTI_COMPILER_VALIDATION", "0", 1);
  const LoweredProgramVerifiedInputs claimed{true, true, true};
  const auto refused = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, pending, pending, {},
      TargetInfo::host(), claimed);
  require(!refused.valid() && says(refused.issues, "native borrow proof"),
          "a program was lowered without the proof");
  require(LoweredProgramBuilder()
              .build(frontend.program, frontend.semantics, frontend.hir,
                     pending, pending, {}, TargetInfo::host(), claimed, proof)
              .valid(),
          "the control does not lower");

  // 4. The admission to a backend, for a lowered program that got its mark
  // after the builder.
  auto lowered = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, unmarked, unmarked,
      {}, TargetInfo::host(), claimed);
  require(lowered.valid(), "the unmarked control does not lower");
  if (lowered.program) {
    MirNativePolicyTestAccess::setProofRequired(
        const_cast<MirProgram &>(lowered.program->mir()), true);
    std::vector<LoweredProgramIssue> issues;
    const auto admitted =
        verifiedLoweredProgram(std::move(*lowered.program), issues);
    require(!admitted && says(issues, "requires native borrow proof"),
            "a backend got a program without the proof");
  }
  if (hadValidation)
    setenv("GTI_COMPILER_VALIDATION", savedValidation.c_str(), 1);
  else
    unsetenv("GTI_COMPILER_VALIDATION");

  // A result that holds the proof of one analysis and the MIR of another.
  auto other = Frontend().analyze("other.gti", "int main(){return 0;}");
  require(other.canGenerateCode(), "the second program does not compile");
  const auto mixed = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, pending, pending, {},
      TargetInfo::host(), {}, other.nativeRegionProof());
  require(!mixed.valid(), "the proof of another program was taken");
  return failures;
}
