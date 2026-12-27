#pragma once

// LC-9: whether an override asks no more of its callers than the methods it
// overrides, whose signatures are all that a caller through a base can see.

#include "types.h"

#include <optional>
#include <string>
#include <vector>

namespace lang::regions {

struct OverrideResult {
  struct Missing {
    // `longer` has to outlive `shorter`; "static" for a static one.
    std::string longer;
    std::string shorter;
    // The overridden method.
    HirFunctionInstanceId method = 0;
  };
  std::vector<Missing> missing;
  // Why a pair of signatures could not be compared.
  std::vector<std::string> unsupported;
  // What the verifier says against the comparison.
  std::optional<std::string> verification;
};

[[nodiscard]] OverrideResult
compareOverride(const MirProgram &program, TypeTable &types,
                const MirFunctionInstance &function);

// Whether a function or closure with the signature `target`, whose body needs
// `needs`, does what calls through a callable with the signature `promised`
// count on. Nobody calls it with more than that says.
[[nodiscard]] OverrideResult compareCallable(TypeTable &types,
                                             const SignatureShape &target,
                                             const InferredRelations *needs,
                                             const SignatureShape &promised);

} // namespace lang::regions
