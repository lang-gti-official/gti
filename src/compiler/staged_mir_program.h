#pragma once

#include "gti/mir_lowering.h"
#include "gti/mir_procedural.h"

#include <memory>
#include <utility>

namespace lang {
class MirVerificationCache;

// A closed, immutable program for the constant interpreter. Only a successful
// whole-program lowering can construct it. The caller can execute it repeatedly
// without storing a second copy of its MIR for equality-based verification.
class StagedMirProgram final {
public:
  [[nodiscard]] static std::unique_ptr<const StagedMirProgram>
  lower(const HirProgram &source, const FailureMetadata &metadata,
        mir_detail::VerificationSession *reuse,
        std::vector<MirLoweringError> &errors);

  [[nodiscard]] static std::unique_ptr<const StagedMirProgram>
  prepareProcedural(const HirProgram &hir, const FailureMetadata &metadata,
                    const SourceGraph &graph, const SemanticModel &model,
                    MirVerificationCache &cache,
                    mir_detail::VerificationSession &reuse,
                    bool canRetryPending,
                    std::vector<MirLoweringError> &errors);

  [[nodiscard]] const MirProgram &program() const { return program_; }
  [[nodiscard]] MirConstantEvaluation
  evaluate(MirBodyAddress root, std::span<const ConstantValue> arguments,
           MirConstantLimits limits,
           const std::optional<ConstantValue> &receiver) const;
  [[nodiscard]] MirProceduralEvaluation
  evaluateProcedural(HirFunctionInstanceId function,
                     MirProceduralRequest &request,
                     MirConstantLimits limits) const;

private:
  explicit StagedMirProgram(MirProgram &&program)
      : program_(std::move(program)) {}
  const MirProgram program_;
};

} // namespace lang
