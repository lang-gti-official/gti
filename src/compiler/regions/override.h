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
    // What the override returns needs it, and not what it stores.
    bool returned = false;
  };
  std::vector<Missing> missing;
  // The same for a callable, by the numbers of its signature's lifetimes.
  std::vector<std::pair<Region, Region>> needs;
  // Why a pair of signatures could not be compared.
  std::vector<std::string> unsupported;
  // What the verifier says against the comparison.
  std::optional<std::string> verification;
};

// Whether a body needs something of the lifetime with this number.
[[nodiscard]] bool isNeeded(const InferredRelations *needs, Region number);

// One shape comparison, also used by controlled malformed-input tests. This
// alone proves neither a body nor membership in a real override hierarchy.
[[nodiscard]] OverrideResult
compareOverrideShapes(TypeTable &types, const SignatureShape &own,
                      const SignatureShape &base, const Typed &baseInOwn,
                      HirFunctionInstanceId method = 0);

[[nodiscard]] OverrideResult
compareOverride(const MirProgram &program, TypeTable &types,
                const MirFunctionInstance &function);

// What an override's body needs between the lifetimes in its class's type
// arguments, as each method it overrides names them. A caller through the base
// has to provide that (LC-7). Nothing if a base cannot name one of them.
struct DispatchedNeeds {
  HirFunctionInstanceId method = 0;
  InferredRelations needs;
};
[[nodiscard]] std::optional<std::vector<DispatchedNeeds>>
dispatchNeeds(const MirProgram &program, TypeTable &types,
              const MirFunctionInstance &function,
              const InferredRelations &needs);

// Whether a function or closure with the signature `target`, whose body needs
// `needs`, does what calls through a callable with the signature `promised`
// count on. Nobody calls it with more than that says.
[[nodiscard]] OverrideResult compareCallable(TypeTable &types,
                                             const SignatureShape &target,
                                             const InferredRelations *needs,
                                             const SignatureShape &promised);

} // namespace lang::regions
