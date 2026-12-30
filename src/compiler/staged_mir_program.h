#pragma once

#include "gti/mir_lowering.h"
#include "gti/mir_procedural.h"

#include <memory>
#include <utility>

namespace lang {
class MirVerificationCache;
class StagedRegionCheck;

// Borrowed only for preparation. A producer binds lowered code, diagnostics
// and source mappings to this one HIR, including on authenticated restores.
struct StagedMirInput {
  const HirProgram &hir;
  const FailureMetadata &metadata;
  const SourceGraph &graph;
  const SemanticModel &model;
  std::vector<MirLoweringError> &errors;
  mir_detail::VerificationSession *reuse = nullptr;
  MirVerificationCache *cache = nullptr;
  bool canRetryPending = false;
  // With it the lifetime check of RFC 0021 judges the borrows, and no stored
  // program is used: that one was judged by the other checker.
  StagedRegionCheck *regions = nullptr;
};

// A closed, immutable program for the constant interpreter. Only a successful
// whole-program lowering can construct it. If its MIR needs a native borrow
// proof, the lifetime check has accepted exactly this MIR, and the object is
// that proof for the interpreter alone. The caller can execute it repeatedly
// without storing a second copy of its MIR for equality-based verification.
class StagedMirProgram final {
public:
  [[nodiscard]] static std::unique_ptr<const StagedMirProgram>
  prepareConstant(const StagedMirInput &input) {
    return prepare(input, nullptr);
  }
  StagedMirProgram(const StagedMirProgram &) = delete;
  StagedMirProgram &operator=(const StagedMirProgram &) = delete;
  [[nodiscard]] const MirProgram &program() const { return program_; }
  [[nodiscard]] MirConstantEvaluation
  evaluate(MirBodyAddress root, std::span<const ConstantValue> arguments,
           MirConstantLimits limits,
           const std::optional<ConstantValue> &receiver,
           std::size_t *callHeadroom = nullptr) const;

private:
  friend class VerifiedMacroUnit;
  [[nodiscard]] static std::unique_ptr<StagedMirProgram>
  prepare(const StagedMirInput &, std::string *macroReference);
  [[nodiscard]] static std::unique_ptr<StagedMirProgram>
  lower(const HirProgram &source, const FailureMetadata &metadata,
        mir_detail::VerificationSession *reuse,
        std::vector<MirLoweringError> &errors);
  [[nodiscard]] static std::unique_ptr<StagedMirProgram>
  lowerNative(const StagedMirInput &input);
  bool restored_ = false;
  explicit StagedMirProgram(MirProgram &&program)
      : program_(std::move(program)) {}
  MirProgram program_;
};

} // namespace lang
