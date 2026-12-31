// Verifies MIR in tests by the rules under which it was lowered.
//
// The public entry points refuse MIR that the native borrow judgment lowered,
// because only its proof answers for the lifetimes. A test of any other rule
// must not pass or fail for that reason alone.
#pragma once

#include "../src/compiler/mir_native_verification.h"
#include "../src/compiler/mir_verification_queries.h"
#include "../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/mir_editor.h"
#include "gti/mir_lowering.h"
#include "gti/optimization/pass.h"

#include <span>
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
  static MirEditResult apply(MirEditor &editor,
                             MirBodyAnalysisManager &analyses) {
    const mir_detail::NativeBorrowVerification native;
    analyses.nativeVerification = &native;
    auto result = editor.apply(analyses);
    analyses.nativeVerification = nullptr;
    return result;
  }
  static MirDebugAvailabilityBatch
  query(const MirProgram &program, MirBodyAddress address,
        std::span<const MirDebugAvailabilityRequest> requests) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::queryMirDebugAvailability(program, address, requests,
                                                 &native);
  }
  static mir_detail::MirExistingPlaceQueryBatch
  query(const MirProgram &program, MirBodyAddress address,
        std::span<const mir_detail::MirExistingPlaceQuery> requests) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyMirBodyWithPlaceQueries(program, address, requests,
                                                     &native);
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

// The analysis whose loan records a test reads and damages. The program itself
// is judged as every program is, and a refusal is what the test then gets.
// Lowering for the lifetime check leaves out records that only the earlier
// checker compares, so they have to come from an analysis with that one. This
// is for loans only: a wrong instruction, place or type is refused under both.
template <class Analyze>
[[nodiscard]] lang::FrontendResult
earlierRecords(const Analyze &analyze, lang::FrontendOptions options = {}) {
  auto result = analyze(options);
  if (!options.borrowCheck.enforce || !result.canGenerateCode())
    return result;
  options.borrowCheck.enforce = false;
  return analyze(options);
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

// Applies the queued edits of `program`. Without this, an edit of natively
// lowered MIR is refused whatever it changes, so a test that expects a refusal
// would show nothing.
[[nodiscard]] inline lang::MirEditResult
applyEdits(lang::MirEditor &editor, const lang::MirProgram &program,
           lang::MirBodyAnalysisManager &analyses) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::apply(editor, analyses)
             : editor.apply(analyses);
}

[[nodiscard]] inline lang::MirEditResult
applyEdits(lang::MirEditor &editor, const lang::MirProgram &program) {
  if (!program.requiresNativeBorrowProof())
    return editor.apply();
  lang::MirBodyAnalysisManager analyses;
  return lang::MirNativeVerificationTestAccess::apply(editor, analyses);
}

[[nodiscard]] inline lang::MirDebugAvailabilityBatch queryDebugAvailability(
    const lang::MirProgram &program, lang::MirBodyAddress address,
    std::span<const lang::MirDebugAvailabilityRequest> requests) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::query(program, address,
                                                            requests)
             : lang::queryMirDebugAvailability(program, address, requests);
}

[[nodiscard]] inline lang::mir_detail::MirExistingPlaceQueryBatch
queryPlaces(const lang::MirProgram &program, lang::MirBodyAddress address,
            std::span<const lang::mir_detail::MirExistingPlaceQuery> requests) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::query(program, address,
                                                            requests)
             : lang::mir_detail::verifyMirBodyWithPlaceQueries(program, address,
                                                               requests);
}
} // namespace gti_test
