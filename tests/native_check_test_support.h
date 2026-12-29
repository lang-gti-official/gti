#pragma once

// MIR verification for tests that must hold under either borrow checker.
//
// While GTI_NATIVE_BORROW_CHECK=1 the public entry points refuse every program
// with "requires native borrow proof authority". A test that expects a
// rejection would then pass whatever it forged, and one that expects success
// could never pass. These functions apply the rules that the compiler applies
// to such a program. They never stand in for its proof: a program that an
// analysis or the optimizer returned counts only with the proof it came with,
// and nothing here can make one.
//
// A MirProgram that a test edited has no proof. Its result says that its
// structure is valid, not that its lifetimes are.

#include "../src/compiler/mir_native_verification.h"
#include "../src/compiler/mir_storage_effects.h"
#include "../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verifier.h"
#include "gti/optimizer.h"

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang {
struct MirNativeVerificationTestAccess {
  static MirVerificationResult storage(const MirProgram &program) {
    const mir_detail::NativeBorrowVerification native;
    return verifyMirPersistentStorageEffects(program, &native);
  }
  static MirLoweringResult lower(const FrontendResult &source) {
    const mir_detail::NativeBorrowVerification native;
    MirLowerer lowerer;
    lowerer.nativeVerification = &native;
    lowerer.functionJobs = 4;
    return lowerer.lower(source.hir, source.failureMetadata);
  }
  static MirVerificationResult
  check(const MirProgram &program, const MirProgram *verifiedInput = nullptr) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyMirProgramWithVerifiedBodies(
        program, verifiedInput, nullptr, &native);
  }
  static MirVerificationResult check(const MirBody &body, std::size_t owner,
                                     const MirProgram &program,
                                     MirCarrierAnalysis *analysis = nullptr) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyMirBodyWithContext(body, owner, &program, analysis,
                                                nullptr, &native);
  }
  static MirVerificationResult
  coherence(const MirProgram &source, const MirProgram &optimized,
            const std::vector<MirTransformRecord> &records) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyVerifiedMirOptimizationCoherence(
        source, optimized, records, false, false, &native);
  }
};
} // namespace lang

namespace gti_test {

// For a test that observes a valid program through the callbacks of
// FrontendOptions. No analysis with a callback can admit a program, so while
// enforcing is on the program first has to be admitted without them. That
// result, or the refusal, is what the caller gets.
[[nodiscard]] inline lang::FrontendResult
analyzeAdmitted(const lang::FrontendOptions &options,
                const std::filesystem::path &path, const std::string &source,
                const std::vector<std::filesystem::path> &preludes,
                const std::unordered_map<std::string, std::string> &openFiles,
                const std::vector<std::filesystem::path> &libraries) {
  const auto analyze = [&](const lang::FrontendOptions &chosen) {
    return lang::Frontend(chosen).analyze(path, source, preludes, openFiles,
                                          libraries);
  };
  constexpr const char *check = "GTI_NATIVE_BORROW_CHECK";
  const char *const asked = std::getenv(check);
  const std::string saved = asked ? asked : "";
  if (saved != "1")
    return analyze(options);
  lang::FrontendOptions admitting = options;
  admitting.inspectMir = {};
  admitting.inspectSemantics = {};
  lang::FrontendResult admitted = analyze(admitting);
  if (!admitted.canGenerateCode())
    return admitted;
  setenv(check, "0", 1);
  lang::FrontendResult observed = analyze(options);
  setenv(check, saved.c_str(), 1);
  if (observed.canGenerateCode())
    return admitted;
  return observed;
}

[[nodiscard]] inline lang::MirVerificationResult
verifyMirProgram(const lang::MirProgram &program) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::check(program)
             : lang::verifyMirProgram(program);
}

// The public verifier refuses the program if it needs a proof and has none.
[[nodiscard]] inline lang::MirVerificationResult
verifyMirProgram(const lang::FrontendResult &analyzed) {
  return analyzed.nativeRegionProof() ? gti_test::verifyMirProgram(analyzed.mir)
                                      : lang::verifyMirProgram(analyzed.mir);
}
[[nodiscard]] inline lang::MirVerificationResult
verifyMirProgram(const lang::OptimizedProgram &optimized) {
  return optimized.nativeRegionProof()
             ? gti_test::verifyMirProgram(optimized.mir)
             : lang::verifyMirProgram(optimized.mir);
}

[[nodiscard]] inline lang::MirVerificationResult
verifyMirBody(const lang::MirBody &body, std::size_t owner = 0,
              std::nullptr_t = nullptr,
              const lang::MirProgram *program = nullptr) {
  return program && program->requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::check(body, owner,
                                                            *program)
             : lang::verifyMirBody(body, owner, nullptr, program);
}

[[nodiscard]] inline lang::MirVerificationResult verifyMirOptimizationCoherence(
    const lang::MirProgram &source, const lang::MirProgram &optimized,
    const std::vector<lang::MirTransformRecord> &records) {
  return source.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::coherence(
                   source, optimized, records)
             : lang::verifyMirOptimizationCoherence(source, optimized, records);
}

[[nodiscard]] inline lang::MirVerificationResult
verifyMirProgramWithVerifiedBodies(const lang::MirProgram &program,
                                   const lang::MirProgram *verifiedInput) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::check(program,
                                                            verifiedInput)
             : lang::mir_detail::verifyMirProgramWithVerifiedBodies(
                   program, verifiedInput);
}

[[nodiscard]] inline lang::MirVerificationResult
verifyMirPersistentStorageEffects(const lang::MirProgram &program) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::storage(program)
             : lang::verifyMirPersistentStorageEffects(program);
}

// Lowers an analyzed program again, as its own analysis did. The relations of
// each body are the check's result, not the lowering's, so they are copied.
[[nodiscard]] inline lang::MirLoweringResult
lowerMir(const lang::FrontendResult &source) {
  if (!source.mir.requiresNativeBorrowProof())
    return lang::MirLowerer().lower(source.hir, source.failureMetadata);
  auto result = lang::MirNativeVerificationTestAccess::lower(source);
  for (const auto address : lang::enumerateMirBodyAddresses(result.program))
    if (const auto *row = source.mir.regionRelations(address))
      result.program.recordRegionRelations(address, *row);
  return result;
}

// The program that constant evaluation runs. The compiler lowers it apart from
// the one it proves, and the ordinary verifier checks it under either checker.
[[nodiscard]] inline lang::MirProgram
constantMir(const lang::FrontendResult &source) {
  if (!source.mir.requiresNativeBorrowProof())
    return source.mir;
  auto lowered = lang::MirLowerer().lowerForDiagnostics(source.hir,
                                                        source.failureMetadata);
  return lowered.valid() ? std::move(lowered.program) : lang::MirProgram{};
}

// A native verification keeps no snapshot, as in the optimizer.
[[nodiscard]] inline lang::MirVerificationResult
verifyMirOptimizationInput(const lang::MirProgram &program) {
  return program.requiresNativeBorrowProof()
             ? lang::MirNativeVerificationTestAccess::check(program)
             : lang::mir_detail::verifyMirOptimizationInput(program);
}

} // namespace gti_test
