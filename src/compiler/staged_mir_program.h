#pragma once

#include "gti/mir_lowering.h"
#include "gti/mir_procedural.h"

#include <memory>
#include <utility>

namespace lang {
class MirVerificationCache;
struct MacroReplayCache;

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
  prepareCached(const HirProgram &hir, const FailureMetadata &metadata,
                const SourceGraph &graph, const SemanticModel &model,
                MirVerificationCache &cache,
                mir_detail::VerificationSession &reuse, bool canRetryPending,
                bool procedural, std::vector<MirLoweringError> &errors,
                std::string *reference);
  [[nodiscard]] static bool canReplayWithoutStaging();
  [[nodiscard]] bool restored() const { return restored_; }
  // Re-execute an authenticated fixed dependency with fresh input. No MIR
  // escapes this interpreter-only operation, including on a cache miss.
  static std::optional<MirProceduralEvaluation>
  replayMacro(MirVerificationCache &, const SemanticModel &, FunctionId,
              const std::string &key, MirProceduralRequest &, MirConstantLimits,
              bool &nativeLayout, std::shared_ptr<MacroReplayCache> &);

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
  explicit StagedMirProgram(MirProgram &&program, bool restored = false)
      : program_(std::move(program)), restored_(restored) {}
  const MirProgram program_;
  const bool restored_;
};

} // namespace lang
