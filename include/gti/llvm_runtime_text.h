#pragma once

#include "gti/runtime_text_literals.h"

#include <string>
#include <vector>

namespace lang {

struct LlvmBackendOptions;
struct TargetInfo;

// The frontend supplies concrete source uses for a fully checked baseline.
// LLVM reports which sites it emitted completely. Native replay needs only
// the stable site order, current bytes, and the immutable literal pool.
struct LlvmRuntimeTextPlan {
  std::vector<RuntimeTextLiteral> sites;
  std::vector<bool> emittedSites;
  std::vector<std::string> fixedText;
};

[[nodiscard]] std::string
emitLlvmRuntimeTextObject(const TargetInfo &target,
                          const LlvmBackendOptions &options,
                          const LlvmRuntimeTextPlan &plan);

} // namespace lang
