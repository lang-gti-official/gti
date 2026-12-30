// Verifies MIR in tests by the rules under which it was lowered.
//
// The public entry points refuse MIR that the native borrow judgment lowered,
// because only its proof answers for the lifetimes. A test of any other rule
// must not pass or fail for that reason alone.
#pragma once

#include "../src/compiler/mir_native_verification.h"
#include "../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"

#include <vector>

namespace lang {
struct MirNativeVerificationTestAccess {
  static MirLoweringResult
  lower(const HirProgram &hir, const FailureMetadata &metadata, int jobs = 1) {
    const mir_detail::NativeBorrowVerification native;
    MirLowerer lowerer;
    lowerer.nativeVerification = &native;
    lowerer.functionJobs = jobs;
    return lowerer.lower(hir, metadata);
  }
  static MirVerificationResult check(const MirProgram &program) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyMirProgramWithVerifiedBodies(program, nullptr,
                                                          nullptr, &native);
  }
  static MirVerificationResult check(const MirBody &body, std::size_t owner,
                                     const MirProgram &program,
                                     MirCarrierAnalysis *analysis = nullptr) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyMirBodyWithContext(body, owner, &program, analysis,
                                                nullptr, &native);
  }
  static MirVerificationResult
  check(const MirProgram &source, const MirProgram &optimized,
        const std::vector<MirTransformRecord> &records) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyVerifiedMirOptimizationCoherence(
        source, optimized, records, false, false, &native);
  }
};
} // namespace lang

namespace gti_test {
// Whether the compiler accepted the program. An analysis with an observer
// never gets the proof that code generation needs.
[[nodiscard]] inline bool accepted(const lang::FrontendResult &result) {
  return result.sourceValid && result.syntaxValid && result.semanticValid &&
         result.hirValid && result.failureMetadataValid && result.mirValid;
}

[[nodiscard]] inline lang::MirVerificationResult
verifyMir(const lang::MirProgram &program) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::check(program)
             : lang::verifyMirProgram(program);
}

[[nodiscard]] inline lang::MirVerificationResult
verifyMirRewrites(const lang::MirProgram &source,
                  const lang::MirProgram &optimized,
                  const std::vector<lang::MirTransformRecord> &records) {
  return source.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::check(source, optimized,
                                                            records)
             : lang::verifyMirOptimizationCoherence(source, optimized, records);
}
} // namespace gti_test
