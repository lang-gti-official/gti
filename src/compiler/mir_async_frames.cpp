// Draft RFC 0015, async slice 1: frame lowering and its final-form checks.
//
// An async function's body before lowering suspends with `Suspend`. Lowering
// keeps that body, blocks and identities intact and makes it the frame's
// resume body:
//
// - a new entry block loads the frame's state and dispatches
//   (`AsyncLoadState`, `ResumeDispatch`); state 0 continues at the original
//   entry, state k at the resume block of the k-th suspension;
// - each suspension block stores its state and returns (`AsyncStoreState`,
//   `SuspendReturn`), naming its resume block as the virtual successor;
// - each `Return` publishes the result into the frame (`AsyncComplete`);
// - each `PropagateFailure` contains the failure (`ContainFailure`).
//
// The virtual CFG those terminators present is the CFG before lowering, so
// every ownership, loan and dominance proof applies to the resume body
// unchanged. What the virtual CFG cannot show is storage: a resume function
// returns at a suspension, so whatever is live across it must live in the
// frame. That residency is the frame's slot table, which this file derives
// and, independently of the record, re-derives to verify.
#include "gti/mir.h"
#include "gti/mir_editor.h"
#include "gti/mir_verifier.h"
#include "mir_verification_support.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lang {
namespace mir_detail {

struct AsyncFrameLowering {
  static std::vector<MirFunctionInstance> &functions(MirProgram &program) {
    return program.functions;
  }
};

} // namespace mir_detail

namespace {

// The storage a backend allocates for a place: a binding or temporary root.
// Projections, globals and program-owned symbols never form a frame slot.
using RootKey = std::tuple<MirPlaceRootKind, std::size_t, SymbolId>;

[[nodiscard]] std::optional<RootKey> storageRoot(const MirPlace &place) {
  if (place.foreignStorage)
    return std::nullopt;
  if (place.root == MirPlaceRootKind::Binding)
    return RootKey{place.root, place.binding, place.symbol};
  if (place.root == MirPlaceRootKind::Temporary)
    return RootKey{place.root, place.temporary, 0};
  return std::nullopt;
}

// The successors every MIR proof follows: a suspension continues to its
// resume block, and a resume dispatch only to the initial state's block.
[[nodiscard]] std::vector<MirBlockId> virtualSuccessors(const MirBlock &block) {
  return mir_detail::terminatorSuccessors(block.terminator);
}

void addPlaceValues(const MirBody &body, MirPlaceId id,
                    std::set<MirValueId> &values) {
  const MirPlace *place = body.findPlace(id);
  if (place == nullptr)
    return;
  if (place->root == MirPlaceRootKind::Value && place->value != 0)
    values.insert(place->value);
  for (const MirPlaceProjection &projection : place->projections)
    if ((projection.kind == MirProjectionKind::Index ||
         projection.kind == MirProjectionKind::RawIndex) &&
        projection.index != 0)
      values.insert(projection.index);
}

// Every value a reference to `loan` reads: the value roots and indices of the
// places it protects, through its parents.
void addLoanValues(const MirBody &body, MirLoanId id,
                   std::set<MirValueId> &values, std::set<MirLoanId> &visited) {
  const MirLoan *loan = body.findLoan(id);
  if (loan == nullptr || !visited.insert(id).second)
    return;
  for (const MirPlaceId place : mirLoanProtectedSources(body, id))
    addPlaceValues(body, place, values);
  addPlaceValues(body, loan->source, values);
  for (const MirLoanDependency &dependency : loan->additionalDependencies) {
    addPlaceValues(body, dependency.source, values);
    if (dependency.parent != 0)
      addLoanValues(body, dependency.parent, values, visited);
  }
  if (loan->parent != 0)
    addLoanValues(body, loan->parent, values, visited);
  if (loan->storedDependency != 0)
    addLoanValues(body, loan->storedDependency, values, visited);
  if (loan->referenceSelection) {
    values.insert(loan->referenceSelection->value);
    addPlaceValues(body, loan->referenceSelection->carrier, values);
  }
}

// The values each block reads, including those read through a place or a
// loan the block names. SSA operands are exact through the use table; a
// place or loan reference reads the values that root or index its storage.
[[nodiscard]] std::vector<std::set<MirValueId>>
blockValueReads(const MirBody &body) {
  std::vector<std::set<MirValueId>> reads(body.blocks.size() + 1);
  for (const auto &uses : body.valueUses)
    for (const MirValueUse &use : uses)
      if (use.block != 0 && use.block <= body.blocks.size())
        reads[use.block].insert(use.value);
  for (const MirBlock &block : body.blocks) {
    std::set<MirValueId> &into = reads[block.id];
    std::set<MirLoanId> visited;
    const auto operand = [&](const MirOperand &value) {
      addPlaceValues(body, value.place, into);
      if (value.loan != 0)
        addLoanValues(body, value.loan, into, visited);
    };
    const auto obligation = [&](MirDropObligationId id) {
      if (const MirDropObligation *drop = body.findDropObligation(id)) {
        addPlaceValues(body, drop->place, into);
        if (drop->generatedValue != 0)
          into.insert(drop->generatedValue);
      }
    };
    const auto lifecycle = [&](const std::vector<MirLifecycleEvent> &events) {
      for (const MirLifecycleEvent &event : events) {
        obligation(event.source);
        obligation(event.target);
      }
    };
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.receiver)
        operand(*instruction.receiver);
      for (const MirOperand &value : instruction.operands)
        operand(value);
      if (instruction.destination)
        addPlaceValues(body, *instruction.destination, into);
      if (instruction.successResultDestination)
        addPlaceValues(body, *instruction.successResultDestination, into);
      if (instruction.retainedOwnerPlace)
        addPlaceValues(body, *instruction.retainedOwnerPlace, into);
      if (instruction.loan)
        addLoanValues(body, *instruction.loan, into, visited);
      if (instruction.preparedParameterDrop)
        obligation(*instruction.preparedParameterDrop);
      if (instruction.successResultDrop)
        obligation(*instruction.successResultDrop);
      obligation(instruction.objectAllocation);
      lifecycle(instruction.lifecycle);
    }
    const MirTerminator &terminator = block.terminator;
    if (terminator.value)
      operand(*terminator.value);
    if (terminator.returnLoan)
      addLoanValues(body, *terminator.returnLoan, into, visited);
    lifecycle(terminator.successLifecycle);
  }
  // A place rooted at a loan reads through it wherever the place is read;
  // the place scan above already named such a place's loan root by id.
  for (const MirBlock &block : body.blocks) {
    std::set<MirLoanId> visited;
    std::set<MirValueId> extra;
    const auto loanRoot = [&](MirPlaceId id) {
      const MirPlace *place = body.findPlace(id);
      if (place != nullptr && place->root == MirPlaceRootKind::Loan)
        addLoanValues(body, place->loan, extra, visited);
    };
    for (const MirInstruction &instruction : block.instructions) {
      if (instruction.tombstone)
        continue;
      if (instruction.receiver)
        loanRoot(instruction.receiver->place);
      for (const MirOperand &value : instruction.operands)
        loanRoot(value.place);
      if (instruction.destination)
        loanRoot(*instruction.destination);
    }
    reads[block.id].insert(extra.begin(), extra.end());
  }
  return reads;
}

// SSA values live on entry to some suspension's resume block over the
// virtual CFG. Such a value is defined before the suspension and read after
// it, so it must reside in the frame.
[[nodiscard]] std::set<MirValueId>
crossingValues(const MirBody &body, const std::vector<MirBlockId> &resumes) {
  const std::size_t count = body.blocks.size();
  const std::vector<std::set<MirValueId>> reads = blockValueReads(body);
  std::vector<std::set<MirValueId>> defined(count + 1);
  for (const MirBlock &block : body.blocks) {
    for (const MirBlockParameter &parameter : block.parameters)
      defined[block.id].insert(parameter.value);
    for (const MirInstruction &instruction : block.instructions)
      if (!instruction.tombstone && instruction.result)
        defined[block.id].insert(*instruction.result);
  }
  std::vector<std::set<MirValueId>> liveIn(count + 1);
  bool changed = true;
  while (changed) {
    changed = false;
    for (std::size_t index = count; index >= 1; --index) {
      const MirBlock &block = body.blocks[index - 1];
      std::set<MirValueId> live;
      for (const MirBlockId successor : virtualSuccessors(block))
        if (successor != 0 && successor <= count)
          live.insert(liveIn[successor].begin(), liveIn[successor].end());
      for (const MirValueId value : reads[block.id])
        live.insert(value);
      for (const MirValueId value : defined[block.id])
        live.erase(value);
      if (live != liveIn[block.id]) {
        liveIn[block.id] = std::move(live);
        changed = true;
      }
    }
  }
  std::set<MirValueId> result;
  for (const MirBlockId resume : resumes)
    if (resume != 0 && resume <= count)
      result.insert(liveIn[resume].begin(), liveIn[resume].end());
  return result;
}

// Canonical root place (lowest id, no projections) of each storage root.
[[nodiscard]] std::map<RootKey, MirPlaceId> rootPlaces(const MirBody &body) {
  std::map<RootKey, MirPlaceId> roots;
  for (const MirPlace &place : body.places)
    if (place.projections.empty())
      if (const auto key = storageRoot(place))
        roots.try_emplace(*key, place.id);
  return roots;
}

// The frame slots a body needs, in their fixed order: by-value parameters in
// declaration order; then, when the body suspends, every other binding and
// temporary root (by root place), every loan, and every value live across a
// suspension. Storage roots and loans are resident wholesale: a resume
// function returns at every suspension, and an address published before it
// may be read after it. Values are resident only when live across one.
struct FrameDerivation {
  std::vector<MirAsyncSlot> slots;
  std::vector<std::uint32_t> parameterSlots;
  std::map<RootKey, std::uint32_t> rootSlots;
};

[[nodiscard]] FrameDerivation
deriveFrameSlots(const MirFunctionInstance &function, const MirBody &body,
                 const std::vector<MirBlockId> &resumes) {
  FrameDerivation result;
  const std::map<RootKey, MirPlaceId> roots = rootPlaces(body);
  const auto add = [&](MirAsyncSlot slot) {
    result.slots.push_back(std::move(slot));
    return static_cast<std::uint32_t>(result.slots.size() - 1);
  };
  for (std::size_t index = 0; index < function.parameterBindings.size();
       ++index) {
    const HirBindingId binding = function.parameterBindings[index];
    MirPlaceId place = 0;
    for (const auto &[key, root] : roots)
      if (std::get<0>(key) == MirPlaceRootKind::Binding &&
          std::get<1>(key) == binding && (place == 0 || root < place))
        place = root;
    const std::uint32_t slot =
        add({.kind = MirAsyncSlotKind::Parameter,
             .binding = binding,
             .place = place,
             .type = index < function.parameterTypes.size()
                         ? function.parameterTypes[index]
                         : SemanticType::Unknown});
    result.parameterSlots.push_back(slot);
    if (place != 0)
      if (const auto key = storageRoot(*body.findPlace(place)))
        result.rootSlots.emplace(*key, slot);
  }
  if (resumes.empty())
    return result;
  std::vector<std::pair<MirPlaceId, RootKey>> ordered;
  for (const auto &[key, place] : roots)
    if (!result.rootSlots.contains(key))
      ordered.emplace_back(place, key);
  std::sort(ordered.begin(), ordered.end());
  for (const auto &[place, key] : ordered) {
    const MirPlace &root = *body.findPlace(place);
    result.rootSlots.emplace(
        key, add({.kind = MirAsyncSlotKind::Place,
                  .binding =
                      root.root == MirPlaceRootKind::Binding ? root.binding : 0,
                  .place = place,
                  .type = root.type}));
  }
  for (const MirLoan &loan : body.loans) {
    const MirPlace *source = body.findPlace(loan.source);
    add({.kind = MirAsyncSlotKind::Loan,
         .loan = loan.id,
         .type = source == nullptr ? SemanticType::Unknown : source->type});
  }
  for (const MirValueId value : crossingValues(body, resumes))
    if (const MirValue *crossing = body.findValue(value))
      add({.kind = MirAsyncSlotKind::Value,
           .value = value,
           .type = crossing->info.type});
  return result;
}

[[nodiscard]] std::optional<std::uint32_t>
expectedFrameSlot(const FrameDerivation &frame, const MirPlace &place) {
  const auto key = storageRoot(place);
  if (!key)
    return std::nullopt;
  const auto found = frame.rootSlots.find(*key);
  return found == frame.rootSlots.end()
             ? std::nullopt
             : std::optional<std::uint32_t>{found->second};
}

[[nodiscard]] MirInstructionId nextInstructionId(const MirBody &body) {
  MirInstructionId next = 0;
  for (const MirBlock &block : body.blocks)
    for (const MirInstruction &instruction : block.instructions)
      next = std::max(next, instruction.id);
  return next + 1;
}

[[nodiscard]] std::optional<MirTransformRecord>
lowerFunction(MirFunctionInstance &function) {
  MirBody &body = function.body;
  if (!body.async || body.asyncResume || function.async ||
      body.kind != MirBodyKind::Function || body.entry == 0 ||
      body.entry > body.blocks.size())
    return std::nullopt;

  MirAsyncFunction lowered{.resultType = body.returnType,
                           .completionTarget = function.asyncCompletionTarget};
  std::vector<MirBlockId> resumes;
  for (const MirBlock &block : body.blocks)
    if (block.terminator.kind == MirTerminatorKind::Suspend) {
      lowered.frame.states.push_back(
          {.index = static_cast<std::uint32_t>(lowered.frame.states.size() + 1),
           .await = block.terminator.hirValue,
           .suspendBlock = block.id,
           .resumeBlock = block.terminator.target});
      resumes.push_back(block.terminator.target);
    }
  const FrameDerivation frame = deriveFrameSlots(function, body, resumes);
  lowered.frame.slots = frame.slots;
  lowered.ramp.parameterSlots = frame.parameterSlots;
  for (MirPlace &place : body.places)
    place.frameSlot = expectedFrameSlot(frame, place);

  // The resume entry, appended so every existing block keeps its identity.
  MirInstructionId instruction = nextInstructionId(body);
  const MirBlockId initial = body.entry;
  const MirBlockId dispatch = body.blocks.size() + 1;
  const MirValueId state = body.values.size() + 1;
  body.values.push_back({.id = state,
                         .info = {.type = SemanticType::UInt32},
                         .definitionBlock = dispatch,
                         .definition = instruction});
  MirBlock entry{.id = dispatch, .reachable = true};
  entry.instructions.push_back({.id = instruction++,
                                .kind = MirInstructionKind::AsyncLoadState,
                                .result = state,
                                .info = {.type = SemanticType::UInt32}});
  entry.terminator = {.kind = MirTerminatorKind::ResumeDispatch,
                      .value = MirOperand{.kind = MirOperandKind::Value,
                                          .value = state,
                                          .type = SemanticType::UInt32},
                      .target = initial};
  body.blocks.push_back(std::move(entry));
  body.entry = dispatch;
  lowered.frame.dispatchBlock = dispatch;
  lowered.frame.initialBlock = initial;

  for (const MirAsyncState &row : lowered.frame.states) {
    MirBlock &block = body.blocks[row.suspendBlock - 1];
    block.instructions.push_back(
        {.id = instruction++,
         .kind = MirInstructionKind::AsyncStoreState,
         .operands = {{.kind = MirOperandKind::Constant,
                       .literal = Literal{std::uint64_t{row.index}},
                       .type = SemanticType::UInt32}},
         .info = {.type = SemanticType::Void}});
    block.terminator.kind = MirTerminatorKind::SuspendReturn;
  }
  for (MirBlock &block : body.blocks) {
    if (block.terminator.kind == MirTerminatorKind::Return)
      block.instructions.push_back({.id = instruction++,
                                    .kind = MirInstructionKind::AsyncComplete,
                                    .functionTarget = lowered.completionTarget,
                                    .info = {.type = SemanticType::Void}});
    else if (block.terminator.kind == MirTerminatorKind::PropagateFailure)
      block.terminator.kind = MirTerminatorKind::ContainFailure;
  }
  body.asyncResume = true;
  (void)rebuildMirValueUses(body);

  MirTransformRecord record{
      .pass = "async-frame-lowering",
      .kind = MirTransformKind::AsyncFrame,
      .proof = MirTransformProofKind::AsyncFrameReplay,
      .body = {.kind = MirBodyKind::Function, .owner = function.id},
      .block = dispatch};
  for (const MirAsyncState &row : lowered.frame.states)
    record.relatedBlocks.push_back(row.suspendBlock);
  function.async = std::move(lowered);
  return record;
}

} // namespace

std::vector<MirTransformRecord> lowerMirAsyncFrames(MirProgram &program) {
  std::vector<MirTransformRecord> records;
  for (MirFunctionInstance &function :
       mir_detail::AsyncFrameLowering::functions(program))
    if (auto record = lowerFunction(function))
      records.push_back(std::move(*record));
  return records;
}

// Final-form checks of every lowered async function, against the frame table
// and an independent re-derivation of its residency. Body-local shapes are
// verifyMirBody's; the ownership and loan proofs of the resume body are the
// ordinary ones over its virtual CFG.
MirVerificationResult
mir_detail::verifyMirAsyncFrames(const MirProgram &program) {
  MirVerificationResult result;
  for (const MirFunctionInstance &function : program.functionInstances()) {
    const MirBody &body = function.body;
    const auto reject = [&](std::string message, MirBlockId block = 0,
                            MirInstructionId instruction = 0) {
      result.errors.push_back({.bodyKind = MirBodyKind::Function,
                               .owner = function.id,
                               .block = block,
                               .instruction = instruction,
                               .message = std::move(message)});
    };
    if (!function.async) {
      if (body.asyncResume)
        reject("an async resume body has no frame record");
      continue;
    }
    const MirAsyncFunction &async = *function.async;
    const MirAsyncFrame &frame = async.frame;
    if (!body.async || !body.asyncResume ||
        body.kind != MirBodyKind::Function ||
        async.resultType != body.returnType ||
        function.returnType.kind != SemanticType::Class ||
        function.returnType.arguments.size() != 1 ||
        function.returnType.arguments.front() != async.resultType) {
      reject("an async frame record does not describe its resume body");
      continue;
    }
    if (async.completionTarget != function.asyncCompletionTarget) {
      reject("an async frame names another completion hook than its "
             "function's");
      continue;
    }
    if (async.completionTarget) {
      const MirFunctionInstance *completion =
          program.findFunctionInstance(*async.completionTarget);
      if (completion == nullptr ||
          completion->returnType != SemanticType::Void ||
          completion->parameterTypes.size() != 1 ||
          completion->parameterTypes.front().kind != SemanticType::Class) {
        reject("an async frame names an invalid completion hook");
        continue;
      }
    }

    // States: 1..n in order, each the suspension block's stored state and
    // its resume edge, and no other suspension in the body.
    std::set<MirBlockId> suspensions;
    std::vector<MirBlockId> resumes;
    bool statesValid = true;
    for (std::size_t index = 0; index < frame.states.size(); ++index) {
      const MirAsyncState &row = frame.states[index];
      const MirBlock *block = body.findBlock(row.suspendBlock);
      const MirInstruction *store =
          block == nullptr || block->instructions.size() != 1
              ? nullptr
              : &block->instructions.front();
      const std::uint64_t *stored =
          store == nullptr || store->operands.size() != 1 ||
                  !store->operands.front().literal
              ? nullptr
              : std::get_if<std::uint64_t>(&*store->operands.front().literal);
      if (row.index != index + 1 || block == nullptr ||
          block->terminator.kind != MirTerminatorKind::SuspendReturn ||
          block->terminator.target != row.resumeBlock ||
          block->terminator.hirValue != row.await || store == nullptr ||
          store->kind != MirInstructionKind::AsyncStoreState ||
          stored == nullptr || *stored != row.index ||
          !suspensions.insert(row.suspendBlock).second) {
        reject("async frame state " + std::to_string(index + 1) +
                   " does not match its suspension",
               row.suspendBlock);
        statesValid = false;
        break;
      }
      resumes.push_back(row.resumeBlock);
    }
    if (!statesValid)
      continue;
    for (const MirBlock &block : body.blocks)
      if ((block.terminator.kind == MirTerminatorKind::SuspendReturn &&
           !suspensions.contains(block.id)) ||
          block.terminator.kind == MirTerminatorKind::Suspend) {
        reject("an async resume body suspends outside its frame table",
               block.id);
        statesValid = false;
      }
    const MirBlock *dispatch = body.findBlock(frame.dispatchBlock);
    if (dispatch == nullptr || body.entry != frame.dispatchBlock ||
        dispatch->terminator.kind != MirTerminatorKind::ResumeDispatch ||
        dispatch->terminator.target != frame.initialBlock) {
      reject("an async resume body is not entered through its state dispatch",
             frame.dispatchBlock);
      continue;
    }
    if (!statesValid)
      continue;

    // Frame instructions appear only where the table puts them.
    for (const MirBlock &block : body.blocks)
      for (const MirInstruction &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        if ((instruction.kind == MirInstructionKind::AsyncLoadState &&
             block.id != frame.dispatchBlock) ||
            (instruction.kind == MirInstructionKind::AsyncStoreState &&
             !suspensions.contains(block.id)) ||
            (instruction.kind == MirInstructionKind::AsyncComplete &&
             instruction.functionTarget != async.completionTarget))
          reject("an async frame instruction is outside its frame position",
                 block.id, instruction.id);
      }

    // Residency, re-derived from the resume body. The dispatch's state value
    // is read where it is defined, so the derivation over the virtual CFG
    // is the one the body had before lowering.
    const FrameDerivation expected = deriveFrameSlots(function, body, resumes);
    if (async.ramp.parameterSlots != expected.parameterSlots) {
      reject("the async ramp does not move each parameter into its frame "
             "slot");
      continue;
    }
    const auto describe = [](const MirAsyncSlot &slot) {
      switch (slot.kind) {
      case MirAsyncSlotKind::Parameter:
        return "parameter binding " + std::to_string(slot.binding);
      case MirAsyncSlotKind::Place:
        return "root place " + std::to_string(slot.place);
      case MirAsyncSlotKind::Loan:
        return "loan " + std::to_string(slot.loan);
      case MirAsyncSlotKind::Value:
        return "value " + std::to_string(slot.value);
      }
      return std::string("an unknown slot");
    };
    bool slotsValid = true;
    for (std::size_t index = 0;
         index < std::max(frame.slots.size(), expected.slots.size()); ++index) {
      if (index < frame.slots.size() && index < expected.slots.size() &&
          frame.slots[index] == expected.slots[index])
        continue;
      reject(index < expected.slots.size()
                 ? "async frame slot " + std::to_string(index) +
                       " does not hold " + describe(expected.slots[index]) +
                       ", which is live across a suspension"
                 : "async frame slot " + std::to_string(index) +
                       " holds nothing live across a suspension");
      slotsValid = false;
      break;
    }
    if (!slotsValid)
      continue;
    for (const MirPlace &place : body.places)
      if (place.frameSlot != expectedFrameSlot(expected, place)) {
        reject("place " + std::to_string(place.id) +
               " is not stored in its root's frame slot");
        break;
      }
  }
  return result;
}

} // namespace lang
