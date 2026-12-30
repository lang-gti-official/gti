// Pending native authority cannot be replaced by flags or legacy receipts.
#include "../../src/compiler/mir_carrier_flow.h"
#include "../../src/compiler/mir_staged_program_codec.h"
#include "../../src/compiler/mir_storage_effects.h"
#include "../../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/mir_constant_evaluator.h"
#include "gti/mir_verifier.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>

namespace lang {
struct MirNativePolicyTestAccess {
  static void requireProof(MirProgram &program) {
    program.nativeBorrowProofRequired_ = true;
  }
};
} // namespace lang

GTI_UNIT_TEST(native_pending_authority) {
  gti_unit::useEarlierBorrowCheck("both checks, chosen by its own options");

  using namespace lang;
  int failures = 0;
  const auto require = [&](bool value, const char *why) {
    if (!value) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  auto frontend = Frontend().analyze(
      "pending.gti",
      "constexpr int value(){return 0;} int main(){return value();}");
  require(frontend.canGenerateCode(), "legacy control did not compile");
  if (!frontend.canGenerateCode())
    return failures;
  HirFunctionInstanceId root = 0;
  for (const auto &function : frontend.hir.functionInstances())
    if (function.source && function.source->name().lexeme == "value")
      root = function.id;
  require(root != 0, "constant control has no concrete value instance");
  if (!root)
    return failures;
  const MirBodyAddress address{MirBodyKind::Function, root};
  const auto legacy = frontend.mir;
  require(verifyMirProgram(legacy).valid(),
          "legacy verification control failed");
  require(evaluateMirConstantFunction(legacy, root, {}).value.has_value(),
          "legacy constant control did not execute");
  const auto encoded =
      mir_detail::StagedProgramCodec::encode(legacy, frontend.semantics, {});
  require(!encoded.empty(), "legacy staged encoding control failed");

  auto pending = legacy;
  MirNativePolicyTestAccess::requireProof(pending);
  require(pending.valid() && pending != legacy,
          "pending marker did not participate in exact MIR identity");
  require(!verifyMirProgram(pending).valid(),
          "legacy cached program success admitted pending native authority");
  require(!mir_detail::verifyMirOptimizationInput(pending).valid() &&
              !mir_detail::verifyMirProgramWithVerifiedBodies(pending, &legacy)
                   .valid(),
          "internal verifier bypass accepted pending native authority");
  require(!mir_detail::verifyVerifiedMirOptimizationCoherence(pending, pending,
                                                              {}, true, true)
               .valid(),
          "coherence hints accepted pending native authority");
  const auto *body = findMirBody(pending, address);
  require(body && !verifyMirBody(*body, root, nullptr, &pending).valid(),
          "program-aware body verifier accepted pending authority");
  MirCarrierAnalysis analysis(pending);
  require(body && !verifyMirBody(*body, root, analysis).valid(),
          "carrier-analysis overload accepted pending authority");
  require(body && !verifyMirPersistentStorageLoanFlow(*body, root, {}, nullptr,
                                                      nullptr, {}, &pending,
                                                      &analysis)
                       .valid(),
          "partial loan verification accepted pending native authority");
  require(verifyMirProgram(legacy).valid(),
          "pending failure contaminated ordinary legacy receipts");

  const auto constant = evaluateMirConstantFunction(pending, root, {});
  require(!constant.value &&
              constant.failure != ConstantEvaluationFailure::None &&
              constant.detail.find("native borrow proof") != std::string::npos,
          "constant execution accepted pending native authority");
  require(
      mir_detail::StagedProgramCodec::encode(pending, frontend.semantics, {})
          .empty(),
      "staged serialization erased pending native authority");

  auto optimized = OptimizationPipeline().run(
      {.hir = frontend.hir, .mir = pending, .options = {.verifyMir = false}});
  require(!optimized.valid(),
          "disabled optimizer validation admitted a missing native proof");

  const char *validation = std::getenv("GTI_COMPILER_VALIDATION");
  const bool hadValidation = validation != nullptr;
  const std::string savedValidation = validation ? validation : "";
  setenv("GTI_COMPILER_VALIDATION", "0", 1);
  auto refused = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, pending, pending, {},
      TargetInfo::host(), {true, true, true});
  require(!refused.valid(), "verified hints admitted pending native authority");
  auto lowered = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, legacy, legacy, {},
      TargetInfo::host(), {true, true, true});
  require(lowered.valid(), "legacy lowering control failed");
  if (lowered.program) {
    MirNativePolicyTestAccess::requireProof(
        const_cast<MirProgram &>(lowered.program->mir()));
    std::vector<LoweredProgramIssue> issues;
    auto admitted = verifiedLoweredProgram(std::move(*lowered.program), issues);
    require(!admitted &&
                std::ranges::any_of(
                    issues,
                    [](const auto &e) {
                      return e.detail.find("requires native borrow proof") !=
                             std::string::npos;
                    }),
            "immutable backend admission ignored missing native authority");
  }
  if (hadValidation)
    setenv("GTI_COMPILER_VALIDATION", savedValidation.c_str(), 1);
  else
    unsetenv("GTI_COMPILER_VALIDATION");

  frontend.mir = pending;
  require(!frontend.canGenerateCode(),
          "frontend success flags concealed pending native authority");
  return failures;
}
