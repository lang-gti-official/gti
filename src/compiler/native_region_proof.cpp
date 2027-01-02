#include "gti/native_region_proof.h"
#include "gti/mir_verifier.h"
#include "mir_storage_effects.h"
#include "mir_verification_support.h"

namespace lang {
MirVerificationResult NativeRegionProof::verifySource() const {
  return mir_detail::verifyMirProgramWithVerifiedBodies(sourceMir(), nullptr);
}

MirVerificationResult NativeRegionProof::verifyOptimized(
    const MirProgram &optimized,
    const std::vector<MirTransformRecord> &transformations) const {
  return mir_detail::verifyVerifiedMirOptimizationCoherence(
      sourceMir(), optimized, transformations, false, false);
}

std::unordered_set<HirFunctionInstanceId>
NativeRegionProof::functionsWithoutAmbientStorage(
    const MirProgram &program) const {
  return lang::functionsWithoutAmbientStorage(program);
}

MirDebugAvailabilityBatch NativeRegionProof::queryDebugAvailability(
    const MirProgram &optimized, MirBodyAddress address,
    std::span<const MirDebugAvailabilityRequest> requests) const {
  return lang::queryMirDebugAvailability(optimized, address, requests);
}
} // namespace lang
