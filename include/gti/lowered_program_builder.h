#pragma once

#include "gti/lowered_program.h"

#include <optional>
#include <vector>

namespace lang {

class HirProgram;
class Program;
class SemanticModel;
class NativeRegionProof;

struct LoweredProgramBuild {
  std::optional<LoweredProgram> program;
  std::vector<LoweredProgramIssue> issues;

  [[nodiscard]] bool valid() const {
    return program.has_value() && issues.empty();
  }
};

// Checks the caller has already run on exactly the programs and records it
// passes to build(). Verification depends only on program content, so the
// builder skips only that repeated check (see mir_detail::verifyVerified*);
// every other verification and every result is unchanged. The driver passes
// the optimization pipeline's own input verification and output coherence
// results. Outside GTI_COMPILER_VALIDATION it relies on the frontend's
// verification of the source MIR and does not re-check the optimizer's work.
// Tests and other callers leave all false and verify everything.
struct LoweredProgramVerifiedInputs {
  bool sourceMirVerified = false;
  bool optimizedMirVerified = false;
  bool optimizationCoherenceVerified = false;
};

class LoweredProgramBuilder final {
public:
  [[nodiscard]] LoweredProgramBuild
  build(const Program &program, const SemanticModel &semantics,
        const HirProgram &hir, const MirProgram &sourceMir,
        const MirProgram &optimizedMir,
        const std::vector<MirTransformRecord> &transformations,
        const TargetInfo &target, LoweredProgramVerifiedInputs verified = {},
        std::shared_ptr<const NativeRegionProof> nativeProof = {}) const;
  // Transfer storage only after checks and collection finish reading both MIR
  // inputs.
  [[nodiscard]] LoweredProgramBuild
  build(const Program &program, const SemanticModel &semantics,
        const HirProgram &hir, const MirProgram &sourceMir,
        MirProgram &&optimizedMir,
        const std::vector<MirTransformRecord> &transformations,
        const TargetInfo &target, LoweredProgramVerifiedInputs verified = {},
        std::shared_ptr<const NativeRegionProof> nativeProof = {}) const;

private:
  [[nodiscard]] LoweredProgramBuild
  buildImpl(const Program &program, const SemanticModel &semantics,
            const HirProgram &hir, const MirProgram &sourceMir,
            const MirProgram &optimizedMir,
            const std::vector<MirTransformRecord> &transformations,
            const TargetInfo &target, LoweredProgramVerifiedInputs verified,
            MirProgram *ownedMir,
            std::shared_ptr<const NativeRegionProof> nativeProof) const;
};

} // namespace lang
