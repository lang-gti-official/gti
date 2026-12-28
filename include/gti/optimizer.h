#pragma once

#include "gti/constant_evaluator.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/mir_source.h"
#include "gti/optimization/report.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace lang {

class OptimizationResult;
class NativeRegionProof;

enum class OptimizationLevel {
  O0,
  O1,
  O2,
  O3,
};

struct OptimizationOptions {
  // Verifies the input, every edit batch and the output, and replays every
  // transformation from the input. The frontend has already verified the MIR
  // it accepts, so this checks the optimizer itself: the driver asks for it
  // only under GTI_COMPILER_VALIDATION.
  bool verifyMir = true;
};

struct OptimizationRequest {
  const HirProgram &hir;
  MirProgram mir;
  OptimizationLevel level = OptimizationLevel::O0;
  TargetInfo target = TargetInfo::host();
  OptimizationOptions options;
  const OptimizationResult *compatibility = nullptr;
  std::shared_ptr<const NativeRegionProof> nativeProof;
};

class OptimizedProgram {
public:
  OptimizedProgram() = default;
  explicit OptimizedProgram(MirProgram source)
      : sourceMir_(std::move(source)) {}

  // Source ownership is shared; mutable optimized MIR and reports are copied.
  [[nodiscard]] const MirProgram &sourceMir() const {
    return sourceMir_.program();
  }
  [[nodiscard]] std::shared_ptr<const MirProgram> sourceMirOwner() const {
    return sourceMir_.share();
  }
  [[nodiscard]] MirProgram takeSourceMir() && {
    return std::move(sourceMir_).take();
  }

  [[nodiscard]] std::shared_ptr<const NativeRegionProof>
  nativeRegionProof() const {
    return nativeProof_;
  }
  MirProgram mir;
  OptimizationReport report;

  [[nodiscard]] bool valid() const { return report.valid(); }

private:
  MirSource sourceMir_;
  std::shared_ptr<const NativeRegionProof> nativeProof_;
  friend class OptimizationPipeline;
};

using IntegerConstant = ConstantInteger;

class OptimizationResult {
public:
  [[nodiscard]] const ConstantValue *replacement(HirValueId value) const;
  [[nodiscard]] const ConstantValue *replacement(const HirProgram &program,
                                                 const Expr &expression) const;
  [[nodiscard]] std::size_t foldedExpressionCount() const;
  void setReplacement(HirValueId value, ConstantValue replacement);

private:
  std::unordered_map<HirValueId, ConstantValue> constants;
};

struct OptimizationContext {
  const HirProgram &program;
  OptimizationLevel level;
  TargetInfo target;
};

class OptimizationPass {
public:
  OptimizationPass() = default;
  OptimizationPass(const OptimizationPass &) = delete;
  OptimizationPass &operator=(const OptimizationPass &) = delete;
  virtual ~OptimizationPass() = default;

  [[nodiscard]] virtual std::string_view name() const = 0;
  virtual void run(const OptimizationContext &context,
                   OptimizationResult &result) = 0;
};

class ConstantFoldingPass final : public OptimizationPass {
public:
  [[nodiscard]] std::string_view name() const override;
  void run(const OptimizationContext &context,
           OptimizationResult &output) override;

private:
  [[nodiscard]] std::optional<ConstantValue> operand(const HirValue &value,
                                                     std::size_t index) const;
  void analyze(const HirBody &body);
  [[nodiscard]] std::optional<ConstantValue>
  evaluate(const HirValue &value) const;
  [[nodiscard]] static std::optional<ConstantValue>
  literal(const HirValue &value);
  [[nodiscard]] std::optional<ConstantValue>
  logical(const HirValue &value) const;
  [[nodiscard]] std::optional<ConstantValue> unary(const HirValue &value) const;
  [[nodiscard]] std::optional<ConstantValue>
  foldBinary(const HirValue &value) const;
  [[nodiscard]] std::optional<ConstantValue>
  conditional(const HirValue &value) const;
  [[nodiscard]] std::optional<ConstantValue>
  conversion(const HirValue &value) const;

  OptimizationResult *result = nullptr;
  std::unordered_map<HirValueId, ConstantValue> constants;
};

class OptimizationPipeline {
public:
  [[nodiscard]] OptimizedProgram run(OptimizationRequest request) const;

  [[nodiscard]] OptimizationResult
  run(const HirProgram &program, OptimizationLevel level,
      TargetInfo target = TargetInfo::host()) const;
};

} // namespace lang
