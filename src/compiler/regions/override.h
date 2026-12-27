#pragma once

// LC-9: whether an override asks no more of its callers than the methods it
// overrides, whose signatures are all that a caller through a base can see.

#include "gti/region_check.h"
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
  // The same for a callable, by the numbers of its signature's lifetimes.
  std::vector<std::pair<Region, Region>> needs;
  // Why a pair of signatures could not be compared.
  std::vector<std::string> unsupported;
  // What the verifier says against the comparison.
  std::optional<std::string> verification;
};

// Whether a body needs something of the lifetime with this number.
[[nodiscard]] bool isNeeded(const InferredRelations *needs, Region number);

// Both sets are zero-based in their own signature. The implementation
// must prove its requirements from each independently selected promise.
struct OverrideRelations {
  const InferredRelations &required;
  const InferredRelations &promised;
};

// One shape comparison, also used by controlled malformed-input tests. This
// alone proves neither a body nor membership in a real override hierarchy.
[[nodiscard]] OverrideResult
compareOverrideShapes(TypeTable &types, const SignatureShape &own,
                      const SignatureShape &base, const Typed &baseInOwn,
                      HirFunctionInstanceId method = 0,
                      const OverrideRelations *relations = nullptr);

// Contracts used at calls, by concrete declaration instance. When comparing
// them, missing information cannot stand for an empty obligation set.
using DispatchContracts = std::map<HirFunctionInstanceId, InferredRelations>;

[[nodiscard]] OverrideResult
compareOverride(const MirProgram &program, TypeTable &types,
                const MirFunctionInstance &function,
                const DispatchContracts *contracts = nullptr);

// Derive the additional obligations visible at each inherited method for a
// single implementation. The caller must supply a verified body contract.
// This neither establishes completeness of dispatch nor changes a declaration.
[[nodiscard]] std::optional<DispatchContracts>
projectOverrideRequirements(const MirProgram &program, TypeTable &types,
                            const MirFunctionInstance &function,
                            const InferredRelations &required);

// Join verified concrete requirements across a complete inspection program.
// Comparison only. No result permits a missing implementation proof.
[[nodiscard]] std::optional<DispatchContracts>
projectDispatchRequirements(const HirProgram &hir, const MirProgram &program,
                            TypeTable &types,
                            const DispatchContracts &verifiedBodies);

// Given matching HIR, MIR and schemes from one frontend inspection, derive
// implementation requirements from a complete source dependency closure.
// Comparison only. The map neither authorizes calls nor replaces a saved row.
[[nodiscard]] std::optional<DispatchContracts>
deriveDispatchRequirements(const HirProgram &hir, const MirProgram &program,
                           RegionSchemeProvider &schemes);

// Comparison-only structural evidence, never authority for a judgment.
// Currently direct staged calls of non-generic, constructed local storage with
// one closed written nested signature. Does not certify erased forwarding,
// target selection, initialization dominance or lifetime validity.
struct WrittenInvocation {
  HirBindingId binding = 0;
  MirPlaceId storage = 0;
  MirInstructionId initialization = 0, construction = 0, invocation = 0;
  HirValueId site = 0;
  HirFunctionInstanceId target = 0;
  MirInstructionId receiver = 0;
  std::vector<MirInstructionId> arguments;
  std::vector<std::size_t> signaturePath;
  RegionType signature;
  SignatureShape shape;
};
// Refusal clears all partial sites. Empty success means no written nested
// signature was found, not that the caller has no other callable operations.
struct WrittenInvocations {
  std::vector<WrittenInvocation> sites;
  std::optional<std::string> unsupported;
};

// Inspect an ordinary caller against the settled dispatch table. Never
// publish a row or use a previously stored caller verdict.
[[nodiscard]] std::optional<RegionBodyReport>
inspectDispatchCaller(const HirProgram &hir, const MirProgram &program,
                      RegionSchemeProvider &schemes,
                      HirFunctionInstanceId caller,
                      WrittenInvocations *written = nullptr);

// Whether a function or closure with the signature `target`, whose body needs
// `needs`, does what calls through a callable with the signature `promised`
// count on. Nobody calls it with more than that says.
[[nodiscard]] OverrideResult compareCallable(TypeTable &types,
                                             const SignatureShape &target,
                                             const InferredRelations *needs,
                                             const SignatureShape &promised);

} // namespace lang::regions
