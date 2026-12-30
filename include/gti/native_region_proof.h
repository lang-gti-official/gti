#pragma once

#include "gti/mir_source.h"
#include "gti/mir_verifier.h"
#include "gti/region_relations.h"

#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {
namespace mir_detail {
class NativeBorrowVerification;
}

class Frontend;
class OptimizationPipeline;

// A successful fresh judgment of one final frontend lowering transaction.
// Only Frontend can issue it, while the exact HIR and semantic provider used
// by that lowering are alive. Reports, providers and arbitrary MIR supplied
// by callers cannot construct this object. Only the explicitly selected
// native policy may omit its owned legacy caller-store rule.
class NativeRegionProof {
public:
  [[nodiscard]] const MirProgram &sourceMir() const {
    return source_.program();
  }
  [[nodiscard]] const auto &relations() const { return relations_; }

  // Verifies the program that the check judged, before any transformation.
  [[nodiscard]] MirVerificationResult verifySource() const;
  // Replay untrusted transformation claims from this exact owned source.
  // This check is independent of compiler-validation and caller check flags.
  [[nodiscard]] MirVerificationResult
  verifyOptimized(const MirProgram &optimized,
                  const std::vector<MirTransformRecord> &transformations) const;

  // The functions of `program` that certainly touch no global storage, for
  // what a compiled library says of its exports.
  [[nodiscard]] std::unordered_set<HirFunctionInstanceId>
  functionsWithoutAmbientStorage(const MirProgram &program) const;

  // Which locals a debugger can read in a program that verifyOptimized accepts.
  [[nodiscard]] MirDebugAvailabilityBatch queryDebugAvailability(
      const MirProgram &optimized, MirBodyAddress address,
      std::span<const MirDebugAvailabilityRequest> requests) const;

private:
  [[nodiscard]] std::unique_ptr<const mir_detail::NativeBorrowVerification>
  verificationContext() const;

  NativeRegionProof(
      MirSource source,
      std::vector<std::pair<MirBodyAddress, RegionRelations>> rows)
      : source_(std::move(source)), relations_(std::move(rows)) {}
  MirSource source_;
  std::vector<std::pair<MirBodyAddress, RegionRelations>> relations_;
  friend class Frontend;
  friend class OptimizationPipeline;
};

} // namespace lang
