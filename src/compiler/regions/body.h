#pragma once

// Turns one MIR body into the plain borrow-check problem (RFC 0021 LC-3).
//
// Every flow of a value becomes subset constraints between the slots of its
// source and destination, stated by one exhaustive switch over instruction
// kinds. Conclusions of the older borrow analysis that MIR also carries (loan
// dependencies, return borrow origins, declared stores, EndBorrow) are not
// read. Anything the switch cannot state is reported as unsupported.

#include "types.h"
#include "written.h"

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

// A function, constructor or closure by the number of its instance.
using CalleeKey = std::pair<MirBodyKind, std::size_t>;

// A discovery pass names a complete pattern for each direct call. An absent
// entry starts with bound inputs; nullopt keeps the ordinary call contract.
// In a dispatch comparison only, an exact callee pattern may also impose
// additional requirements on each call. These positions are contextual.
struct RankCallPlan {
  bool verifyDecisions = false;
  const std::set<CalleeKey> *eligible = nullptr;
  // A concrete forwarding call still needs a proof, even with no choices.
  const std::set<CalleeKey> *forwarders = nullptr;
  std::map<MirInstructionId, std::optional<std::vector<bool>>> patterns;
  std::map<std::pair<CalleeKey, std::vector<bool>>, InferredRelations> needs;
};

struct RankCallRequest {
  CalleeKey callee;
  std::vector<bool> used;
  std::optional<std::vector<bool>> actual;
};

enum class FlowRole : std::uint8_t { Ordinary, ContextualStore };
struct FlowOrigin {
  FlowOrigin() = default;
  FlowOrigin(MirInstructionId id, std::string_view description,
             FlowRole flowRole = FlowRole::Ordinary)
      : instruction(id), role(flowRole), what(description) {}
  MirInstructionId instruction = 0;
  FlowRole role = FlowRole::Ordinary;
  std::string_view what;
};

// Whether MIR has to run this initializer of a constructor by an instruction.
// Only a field that is left to its default has none.
[[nodiscard]] inline bool
needsInstruction(const MirConstructorInitializer &initializer) {
  return initializer.kind == ConstructorInitializerTargetKind::Base ||
         !initializer.generatedDefault || !initializer.arguments.empty();
}

// For the final, per-instruction check of a contextual store. The sites
// share a proved pattern, never the actual region numbers of its uses.
struct StoreSite {
  Point point;
  std::vector<Region> positions;
  std::size_t first;
  std::size_t end;
};

// Independent coordinates from MIR staging and argument passing. The call
// reserves one contiguous run of fresh regions before generating its edges.
struct StoreInputs {
  Point point;
  std::size_t base;
  std::size_t count;
};
// Observed by the outer MIR scheduler, before and after instruction
// generation. Intervals are half-open and include operand temporaries.
struct InstructionSpan {
  Point point;
  std::size_t first;
  std::size_t end;
  // The allocator's exact subrange, excluding operand and result temporaries.
  std::size_t formalFirst;
  std::size_t formalEnd;
};
// Per-generation observations, never part of a reusable contract.
struct InvocationSchedule {
  Point first = 0;
  Point call = 0;
  std::vector<std::pair<MirValueId, Point>> inputs;
};
struct GeneratedBody {
  std::map<MirInstructionId, InvocationSchedule> invocationSchedules;
  bool decisionsVerified = false;
  std::map<MirInstructionId, InstructionSpan> storeSpans;
  std::map<MirInstructionId, StoreInputs> storeInputs;
  [[nodiscard]] bool coversStoreOrigins() const;
  std::map<MirInstructionId, StoreSite> stores;
  [[nodiscard]] bool verifiesStore(MirInstructionId instruction,
                                   const InferredRelations &needs) const;
  Problem problem;
  std::map<MirInstructionId, HirFunctionInstanceId> forwardedInvocations;
  std::map<MirInstructionId, RankCallRequest> rankCalls;
  // Parallel to the problem's flows, loans and accesses.
  std::vector<FlowOrigin> flows;
  std::vector<MirInstructionId> loans;
  // The names of the `thread_local` variables among the loans.
  std::map<LoanIndex, std::string> threadLocals;
  std::vector<FlowOrigin> accesses;
  std::map<std::string, std::size_t> unsupported;
  // All that a called function without its body could need, by function.
  InferredTable missingNeeds;
  // The functions it calls or converts whose needs were not known. A function
  // that is judged and needs nothing is among them.
  std::set<CalleeKey> withoutNeeds;
  // The body's own signature: a caller lifetime for each position.
  const SignatureShape *signature = nullptr;
  // Position of each caller lifetime that has one.
  std::map<Region, std::size_t> positionOf;
  // The result's copies of `static`: what `return` needs is no store.
  std::set<Region> staticResults;
  // The slot of the result that each of its copies stands for.
  std::map<Region, std::size_t> resultSlots;
  // LC-5: whether the elements that this `operator*() mut` of a cursor returns
  // are made from what the cursor refers to, and never from the cursor itself.
  bool lends = false;
  // The one relation that the cursor's attribute then excuses: the element has
  // a written lifetime that the `mut` reference to the cursor doesn't outlive.
  std::optional<std::pair<Region, Region>> excused;
  // The signature's position that each lifetime of a call stands for.
  std::map<Region, std::size_t> callPositions;
  // The slot of a call's result that a lifetime of this body receives there.
  std::map<std::pair<MirInstructionId, Region>, std::size_t> receivedSlots;
};

// Comparison evidence for the final choice of callable lifetimes. This
// representation is local to generation and never a reusable relation row.
struct CallableFlow {
  Point at = 0;
  Region from = staticRegion;
  Region to = staticRegion;
  SlotKind kind = SlotKind::Callable;
  MirInstructionId instruction = 0;
  std::string_view what;
};
struct CallableReplay {
  std::vector<bool> bound;
  std::map<MirInstructionId, RankCallRequest> requests;
  std::vector<Flow> edges;
  std::vector<FlowOrigin> origins;

  bool matches(const GeneratedBody &made, const std::vector<bool> &mask) const;
};

[[nodiscard]] std::optional<CallableReplay>
replayCallables(const GeneratedBody &output, const std::vector<bool> &undecided,
                const std::vector<CallableFlow> &callableFlows);

// Where control can go after a block; 0 is nowhere.
[[nodiscard]] std::vector<MirBlockId>
successors(const MirTerminator &terminator);

[[nodiscard]] GeneratedBody
generateBody(const HirProgram &hir, const MirProgram &program, TypeTable &types,
             MirBodyAddress address, const InferredTable &inferred,
             const std::set<CalleeKey> &lending, const HirBody *source,
             const BodyWrites &writes, const RankCallPlan *calls = nullptr);

// Isolated proof generation. This does not judge or publish a contract. The
// caller supplies the complete ordinary needs, keeps dependent judgments
// separate, and must reject every extra missing relation or unsupported part.
[[nodiscard]] GeneratedBody generateBodyInContext(
    const HirProgram &hir, const MirProgram &program, TypeTable &types,
    const RankSignature &context, const InferredRelations &ordinaryNeeds,
    const InferredTable &inferred, const std::set<CalleeKey> &lending,
    const HirBody *source, const BodyWrites &writes,
    const RankCallPlan *calls = nullptr);

} // namespace lang::regions
