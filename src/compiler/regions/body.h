#pragma once

// Turns one MIR body into the plain borrow-check problem (RFC 0021 LC-3).
//
// Every flow of a value becomes subset constraints between the slots of its
// source and destination, stated by one exhaustive switch over instruction
// kinds. Conclusions of the older borrow analysis that MIR also carries (loan
// dependencies, return borrow origins, declared stores, EndBorrow) are not
// read. Anything the switch cannot state is reported as unsupported.

#include "types.h"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace lang::regions {

// Inferred relations per declaration instance, by body address.
using InferredTable =
    std::map<std::pair<MirBodyKind, std::size_t>, InferredRelations>;

// What a body without a known callee lacks. A need of that callee can only add
// errors to it, or relations that its own callers must provide.
inline constexpr std::string_view missingCalleeBody =
    "a call of a function without a body here";

struct FlowOrigin {
  MirInstructionId instruction = 0;
  std::string_view what;
};

// Whether MIR has to run this initializer of a constructor by an instruction.
// Only a field that is left to its default has none.
[[nodiscard]] inline bool
needsInstruction(const MirConstructorInitializer &initializer) {
  return initializer.kind == ConstructorInitializerTargetKind::Base ||
         !initializer.generatedDefault || !initializer.arguments.empty();
}

struct GeneratedBody {
  Problem problem;
  // Parallel to the problem's flows, loans and accesses.
  std::vector<FlowOrigin> flows;
  std::vector<MirInstructionId> loans;
  std::vector<FlowOrigin> accesses;
  std::map<std::string, std::size_t> unsupported;
  // All that a called function without its body could need, by function.
  InferredTable missingNeeds;
  // The body's own signature: a caller lifetime for each position.
  const SignatureShape *signature = nullptr;
  // Position of each caller lifetime that has one.
  std::map<Region, std::size_t> positionOf;
  // The result's copies of `static`: what `return` needs is no store.
  std::set<Region> staticResults;
  // The slot of the result that each of its copies stands for.
  std::map<Region, std::size_t> resultSlots;
  // The signature's position that each lifetime of a call stands for.
  std::map<Region, std::size_t> callPositions;
  // The slot of a call's result that a lifetime of this body receives there.
  std::map<std::pair<MirInstructionId, Region>, std::size_t> receivedSlots;
};

// Where control can go after a block; 0 is nowhere.
[[nodiscard]] std::vector<MirBlockId>
successors(const MirTerminator &terminator);

[[nodiscard]] GeneratedBody
generateBody(const HirProgram &hir, const MirProgram &program, TypeTable &types,
             MirBodyAddress address, const InferredTable &inferred);

} // namespace lang::regions
