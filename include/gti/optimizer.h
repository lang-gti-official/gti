#pragma once

#include "gti/constant_evaluator.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/optimization/report.h"

#include <atomic>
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
};

class OptimizedProgram {
public:
  OptimizedProgram() : OptimizedProgram(MirProgram{}) {}
  explicit OptimizedProgram(MirProgram source)
      : sourceMir_(std::make_shared<Source>(std::move(source))) {}

  OptimizedProgram(const OptimizedProgram &) = default;
  OptimizedProgram &operator=(const OptimizedProgram &) = default;
  OptimizedProgram(OptimizedProgram &&other) noexcept
      : mir(std::move(other.mir)), report(std::move(other.report)),
        sourceMir_(other.sourceMir_) {}
  OptimizedProgram &operator=(OptimizedProgram &&other) noexcept {
    if (this != &other) {
      sourceMir_ = other.sourceMir_;
      mir = std::move(other.mir);
      report = std::move(other.report);
    }
    return *this;
  }

  // Shared ownership is not a verification receipt. The source cannot be
  // changed through this interface; consumers still require their proofs.
  [[nodiscard]] const MirProgram &sourceMir() const {
    return sourceMir_->program;
  }
  [[nodiscard]] std::shared_ptr<const MirProgram> sourceMirOwner() const {
    // Once published, even a weak owner must never observe extraction mutate
    // this snapshot after all other strong owners have gone away.
    sourceMir_->published.store(true, std::memory_order_release);
    return {sourceMir_, &sourceMir_->program};
  }
  // Preserve the driver's no-copy return to a retained frontend when this is
  // the last owner. An outstanding source owner must retain its exact value.
  [[nodiscard]] MirProgram takeSourceMir() && {
    if (sourceMir_.use_count() == 1 &&
        !sourceMir_->published.load(std::memory_order_acquire)) {
      auto source =
          std::exchange(sourceMir_, std::make_shared<Source>(MirProgram{}));
      return std::move(source->program);
    }
    return sourceMir_->program;
  }

  MirProgram mir;
  OptimizationReport report;

  [[nodiscard]] bool valid() const { return report.valid(); }

private:
  struct Source {
    explicit Source(MirProgram value) : program(std::move(value)) {}
    MirProgram program;
    std::atomic<bool> published = false;
  };
  std::shared_ptr<Source> sourceMir_;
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
