#pragma once

#include "gti/runtime_text_sites.h"

#include <optional>
#include <string>
#include <vector>

namespace lang {

struct LlvmBackendOptions;
struct TargetInfo;

struct LlvmBodyQueryUnit {
  std::string bitcode;
  std::vector<std::size_t> inputs;
};

struct LlvmBodyQueries {
  std::vector<BodyQueryInput> inputs;
  std::vector<LlvmBodyQueryUnit> units;
  // The driver records the edit. Only a successful check against the
  // original caller contract may supply replacement function bitcode.
  struct Replacement {
    std::uint64_t value = 0;
    std::string source;
    std::string bitcode;
  };
  std::vector<std::optional<Replacement>> replacements;
};

// The frontend supplies concrete source uses for a fully checked baseline.
// LLVM reports which sites it emitted completely. Native replay needs only
// the stable site order, current bytes, and the immutable literal pool.
struct LlvmRuntimeTextPlan {
  std::vector<RuntimeTextLiteral> sites;
  std::vector<bool> emittedSites;
  std::vector<std::string> fixedText;
  LlvmBodyQueries bodies;
};

// Re-emit precisely the partitions containing changed verified computations.
// The driver authenticates the entire baseline before bitcode decoding.
[[nodiscard]] std::optional<unsigned> rebuildLlvmBodyUnits(
    const TargetInfo &target, const LlvmBackendOptions &options,
    LlvmBodyQueries &queries, std::vector<std::string> &objects);

[[nodiscard]] std::string
emitLlvmRuntimeTextObject(const TargetInfo &target,
                          const LlvmBackendOptions &options,
                          const LlvmRuntimeTextPlan &plan);

} // namespace lang
