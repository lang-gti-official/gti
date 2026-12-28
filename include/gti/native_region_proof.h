#pragma once

#include "gti/mir_source.h"
#include "gti/mir_verifier.h"
#include "gti/region_relations.h"

#include <utility>
#include <vector>

namespace lang {

class Frontend;
class OptimizationPipeline;

// A successful fresh judgment of one final frontend lowering transaction.
// Only Frontend can issue it, while the exact HIR and semantic provider used
// by that lowering are alive. Reports, providers and arbitrary MIR supplied
// by callers cannot construct this object. This checkpoint does not grant
// permission to omit any legacy check.
class NativeRegionProof {
public:
  [[nodiscard]] const MirProgram &sourceMir() const {
    return source_.program();
  }
  [[nodiscard]] const auto &relations() const { return relations_; }

  // Replay untrusted transformation claims from this exact owned source.
  // This check is independent of compiler-validation and caller check flags.
  [[nodiscard]] MirVerificationResult verifyOptimized(
      const MirProgram &optimized,
      const std::vector<MirTransformRecord> &transformations) const {
    return verifyMirOptimizationCoherence(sourceMir(), optimized,
                                          transformations);
  }

private:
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
