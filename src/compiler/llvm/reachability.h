#pragma once

#include "gti/lowered_program.h"

#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace lang {
struct LlvmPackageCode;
struct LlvmReplacement;
} // namespace lang
namespace lang::native_llvm {

class Reachability {
public:
  const std::vector<MirBodyAddress> bodies;
  const std::vector<LoweredGeneratedItemIdentity> generated;
  const bool conservative;
  [[nodiscard]] bool contains(MirBodyAddress address) const;
  [[nodiscard]] bool contains(LoweredGeneratedItemIdentity identity) const;

private:
  using BodyIndex = std::set<std::pair<MirBodyKind, std::size_t>>;
  using GeneratedIndex =
      std::set<std::tuple<LoweredGeneratedItemKind, std::size_t, std::size_t>>;
  Reachability(std::vector<MirBodyAddress> bodies,
               std::vector<LoweredGeneratedItemIdentity> generated,
               bool conservative, BodyIndex bodyIndex,
               GeneratedIndex generatedIndex);

  BodyIndex bodyIndex;
  GeneratedIndex generatedIndex;

  friend Reachability reachableProgram(const LoweredProgram &,
                                       const LlvmPackageCode *,
                                       const LlvmReplacement *);
};

// Exact source implementations already selected by the sealed active-class
// contract. This is not overload/override lookup or a native table graph.
// Every demanded Source target must have its own sealed executable body.
[[nodiscard]] std::vector<MirBodyAddress>
dispatchSourceBodies(const LoweredProgram &program,
                     HirClassInstanceId activeClass);

// The concrete polymorphic class whose complete object this exact verified
// allocation creates as a unique-owner pointee. Owning such an object later
// selects its cleanup through the installed dispatch descriptor, never through
// a statically named base or interface.
[[nodiscard]] std::optional<HirClassInstanceId>
dynamicOwnerAllocation(const MirProgram &program,
                       const MirInstruction &instruction);

// Unknown indirect dispatch conservatively retains the complete executable
// inventory. Omission is never inferred from a source spelling or visibility.
[[nodiscard]] Reachability
reachableProgram(const LoweredProgram &program,
                 const LlvmPackageCode *packageCode = nullptr,
                 const LlvmReplacement *replacement = nullptr);

} // namespace lang::native_llvm
