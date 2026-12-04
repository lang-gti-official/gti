#pragma once

#include "build_source_identity.h"
#include "gti/llvm_runtime_text.h"

namespace lang::driver::detail {

// All paths and source contents come from the current source loader. A stored
// path can only name a unit already in this input set.
struct RuntimeTextInputs {
  std::string key;
  BuildSourceMaterialProjection materials;
  std::vector<std::string> pathsById;
  std::vector<bool> localById;
};

struct RuntimeTextReceipt {
  std::string sourceFingerprint;
  LlvmRuntimeTextPlan plan;
};

inline constexpr std::size_t maxRuntimeTextRecordBytes = 128 * 1024 * 1024;

[[nodiscard]] std::string
encodeRuntimeTextReceipt(std::string_view sourceFingerprint,
                         const LlvmRuntimeTextPlan &plan);
[[nodiscard]] std::optional<RuntimeTextReceipt>
decodeRuntimeTextReceipt(std::string_view contents);

// Reconstruct the verified source fingerprint by substituting each originally
// proved payload back into the currently loaded bytes. A replay requires a
// changed covered site. Seeding instead checks the exact original spellings.
[[nodiscard]] bool matchRuntimeTextSources(const RuntimeTextInputs &inputs,
                                           const SourceManager &sources,
                                           std::string_view baselineFingerprint,
                                           LlvmRuntimeTextPlan &plan,
                                           bool replay);

} // namespace lang::driver::detail
