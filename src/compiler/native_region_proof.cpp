#include "gti/native_region_proof.h"
#include "gti/mir_verifier.h"
#include "mir_native_verification.h"
#include "mir_storage_effects.h"
#include "mir_verification_support.h"

namespace lang {
std::unique_ptr<const mir_detail::NativeBorrowVerification>
NativeRegionProof::verificationContext() const {
  if (!sourceMir().requiresNativeBorrowProof())
    return {};
  return std::unique_ptr<const mir_detail::NativeBorrowVerification>(
      new mir_detail::NativeBorrowVerification());
}

MirVerificationResult NativeRegionProof::verifySource() const {
  const auto native = verificationContext();
  return mir_detail::verifyMirProgramWithVerifiedBodies(sourceMir(), nullptr,
                                                        nullptr, native.get());
}

MirVerificationResult NativeRegionProof::verifyOptimized(
    const MirProgram &optimized,
    const std::vector<MirTransformRecord> &transformations) const {
  const auto native = verificationContext();
  return mir_detail::verifyVerifiedMirOptimizationCoherence(
      sourceMir(), optimized, transformations, false, false, native.get());
}

std::unordered_set<HirFunctionInstanceId>
NativeRegionProof::functionsWithoutAmbientStorage(
    const MirProgram &program) const {
  const auto native = verificationContext();
  return lang::functionsWithoutAmbientStorage(program, native.get());
}

MirDebugAvailabilityBatch NativeRegionProof::queryDebugAvailability(
    const MirProgram &optimized, MirBodyAddress address,
    std::span<const MirDebugAvailabilityRequest> requests) const {
  const auto native = verificationContext();
  return mir_detail::queryMirDebugAvailability(optimized, address, requests,
                                               native.get());
}
} // namespace lang
