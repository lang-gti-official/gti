#pragma once

#include "build_source_identity.h"
#include "gti/dependency_bodies.h"
#include "gti/llvm_runtime_text.h"
#include <memory>

namespace lang {
struct FrontendResult;
class StagedDependencyCache;
} // namespace lang

namespace lang::driver {
class CompilationRequest;
}

namespace lang::driver::detail {

[[nodiscard]] bool checkChangedBodies(const CompilationRequest &request,
                                      LlvmBodyQueries &queries);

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
  std::size_t packageCalls = 0;
  LlvmRuntimeTextPlan plan;
};

// Compared after parsing, when declaration and body extents are known, and
// before the frontend selects the roots for whole-application diagnostics.
struct VerifiedUnitQueries {
  const RuntimeTextInputs &inputs;
  std::string previous;
  std::string current;
  std::string previousEvaluations;
  std::shared_ptr<StagedDependencyCache> evaluations;
  std::size_t reused = 0;
  DependencyBodies bodies;
  void schedule(FrontendResult &parsed);
  void capture(const FrontendResult &checked);
};

inline constexpr std::size_t maxRuntimeTextRecordBytes = 128 * 1024 * 1024;

[[nodiscard]] std::string
encodeRuntimeTextReceipt(std::string_view sourceFingerprint,
                         const LlvmRuntimeTextPlan &plan,
                         std::size_t packageCalls = 0);
[[nodiscard]] std::optional<RuntimeTextReceipt>
decodeRuntimeTextReceipt(std::string_view contents);

// Reconstruct the verified source fingerprint by substituting each originally
// proved payload back into the currently loaded bytes. A replay records
// changed inputs and their current positions. The frontend still has to
// check any changed definitions. Seeding requires exact original spellings.
[[nodiscard]] bool matchRuntimeTextSources(const RuntimeTextInputs &inputs,
                                           const SourceManager &sources,
                                           std::string_view baselineFingerprint,
                                           LlvmRuntimeTextPlan &plan,
                                           bool replay);

} // namespace lang::driver::detail
