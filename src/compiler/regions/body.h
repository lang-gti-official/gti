#pragma once

// Turns one MIR body into the plain borrow-check problem (RFC 0021 LC-3).
//
// Every flow of a value becomes subset constraints between the slots of its
// source and destination, stated by one exhaustive switch over instruction
// kinds. Conclusions of the older borrow analysis that MIR also carries (loan
// dependencies, return borrow origins, declared stores, EndBorrow, and what a
// loan says of its own entry, phase, end or exclusiveness) are not read. Which
// loans a caller made and which wait for their write follows from the
// instructions: nothing in the body makes the first, and an ActivateBorrow
// names the second. Of a loan these are read, which lowering writes down from
// the source and which decide nothing by themselves:
//
//   source       the place that a loan of a caller stands for
//   access       the type of a loan where no operand has one
//   storedField  the field that a constructor fills with it. The constructor's
//                own list has to name the same field for the same argument, and
//                a field that nothing fills is an error
//
// Anything the switch cannot state is reported as unsupported.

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

// Provenance retained by generation for ambient effects. References name the
// same region graph the solver judges; no legacy MIR loan origin is consulted.
struct GlobalObservation {
  Point at = 0;
  Place place;
  AccessKind kind = AccessKind::Read;
  std::vector<std::pair<std::size_t, Region>> references;
  // The first overlapping union/payload selector, if any.
  std::optional<std::size_t> widenAt;
  MirInstructionId instruction = 0;
  std::optional<LoanIndex> through;
};

// The exact fresh lifetimes of one invocation, shared with its ordinary
// argument/result flows. A zero callee owner denotes an erased signature.
// Converting a function is not an invocation and adds no entry here.
struct CallSlots {
  MirInstructionId instruction = 0;
  Point at = 0;
  CalleeKey callee;
  std::vector<Region> regions;
};

struct GlobalOrigin {
  RegionGlobalPlace place;
  bool widened = false;
  // Of a global that nothing writes after its initializer.
  bool constant = false;
  bool operator==(const GlobalOrigin &) const = default;
};
struct AmbientGlobalSource {
  GlobalOrigin origin;
  // The borrow whose source lifetime this represents, for exclusivity and
  // diagnostics. Ambient sources are universal but never the static region.
  LoanIndex loan = 0;
};

struct GeneratedBody {
  Problem problem;
  std::map<std::uint32_t, SymbolId> globalRoots;
  std::vector<GlobalObservation> globalAccesses;
  std::vector<CallSlots> callSlots;
  std::map<MirInstructionId, Point> instructionPoints;
  // Call/Construct/InitializeBase: arguments and two-phase activations finish
  // here. instructionPoints names the following invocation/result point.
  // Values borrowed for the call are kept live across this boundary.
  std::map<MirInstructionId, Point> invocationPreparationPoints;
  // Where an async body waits, and any other code can run.
  std::vector<Point> suspensions;
  std::map<Region, AmbientGlobalSource> globalSources;
  // Canonical numeric places have no TypeTable selector identities. Preserve
  // their original ambient provenance explicitly; never reconstruct a suffix.
  std::map<LoanIndex, GlobalOrigin> canonicalGlobalLoans;
  // Caller-visible acquisition targets, separate from lifetime inference.
  // Private result copies map back to their original signature positions.
  std::map<Region, std::set<std::pair<RegionGlobalOutput::Kind, std::size_t>>>
      globalOutputSlots;
  // Parallel to problem.loans; only the reference path is needed here.
  std::vector<std::vector<std::pair<std::size_t, Region>>> loanReferences;
  std::vector<std::optional<std::size_t>> loanWidenAt;

  // Parallel to the problem's blocks.
  std::vector<MirBlockId> blocks;
  // The variable or temporary behind each storage root of this body.
  struct Storage {
    HirBindingId binding = 0;
    bool temporary = false;
    VariableIndex variable = noVariable;
  };
  std::vector<Storage> storages;

  // Parallel to the problem's flows, loans and accesses.
  std::vector<FlowOrigin> flows;
  // Both directions of a fixed receiver/argument tie, by exact flow.
  // These are ordinary constraints, never optional in a successful proof.
  std::vector<std::pair<FlowIndex, CalleeKey>> invocationTies;
  std::vector<MirInstructionId> loans;
  // The names of the `thread_local` variables among the loans.
  std::map<LoanIndex, std::string> threadLocals;
  std::vector<FlowOrigin> accesses;
  std::map<std::string, std::size_t> unsupported;
  // The first instruction with each of these reasons.
  std::map<std::string, MirInstructionId> unsupportedAt;
  // The first instruction with `callableForOneLifetime` as its reason.
  MirInstructionId oneLifetimeCallable = 0;
  // All that a called function without its body could need, by function.
  InferredTable missingNeeds;
  // The classes of the objects that it makes, bases included.
  std::set<HirClassInstanceId> created;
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

// Where control can go after a block; 0 is nowhere.
[[nodiscard]] std::vector<MirBlockId>
successors(const MirTerminator &terminator);

[[nodiscard]] GeneratedBody
generateBody(const HirProgram &hir, const MirProgram &program, TypeTable &types,
             MirBodyAddress address, const InferredTable &inferred,
             const std::set<CalleeKey> &lending, const HirBody *source,
             const BodyWrites &writes);

} // namespace lang::regions
