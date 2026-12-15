#pragma once
#include "../compiler/procedural_lowering.h"
#include "gti/mir_constant_evaluator.h"
#include <chrono>

namespace lang::driver {
// One controlled load, never a path, manifest, or application link request.
class ProceduralLibrary final {
public:
  struct Inspection {
    std::chrono::nanoseconds link{}, load{};
    std::vector<std::string> command;
    std::string library;
  };
  ProceduralLibrary(const ProceduralObject &,
                    const ProceduralLowering &expected, std::uint64_t version,
                    Inspection *inspection = nullptr);
  ~ProceduralLibrary();
  ProceduralLibrary(const ProceduralLibrary &) = delete;
  ProceduralLibrary &operator=(const ProceduralLibrary &) = delete;
  [[nodiscard]] MirConstantEvaluation
  invoke(std::int32_t input, std::size_t steps = CompileLimits{}.constexprSteps,
         std::size_t depth = 64) const;

private:
  ProceduralLowering plan;
  void *handle = nullptr;
  macro_abi::Entry entry = nullptr;
};
} // namespace lang::driver
