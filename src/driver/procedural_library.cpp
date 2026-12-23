#include "procedural_library.h"
#include "../compiler/procedural_services.h"
#include "file_digest.h"
#include "gti/driver/artifact.h"
#include "gti/driver/process.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <source_location>
#include <stdexcept>
#include <string>
#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace lang::driver {
namespace {
using namespace macro_abi;
using Packet = std::array<uint64_t, Words>;
// Names the decoder check that refused the response by its source line.
[[noreturn]] void
invalid(std::source_location at = std::source_location::current()) {
  throw std::runtime_error(
      "invalid procedural host response (driver/procedural_library.cpp:" +
      std::to_string(at.line()) + ")");
}

const MirInstruction *locate(const ProceduralLowering &plan, uint64_t owner,
                             uint64_t block, uint64_t instruction) {
  const auto *body = findMirBody(plan.mir(), plan.address(owner));
  if (!body)
    invalid();
  const auto *bb = body->findBlock(block);
  if (!bb || bb->id != block)
    invalid();
  if (!instruction)
    return nullptr;
  for (const auto &op : bb->instructions)
    if (op.id == instruction)
      return &op;
  invalid();
}

// Whether a cleanup selects a payload enum's variant by reading its tag.
bool activePayloadEnum(const MirDropType &item) {
  if (item.type.kind == SemanticType::Enum && item.requiresActiveCleanup)
    return true;
  return std::ranges::any_of(item.aggregate, [](const auto &child) {
    return activePayloadEnum(child);
  });
}

// A drop consumes one level per active recipe, then another for the
// selected source body. Implicit levels name the block with no instruction.
bool cleanupAt(const MirDropType *item, size_t depth,
               std::optional<HirDestructorInstanceId> expected = {},
               bool source = false) {
  if (!item || !item->requiresActiveCleanup || !depth)
    return false;
  if (item->type.kind == SemanticType::UniqueOwner && item->destructor)
    return depth == 1
               ? !source && !expected
               : depth == 2 && (!expected || item->destructor == expected);
  if (depth == 1)
    return (!item->fixedArray || (!source && !expected)) &&
           (!source || item->destructor) &&
           (!expected || item->destructor == expected);
  for (auto &child : item->aggregate)
    if (cleanupAt(&child, depth - 1, expected, source))
      return true;
  return false;
}

MirConstantEvaluation decode(const ProceduralLowering &plan,
                             std::span<const uint64_t> req, uint32_t status) {
  MirConstantEvaluation result;
  result.steps = req[Steps];
  if (status == Success) {
    const auto value = std::bit_cast<int64_t>(req[Result]);
    if (req[Failure] || req[Depth] || req[Site] || req[Detail] || req[Owner] ||
        req[Block] || req[Instruction] || result.steps > req[StepLimit] ||
        value < INT32_MIN || value > INT32_MAX)
      invalid();
    result.value =
        ConstantInteger{value < 0,
                        static_cast<uint64_t>(value < 0 ? -value : value),
                        {32, true}};
    return result;
  }
  if (status != Failed || !req[Failure] ||
      (plan.isMacro() ? req[Depth] > maxSyntaxDepth()
                      : req[Depth] >= maxFrames) ||
      req[Result])
    invalid();
  auto callee = req[Owner];
  const bool receiver =
      req[Failure] ==
          static_cast<unsigned>(ConstantEvaluationFailure::ResourceLimit) &&
      req[Detail] == ReceiverBudget;
  const auto *origin =
      receiver ? nullptr : locate(plan, callee, req[Block], req[Instruction]);
  result.body = plan.address(callee);
  result.function =
      result.body.kind == MirBodyKind::Function ? result.body.owner : 0;
  result.block = req[Block];
  result.instruction = req[Instruction];
  const bool storage = plan.isMacro() && origin && !req[Site] && result.steps &&
                       result.steps <= req[StepLimit] &&
                       req[Depth] < req[DepthLimit];
  // A terminator reading a pointer's whole referent (a switch on *p): its
  // resolve finds the referent ended, or outside the variant an address
  // below a payload node selects (Storage::Resolve).
  const auto *failedBlock =
      plan.isMacro() && !origin && !receiver && !req[Instruction]
          ? findMirBody(plan.mir(), result.body)->findBlock(req[Block])
          : nullptr;
  const bool terminal =
      failedBlock && !req[Site] && result.steps &&
      result.steps <= req[StepLimit] && req[Depth] < req[DepthLimit] &&
      procedural::terminalRawRead(*findMirBody(plan.mir(), result.body),
                                  *failedBlock);
  // A terminator reading a designator, or a place below the receiver, in a
  // unit whose accesses check variants (Storage::CheckPath).
  const bool terminalVariant =
      failedBlock && !req[Site] && result.steps &&
      result.steps <= req[StepLimit] && req[Depth] < req[DepthLimit] &&
      plan.checksVariants() && failedBlock->terminator.value &&
      (procedural::readsDesignator(*findMirBody(plan.mir(), result.body),
                                   *failedBlock->terminator.value) ||
       procedural::readsReceiver(*findMirBody(plan.mir(), result.body),
                                 *failedBlock->terminator.value));
  // An access whose path may cross a payload node, in such a unit.
  const auto variantAccess = [&] {
    if (!storage || !plan.checksVariants())
      return false;
    const auto *checked = findMirBody(plan.mir(), result.body);
    return procedural::checksDesignator(*checked, *origin) ||
           procedural::readsReceiver(*checked, *origin) ||
           (origin->kind == MirInstructionKind::Assign && origin->destination &&
            [&] {
              MirOperand written{};
              written.place = *origin->destination;
              return procedural::readsDesignator(*checked, written);
            }());
  };
  const bool cast = storage && origin->operation == MirOperation::Convert &&
                    origin->info.type.kind == SemanticType::RawPointer;
  const bool offset =
      storage && (origin->operation == MirOperation::PointerAdd ||
                  origin->operation == MirOperation::PointerSubtract);
  const bool region = storage && plan.storageCall(*origin);
  const bool release =
      region && origin->intrinsic == IntrinsicKind::ConstantRelease;
  const bool allocate =
      (region && origin->intrinsic == IntrinsicKind::ConstantAllocate) ||
      (storage && (origin->kind == MirInstructionKind::AllocateObject ||
                   origin->intrinsic == IntrinsicKind::AllocateUniqueOwner));
  const bool relocation =
      region && (origin->intrinsic == IntrinsicKind::ObjectRelocate ||
                 origin->intrinsic == IntrinsicKind::ObjectRelocateOwned ||
                 origin->intrinsic == IntrinsicKind::ObjectRelocateRange);
  // Main's constant text storage (Storage::ConstructText, DestroyChars).
  const bool constructText =
      region && origin->intrinsic == IntrinsicKind::ConstantConstructText;
  const bool destroyChars =
      region && origin->intrinsic == IntrinsicKind::ConstantDestroyChars;
  // The first use of a constant allocates it in the request, which can
  // exceed the heap limit (Storage::ConstantUse, and ChargeRead for the
  // constants a read of a holder's copy addresses).
  const bool constantUse = [&] {
    const auto *checked = findMirBody(plan.mir(), result.body);
    if (!checked || req[Site] || !result.steps ||
        result.steps > req[StepLimit] || req[Depth] >= req[DepthLimit] ||
        (!origin && !failedBlock))
      return false;
    // In a macro with holders, any read can land in a holder's copy and
    // first-use the constants its addresses name (ChargeRead): a place, a
    // loan or a value that designates a place. A body's entry reads the
    // sources of its entry loans.
    const bool holders =
        plan.isMacro() && !plan.addressHoldingConstants().empty();
    const auto named = [&](const MirOperand &operand) {
      if (holders && operand.kind != MirOperandKind::Constant)
        return true;
      const auto *place =
          operand.place ? checked->findPlace(operand.place) : nullptr;
      return place && place->root == MirPlaceRootKind::Symbol &&
             findMirConstantStorage(plan.mir(), place->symbol);
    };
    if (!origin)
      return (failedBlock->terminator.value &&
              named(*failedBlock->terminator.value)) ||
             (holders && failedBlock->id == checked->entry &&
              std::ranges::any_of(checked->loans,
                                  [](const auto &loan) { return loan.entry; }));
    return std::ranges::any_of(origin->operands, named) ||
           (origin->receiver && named(*origin->receiver));
  }();
  if (req[Failure] ==
      static_cast<unsigned>(ConstantEvaluationFailure::ResourceLimit)) {
    // Which message the evaluator gives: "Constant MIR execution-step limit
    // exceeded." when the step that does not fit is an instruction's
    // dispatch (steps = limit + 1), forming an address (its pointer step,
    // after an element-pointer projection that ran out is ignored), or a
    // bulk count (bytes, text, a range or relocation); any other charge
    // inside an instruction stops at the limit with no detail, which reports
    // the bounded evaluation limit. Each budget kind below keeps that rule.
    result.failure = ConstantEvaluationFailure::ResourceLimit;
    if (req[Site] && req[Detail] != CleanupPathBudget)
      invalid();
    if (req[Detail] == CleanupPathBudget) {
      // A cleanup reading its destructor's receiver ran out, as the
      // evaluator's read does, at the limit. The path's length is a run-time
      // value the packet does not carry, so whether it exceeded the steps
      // left is checked by procedural_decoder_witnesses (the budget below
      // and at each cleanup witness's length), not here.
      const auto level = req[Site];
      const auto *recipe =
          origin ? plan.cleanup(result.body, *origin) : nullptr;
      // Only a replaced place has its own path at level 0: a dropped
      // local's is empty, and std::destroy_at reaches a destructor only on
      // a whole object or a region slot, whose path is empty too (on a
      // field or element it is outside the profile, in both engines).
      const bool placed =
          origin && origin->kind == MirInstructionKind::CleanupBeforeAssign;
      if (!plan.isMacro() || !recipe || level > maxSyntaxDepth() ||
          req[Depth] + 1 >= req[DepthLimit] || result.steps != req[StepLimit] ||
          result.steps < level + 2 || !cleanupAt(recipe, level + 1, {}, true) ||
          !procedural::destructorOnPath(plan.mir(), *recipe, level + 1, placed))
        invalid();
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    } else if (receiver) {
      auto *fn = plan.mir().findFunctionInstance(callee);
      if (!plan.isMacro() || !fn || fn->id != callee || !fn->owner ||
          fn->staticMember || req[Block] || req[Instruction] ||
          result.steps != req[StepLimit])
        invalid();
      // As in the evaluator (since PR 1155): a step limit reached while
      // checking the receiver is reported as the step limit alone.
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    } else if ((req[Detail] == DispatchBudget &&
                result.steps == req[StepLimit] + 1) ||
               (req[Detail] == AddressBudget && origin && plan.isMacro() &&
                origin->operation == MirOperation::AddressOf &&
                result.steps == req[StepLimit] &&
                req[Depth] < req[DepthLimit])) {
      result.exhaustedLimit = &CompileLimits::constexprSteps;
      result.detail = "Constant MIR execution-step limit exceeded.";
    } else if (storage && req[Detail] == PayloadSelectBudget &&
               result.steps == req[StepLimit]) {
      const auto *recipe = plan.cleanup(result.body, *origin);
      if (!recipe || !activePayloadEnum(*recipe))
        invalid();
      // A payload enum's cleanup selecting its active variant ran out, as
      // the evaluator's projection does: since main's ff8fe0f1e destroy()
      // forwards that failure, so it is the step limit, not invalid
      // operands.
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    } else if (storage && req[Detail] == HeapBudget &&
               (allocate || cast ||
                (plan.hasOwners() &&
                 origin->kind == MirInstructionKind::Assign))) {
      // The logical heap limit is independent of the step and depth limits.
    } else if (req[Detail] == HeapBudget && constantUse) {
      // The constant's allocation, as the evaluator's storageLocation.
    } else if (storage && req[Detail] == RegionBudget && cast &&
               req[StepLimit] - result.steps < MirConstantLimits{}.heapUnits) {
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    } else if (storage && req[Detail] == RebuildBudget &&
               (origin->kind == MirInstructionKind::Assign ||
                origin->intrinsic == IntrinsicKind::UniqueOwnerSwap ||
                origin->intrinsic == IntrinsicKind::TextViewNarrow) &&
               plan.canRebuild(req[StepLimit] - result.steps)) {
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    } else if (storage && req[Detail] == RangeBudget &&
               (relocation || constructText || destroyChars)) {
      result.exhaustedLimit = &CompileLimits::constexprSteps;
      result.detail = "Constant MIR execution-step limit exceeded.";
    } else if (req[Detail] == ValueBudget || req[Detail] == FieldBudget ||
               req[Detail] == PathBudget) {
      auto work = plan.work(result.body, req[Block], origin);
      if (result.steps > req[StepLimit] || req[Depth] >= req[DepthLimit] ||
          (req[Detail] == ValueBudget
               ? (!work.value || result.steps != req[StepLimit])
           : req[Detail] == PathBudget
               ? (!work.path || result.steps == 0 ||
                  req[StepLimit] - result.steps >= result.steps)
               : work.bulk <= req[StepLimit] - result.steps))
        invalid();
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    } else if (req[Detail] == ArgumentBudget &&
               result.steps == req[StepLimit] && !origin) {
      result.exhaustedLimit = &CompileLimits::constexprSteps;
      result.detail =
          "Constant argument does not have the exact parameter type.";
    } else if (result.steps <= req[StepLimit] &&
               ((req[Detail] == DepthBudget && req[Depth] == req[DepthLimit] &&
                 !origin) ||
                // A cleanup is one level below its caller whatever object
                // it reaches, so the first one to run fails.
                (req[Detail] == CleanupDepthBudget &&
                 req[Depth] + 1 == req[DepthLimit] && origin &&
                 cleanupAt(plan.cleanup(result.body, *origin), 1)))) {
      result.exhaustedLimit = &CompileLimits::constexprDepth;
      result.detail = "The constexpr call depth exceeded the compiler limit.";
      // As in the evaluator, a call refused at its own entry never entered
      // its body: the failure is reported at the call, not inside the callee.
      // A cleanup's depth failure happens inside its caller's body.
      result.entered = req[Detail] != DepthBudget;
    } else
      invalid();
  } else if (req[Failure] ==
                 static_cast<unsigned>(
                     ConstantEvaluationFailure::UnsupportedExpression) &&
             plan.refusesConstruction(result.body)) {
    if (!req[Depth] || req[Depth] > req[DepthLimit] || !result.steps ||
        result.steps > req[StepLimit] || req[Site] || req[Detail] ||
        req[Instruction] ||
        req[Block] != findMirBody(plan.mir(), result.body)->entry)
      invalid();
    result.block = 0;
    result.failure = ConstantEvaluationFailure::UnsupportedExpression;
  } else if (req[Failure] ==
                 static_cast<unsigned>(
                     ConstantEvaluationFailure::UnsupportedExpression) &&
             req[Detail] == UnpublishedPath) {
    // Emitted code read a stored reference carrier its constructor never
    // published. That is a compiler defect, never a property of the macro.
    throw std::logic_error(
        "procedural host: a stored reference field's path was read before "
        "its constructor published it");
  } else if (req[Failure] ==
                 static_cast<unsigned>(
                     ConstantEvaluationFailure::UnsupportedExpression) &&
             req[Detail] == UncheckedVariant) {
    // A path through a payload node whose variants native code could not
    // check: a refusal, never a value.
    if (!terminalVariant && !variantAccess())
      invalid();
    result.failure = ConstantEvaluationFailure::UnsupportedExpression;
    result.detail = procedural::outsideProfile;
  } else if (req[Failure] ==
                 static_cast<unsigned>(
                     ConstantEvaluationFailure::UnsupportedExpression) &&
             req[Detail] == UnrootedAddress) {
    // Only a receiver-rooted address may lack a root; any other is a
    // compiler defect, never a property of the macro.
    throw std::logic_error(
        "procedural host: an address was formed with no registered root, "
        "capture or owner");
  } else if (req[Failure] ==
                 static_cast<unsigned>(
                     ConstantEvaluationFailure::UnsupportedExpression) &&
             origin && !req[Detail] &&
             plan.refusal(*origin) ==
                 ConstantEvaluationFailure::UnsupportedExpression) {
    // Refused when reached (ProceduralLowering::refusal).
    if (req[Site] || !result.steps || result.steps > req[StepLimit] ||
        req[Depth] >= req[DepthLimit])
      invalid();
    result.failure = ConstantEvaluationFailure::UnsupportedExpression;
    result.detail = procedural::outsideProfile;
  } else if (req[Failure] ==
             static_cast<unsigned>(
                 ConstantEvaluationFailure::UnsupportedExpression)) {
    invalid();
  } else if (storage &&
             req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::UnsupportedType) &&
             req[Detail] == IndexedLifetime &&
             (origin->intrinsic == IntrinsicKind::ObjectTake ||
              origin->intrinsic == IntrinsicKind::ObjectConstruct ||
              origin->intrinsic == IntrinsicKind::ObjectConstructOwned ||
              origin->intrinsic == IntrinsicKind::ObjectInitializeOwned ||
              origin->intrinsic == IntrinsicKind::ObjectRelocate ||
              origin->intrinsic == IntrinsicKind::ObjectRelocateOwned ||
              origin->intrinsic == IntrinsicKind::ObjectRelocateRange ||
              origin->intrinsic == IntrinsicKind::ObjectDestroy ||
              origin->intrinsic == IntrinsicKind::ConstantConstructText ||
              origin->intrinsic == IntrinsicKind::ConstantDestroyChars)) {
    result.failure = ConstantEvaluationFailure::UnsupportedType;
    // Take and relocation match the evaluator's own refusals; the other
    // forms are still narrower than the evaluator (findings G4).
    const bool relocate =
        origin->intrinsic == IntrinsicKind::ObjectRelocate ||
        origin->intrinsic == IntrinsicKind::ObjectRelocateOwned ||
        origin->intrinsic == IntrinsicKind::ObjectRelocateRange;
    result.detail =
        origin->intrinsic == IntrinsicKind::ObjectTake
            ? "Constant evaluation cannot take an element or field out of "
              "its enclosing object."
        : relocate ? "Constant evaluation cannot relocate an element or field "
                     "on its own."
                   : "Indexed object lifetime is outside the native procedural "
                     "profile.";
  } else if (storage &&
             req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::UnsupportedType) &&
             cast && !req[Detail]) {
    result.failure = ConstantEvaluationFailure::UnsupportedType;
  } else if (terminal && !req[Detail] &&
             (req[Failure] ==
                  static_cast<unsigned>(
                      ConstantEvaluationFailure::NonConstantReference) ||
              // Another variant than an address below a payload node
              // selects: only a unit that borrows a variant's field forms
              // one.
              (plan.borrowsPayloads() &&
               req[Failure] ==
                   static_cast<unsigned>(
                       ConstantEvaluationFailure::InvalidOperands)))) {
    result.failure = static_cast<ConstantEvaluationFailure>(req[Failure]);
    if (result.failure == ConstantEvaluationFailure::NonConstantReference)
      result.detail = procedural::outsideProfile;
  } else if (terminalVariant && !req[Detail] &&
             req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::InvalidOperands)) {
    // The variant a terminator's designator selects is no longer held.
    result.failure = ConstantEvaluationFailure::InvalidOperands;
  } else if (failedBlock && !req[Site] && !req[Detail] && result.steps &&
             result.steps <= req[StepLimit] && req[Depth] < req[DepthLimit] &&
             req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::InvalidOperands) &&
             procedural::locatesByIndexOrLoan(
                 *findMirBody(plan.mir(), result.body),
                 failedBlock->terminator)) {
    // A terminator operand formed from an index outside its array, or
    // read through a marked loan slot (the procedural index invariant).
    result.failure = ConstantEvaluationFailure::InvalidOperands;
  } else if (storage &&
             req[Failure] ==
                 static_cast<unsigned>(
                     ConstantEvaluationFailure::NonConstantReference)) {
    const bool borrowedArray =
        origin->kind == MirInstructionKind::CallInput &&
        origin->operands.size() == 1 && origin->operands.front().place &&
        (origin->operands.front().kind == MirOperandKind::BorrowRead ||
         origin->operands.front().kind == MirOperandKind::BorrowWrite) &&
        origin->operands.front().type.kind == SemanticType::Reference &&
        origin->operands.front().type.arguments.size() == 1 &&
        origin->operands.front().type.arguments.front().kind ==
            SemanticType::Array &&
        origin->operands.front().type.arguments.front().arguments.size() == 1 &&
        plan.elementKey(
            origin->operands.front().type.arguments.front().arguments.front());
    const bool designator = procedural::checksDesignator(
        *findMirBody(plan.mir(), result.body), *origin);
    // The address of a part of a pointer's referent resolves the pointer
    // (p[i] as well as *p): a null pointer, a released allocation or a
    // destroyed owned object fails there (Storage::Derive).
    const bool derived =
        procedural::registersStorage(*findMirBody(plan.mir(), result.body),
                                     *origin) &&
        origin->operands.size() == 1 && origin->operands.front().place &&
        procedural::derivedAddress(
            *findMirBody(plan.mir(), result.body)
                 ->findPlace(origin->operands.front().place));
    // A named field write into a registered local (Storage::CheckWrite).
    const auto *written =
        origin->kind == MirInstructionKind::Assign && origin->destination
            ? findMirBody(plan.mir(), result.body)
                  ->findPlace(*origin->destination)
            : nullptr;
    const bool fieldWrite =
        written && written->root == MirPlaceRootKind::Binding &&
        !written->projections.empty() &&
        std::ranges::all_of(written->projections, [](const auto &part) {
          return part.kind == MirProjectionKind::Field ||
                 part.kind == MirProjectionKind::Index;
        });
    // A write reached through a unique owner, a loan or a dereference
    // (Storage::CheckWrite without a root token), inside a part moved out
    // of the object it names: the same condition the write path emits it
    // under.
    const bool referenceWrite =
        written &&
        (procedural::heapMember(*findMirBody(plan.mir(), result.body), *written,
                                true) ||
         (plan.movesFields() &&
          procedural::throughReference(*findMirBody(plan.mir(), result.body),
                                       *written)));
    // An operand read, borrowed or passed on as a loan through a loan or a
    // dereference, or a reference value whose referent is read whole
    // (Storage::CheckMoved without a designator, ProceduralWork::read): a
    // part moved out of the object it names fails there.
    const auto referenceOperand = [&](const MirOperand &operand) {
      const auto *checked = findMirBody(plan.mir(), result.body);
      if (operand.kind == MirOperandKind::Value)
        return operand.type.kind == SemanticType::Reference;
      const auto *place =
          operand.place ? checked->findPlace(operand.place) : nullptr;
      return place &&
             (operand.kind == MirOperandKind::Copy ||
              operand.kind == MirOperandKind::Move ||
              operand.kind == MirOperandKind::BorrowRead ||
              operand.kind == MirOperandKind::BorrowWrite ||
              operand.kind == MirOperandKind::Loan) &&
             procedural::throughReference(*checked, *place);
    };
    const bool referenceRead =
        plan.isMacro() && plan.movesFields() &&
        (std::ranges::any_of(origin->operands, referenceOperand) ||
         (origin->receiver && referenceOperand(*origin->receiver)));
    // A cleanup, or an index guard, that finds its local's lifetime ended.
    const bool ownerCleanup =
        origin->kind == MirInstructionKind::Drop ||
        origin->kind == MirInstructionKind::CleanupBeforeAssign ||
        procedural::indexGuard(*findMirBody(plan.mir(), result.body), *origin);
    // A copy or move of a checked place read by an operand
    // (Storage::CheckValue in the operand load).
    const bool placeRead =
        std::ranges::any_of(origin->operands, [&](const auto &operand) {
          return operand.place &&
                 (operand.kind == MirOperandKind::Copy ||
                  operand.kind == MirOperandKind::Move) &&
                 plan.elementKey(operand.type);
        });
    if (origin->kind != MirInstructionKind::Load && !borrowedArray &&
        !fieldWrite && !referenceWrite && !referenceRead && !ownerCleanup &&
        !designator && !derived && !placeRead && !plan.localAccess(*origin) &&
        !cast && !offset &&
        origin->intrinsic != IntrinsicKind::UniqueOwnerBorrow &&
        origin->intrinsic != IntrinsicKind::UniqueOwnerBorrowMut &&
        (!region || allocate))
      invalid();
    result.failure = ConstantEvaluationFailure::NonConstantReference;
    if (req[Detail] == VacantSlot && region &&
        origin->intrinsic == IntrinsicKind::ObjectDestroy)
      result.detail = "A destroyed object was not alive.";
    else if (req[Detail])
      invalid();
    else
      result.detail = procedural::outsideProfile;
  } else if (storage &&
             req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::InvalidOperands)) {
    const bool restore = origin->intrinsic == IntrinsicKind::RestoreReference;
    const bool comparison =
        (origin->operation == MirOperation::Equal ||
         origin->operation == MirOperation::NotEqual) &&
        origin->operands.size() == 2 &&
        origin->operands[0].type.kind == SemanticType::RawPointer &&
        origin->operands[1].type.kind == SemanticType::RawPointer;
    // A cleanup reading the tag of a payload enum whose lifetime ended
    // (Storage::CheckTag).
    const bool tag =
        (origin->kind == MirInstructionKind::Drop ||
         origin->kind == MirInstructionKind::CleanupBeforeAssign) &&
        plan.cleanup(result.body, *origin) &&
        activePayloadEnum(*plan.cleanup(result.body, *origin));
    // An access through a reference whose path selects a variant its enum
    // no longer holds (Storage::CheckPath with the referent's address).
    const bool variant = variantAccess();
    // An element formed from a runtime index outside its array, or a loan
    // slot holding the null marker (the procedural index invariant).
    const bool carried = procedural::locatesByIndexOrLoan(
        *findMirBody(plan.mir(), result.body), *origin);
    if (!restore && !comparison && !offset && !region && !tag && !variant &&
        !carried && !plan.localAccess(*origin) &&
        origin->operation != MirOperation::PointerDifference &&
        origin->operation != MirOperation::AddressOf)
      invalid();
    if (restore && !req[Detail])
      result.detail = procedural::wrongRestoration;
    else if (req[Detail] == OccupiedSlot && region &&
             origin->intrinsic == IntrinsicKind::ObjectInitializeOwned)
      result.detail = "An object was initialized over a live object.";
    else if (req[Detail] == OccupiedSlot && relocation)
      result.detail =
          "Relocation requires a live source and vacant destination.";
    else if (req[Detail] == OccupiedSlot && constructText)
      result.detail = "Text construction requires vacant character slots.";
    else if (req[Detail] == VacantSlot && destroyChars)
      result.detail = "Character destruction requires live character slots.";
    else if (req[Detail] == OccupiedSlot && region &&
             (origin->intrinsic == IntrinsicKind::ObjectConstruct ||
              origin->intrinsic == IntrinsicKind::ObjectConstructOwned))
      result.detail = "An object was constructed over a live object.";
    else if (req[Detail])
      invalid();
    result.failure = ConstantEvaluationFailure::InvalidOperands;
  } else if (req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::UnsupportedType) &&
             origin &&
             (plan.unstorable(*origin) || plan.refusesAggregate(*origin) ||
              plan.refusal(*origin) ==
                  ConstantEvaluationFailure::UnsupportedType)) {
    // A type constant execution cannot store, or make a default value of,
    // refused where it is reached (ProceduralLowering::refusal).
    if (req[Site] || req[Detail] || !result.steps ||
        result.steps > req[StepLimit] || req[Depth] >= req[DepthLimit])
      invalid();
    result.failure = ConstantEvaluationFailure::UnsupportedType;
  } else if (const auto *body = findMirBody(plan.mir(), result.body);
             !origin && !req[Instruction] && body &&
             body->findBlock(req[Block]) &&
             plan.refusesTerminator(*body, *body->findBlock(req[Block])) ==
                 static_cast<ConstantEvaluationFailure>(req[Failure])) {
    // Refused at a terminator, right after its step
    // (ProceduralLowering::refusesTerminator).
    if (req[Site] || req[Detail] || !result.steps ||
        result.steps > req[StepLimit] || req[Depth] >= req[DepthLimit])
      invalid();
    result.failure = static_cast<ConstantEvaluationFailure>(req[Failure]);
  } else if (req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::UnsupportedType) &&
             plan.refusesEntry(result.body)) {
    // The evaluator refused the body as it entered it, before any argument
    // (the macro's own body is entered before any step).
    if (req[Depth] >= req[DepthLimit] || result.steps > req[StepLimit] ||
        req[Site] || req[Detail] || req[Instruction] ||
        req[Block] != findMirBody(plan.mir(), result.body)->entry)
      invalid();
    result.failure = ConstantEvaluationFailure::UnsupportedType;
    result.detail = plan.refusesEntry(result.body);
  } else if (req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::UnsupportedType) &&
             plan.refusesPackBinding(result.body)) {
    // The evaluator found no storage for a pack of references when it bound
    // the body's parameters, at its entry.
    if (req[Depth] >= req[DepthLimit] || !result.steps ||
        result.steps > req[StepLimit] || req[Site] || req[Detail] ||
        req[Instruction] ||
        req[Block] != findMirBody(plan.mir(), result.body)->entry)
      invalid();
    result.failure = ConstantEvaluationFailure::UnsupportedType;
  } else if (req[Failure] == static_cast<unsigned>(
                                 ConstantEvaluationFailure::RuntimeOnlyCall)) {
    if (!origin ||
        plan.refusal(*origin) != ConstantEvaluationFailure::RuntimeOnlyCall ||
        req[Site] || req[Detail] || !result.steps ||
        result.steps > req[StepLimit] || req[Depth] >= req[DepthLimit])
      invalid();
    result.failure = ConstantEvaluationFailure::RuntimeOnlyCall;
    result.runtimeCallee = *origin->functionTarget;
  } else {
    if (!origin || !req[Site] || result.steps > req[StepLimit] ||
        req[Depth] >= req[DepthLimit])
      invalid();
    for (size_t i = 0; i < origin->definedFailure.localOrigins.size(); ++i)
      if (origin->localFailureSites.at(i) == req[Site])
        for (auto outcome : origin->definedFailure.localOrigins[i].outcomes)
          if (req[Detail] == static_cast<unsigned>(outcome.detail) &&
              req[Failure] == static_cast<unsigned>(
                                  proceduralFailure(*origin, outcome.code)))
            result.failure = proceduralFailure(*origin, outcome.code);
    if (result.failure == ConstantEvaluationFailure::None)
      invalid();
    if (result.failure == ConstantEvaluationFailure::NonConstantReference)
      result.detail = procedural::outsideProfile;
    if (auto check = intrinsicBooleanFailureOutcome(origin->intrinsic);
        check && result.failure == ConstantEvaluationFailure::Panicked)
      result.detail = "Defined failure: " +
                      std::string(definedFailureCodeName(check->code)) + " (" +
                      std::string(definedFailureDetailName(check->detail)) +
                      ").";
    if (origin->intrinsic == IntrinsicKind::StorageBoundsCheck &&
        result.failure == ConstantEvaluationFailure::Panicked)
      result.detail = "Defined failure: index_out_of_bounds.";
  }
  if (release && result.failure != ConstantEvaluationFailure::ResourceLimit)
    result.detail = "Constant storage was released while it still held live "
                    "objects, or was not a live constant allocation.";
  validateProceduralCallers(plan, req, result);
  return result;
}
} // namespace
void validateProceduralCallers(const ProceduralLowering &plan,
                               std::span<const uint64_t> req,
                               MirConstantEvaluation &result) {
  const auto start = plan.isMacro() ? unsigned(SyntaxWords) : unsigned(Trace);
  if (req.size() < start || req[Depth] > (req.size() - start) / 3 ||
      (plan.isMacro() ? req[Depth] > maxSyntaxDepth()
                      : req[Depth] >= maxFrames))
    invalid();
  auto callee = result.body;
  for (auto i = req[Depth]; i > 0; --i) {
    const auto *frame = req.data() + start + 3 * (i - 1);
    const auto *call = locate(plan, frame[0], frame[1], frame[2]);
    if (!call)
      invalid();
    if (callee.kind == MirBodyKind::Function) {
      if (call->kind != MirInstructionKind::Call ||
          call->functionTarget != callee.owner)
        invalid();
    } else if (callee.kind == MirBodyKind::Destructor) {
      // One marker (instruction zero) below the call: its block word holds
      // the recipe level the destructor runs at.
      const auto *recipe = plan.cleanup(plan.address(frame[0]), *call);
      if (i < 2)
        invalid();
      const auto *marker = frame - 3;
      if (marker[2] || marker[0] != frame[0] ||
          (marker[1] & UINT32_MAX) != frame[1] ||
          (marker[1] >> 32) > maxSyntaxDepth())
        invalid();
      if (!cleanupAt(recipe, (marker[1] >> 32) + 1, callee.owner))
        invalid();
      --i;
    } else if (callee.kind != MirBodyKind::Constructor ||
               (call->kind != MirInstructionKind::Construct &&
                !(call->intrinsic == IntrinsicKind::AllocateUniqueOwner &&
                  call->objectAllocation) &&
                call->intrinsic != IntrinsicKind::ObjectConstruct &&
                call->intrinsic != IntrinsicKind::ObjectConstructOwned) ||
               call->constructorTarget != callee.owner)
      invalid();
    callee = plan.address(frame[0]);
    procedural::throughCall(
        plan.mir(), result,
        {callee, static_cast<MirBlockId>(frame[1]), call->id});
  }
  if (callee != MirBodyAddress{MirBodyKind::Function, plan.root()})
    invalid();
}
MirConstantEvaluation decodeProceduralFailure(const ProceduralLowering &plan,
                                              std::span<const uint64_t> req) {
  if (req.size() < (plan.isMacro() ? unsigned(SyntaxWords) : unsigned(Words)))
    invalid();
  return decode(plan, req, Failed);
}

ProceduralLibrary::ProceduralLibrary(const ProceduralObject &object,
                                     const ProceduralLowering &expected,
                                     uint64_t abi, Inspection *inspection)
    : plan(object.plan()) {
  if (plan.isMacro() || abi != macro_abi::version ||
      &expected.mir() != &plan.mir() || expected.symbol() != plan.symbol() ||
      object.bytes().empty() || plan.host() != TargetInfo::host())
    throw std::invalid_argument("incompatible procedural entry");
#if defined(__APPLE__) || defined(__linux__)
  using Clock = std::chrono::steady_clock;
  linkProcedural(
      object, inspection, [&](const auto &library, std::string_view) {
        const auto loading = Clock::now();
        const auto name = plan.symbol();
        handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle)
          throw std::runtime_error(std::string("procedural load failed: ") +
                                   ::dlerror());
        entry = reinterpret_cast<Entry>(::dlsym(handle, name.c_str()));
        if (!entry) {
          ::dlclose(handle);
          throw std::runtime_error("missing private procedural entry");
        }
        if (inspection)
          inspection->load = Clock::now() - loading;
      });
#else
  (void)inspection;
  throw std::runtime_error("unsupported procedural host");
#endif
}
bool ProceduralLinker::current() const {
  for (size_t i = 0; i < files.size(); ++i)
    if (InputStamp::of(files[i]) != stamps[i])
      return false;
  return true;
}
MacLinkerPaths MacLinkerPaths::in(const std::filesystem::path &developer) {
  auto tools = developer / "Toolchains/XcodeDefault.xctoolchain/usr";
  auto sdks = developer / "Platforms/MacOSX.platform/Developer/SDKs";
  std::error_code error;
  if (!std::filesystem::exists(tools, error)) {
    tools = developer / "usr";
    sdks = developer / "SDKs";
  }
  const auto sdk = sdks / "MacOSX.sdk";
  // Darwin requires the system umbrella even with no symbol imports.
  return {tools / "bin/ld", tools / "lib/libtapi.dylib",
          tools / "lib/libcodedirectory.dylib", sdk,
          sdk / "usr/lib/libSystem.tbd"};
}
const std::optional<ProceduralLinker> &proceduralLinker() {
  static const auto found = []() -> std::optional<ProceduralLinker> {
    ProceduralLinker linker;
    // An empty environment: SDKROOT, MACOSX_DEPLOYMENT_TARGET, LD_RUN_PATH
    // and the like change what a linker writes.
    linker.command = {"/usr/bin/env", "-i"};
#if defined(__APPLE__)
    // The selected developer directory, as xcrun finds it.
    namespace fs = std::filesystem;
    std::error_code error;
    fs::path developer = fs::read_symlink("/var/db/xcode_select_link", error);
    if (error) {
      developer = "/Applications/Xcode.app/Contents/Developer";
      if (!fs::exists(developer, error))
        developer = "/Library/Developer/CommandLineTools";
    }
    const auto paths = MacLinkerPaths::in(developer);
    linker.files = {paths.linker, paths.tapi, paths.codeDirectory,
                    paths.system};
    char version[32]{};
    size_t length = sizeof(version) - 1;
    if (::sysctlbyname("kern.osproductversion", version, &length, nullptr, 0))
      return std::nullopt;
#if defined(__aarch64__)
    const char *arch = "arm64";
#else
    const char *arch = "x86_64";
#endif
    linker.command.insert(linker.command.end(),
                          {linker.files.front().string(), "-dylib",
                           "-reproducible", "-arch", arch, "-platform_version",
                           "macos", version, version, "-syslibroot",
                           paths.sdk.string(), paths.system.string()});
#elif defined(__linux__)
    linker.files = {"/usr/bin/ld"};
    linker.command.insert(linker.command.end(), {"/usr/bin/ld", "-shared", "-z",
                                                 "defs", "-z", "noexecstack"});
#else
    return std::nullopt;
#endif
    std::string bytes;
    const auto add = [&](std::string_view field) {
      bytes += std::to_string(field.size()) + ':';
      bytes += field;
    };
    for (const auto &argument : linker.command)
      add(argument);
    for (const auto &file : linker.files) {
      std::string message;
      linker.stamps.push_back(InputStamp::of(file));
      const auto digest = digestFile(file, message);
      if (!digest)
        return std::nullopt;
      add(digest->hash);
    }
    if (!linker.current())
      return std::nullopt;
    linker.identity = std::move(bytes);
    return linker;
  }();
  return found;
}
std::string privateMacroDirectory() {
#if defined(__APPLE__) || defined(__linux__)
  std::error_code error;
  const auto temporary = std::filesystem::temp_directory_path(error);
  if (error) {
    const char *named = std::getenv("TMPDIR");
    throw ProceduralHostUnavailable(
        "there is no temporary directory" +
        (named ? " at TMPDIR=" + std::string(named) : std::string()));
  }
  auto path =
      (std::filesystem::absolute(temporary) / "gti-macro-XXXXXX").string();
  if (!::mkdtemp(path.data())) {
    const std::string reason = std::strerror(errno);
    throw ProceduralHostUnavailable("cannot create a directory in " +
                                    temporary.string() + ": " + reason);
  }
  return path;
#else
  throw ProceduralHostUnavailable("unsupported procedural host");
#endif
}
#if defined(__APPLE__)
constexpr const char *missingLinker =
    "no linker or macOS SDK was found; install the command line tools with "
    "xcode-select --install";
#elif defined(__linux__)
constexpr const char *missingLinker = "no linker was found at /usr/bin/ld";
#endif
void linkProcedural(const ProceduralObject &object,
                    ProceduralLibrary::Inspection *inspection,
                    const LinkedConsumer &consume) {
  const auto &plan = object.plan();
  if (plan.host() != TargetInfo::host() || object.bytes().empty())
    throw std::invalid_argument("incompatible procedural object");
#if defined(__APPLE__) || defined(__linux__)
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  const std::filesystem::path directory(privateMacroDirectory());
  TemporaryArtifact clean(directory, true);
  const auto input = directory / "helper.o";
  TemporaryArtifact cleanInput(input, true);
  if (writeArtifact(input, object.bytes()) != ArtifactWriteStatus::Success)
    throw ProceduralHostUnavailable("cannot write to the temporary directory " +
                                    directory.string());
  // The verified object has one external definition and zero imports.
  // No application startup, runtime, user flags or extra link operands.
  const auto &linker = proceduralLinker();
  if (!linker)
    throw ProceduralHostUnavailable(missingLinker);
  auto command = linker->command;
#if defined(__APPLE__)
  const auto library = directory / "helper.dylib";
  command.insert(command.end(),
                 {"-install_name", "@rpath/" + plan.symbol() + ".dylib",
                  "-exported_symbol", "_" + plan.symbol()});
#else
  const auto library = directory / "helper.so";
#endif
  TemporaryArtifact cleanLibrary(library, true);
  command.insert(command.end(), {input.string(), "-o", library.string()});
  const auto linked =
      invokeProcess(command, {.captureSuccessfulOutput = true,
                              .description = "procedural host link",
                              .timeout = std::chrono::seconds(30),
                              .captureLimit = 65536});
  if (!linked.succeeded())
    throw ProceduralHostUnavailable(
        std::string(linked.timedOut ? "procedural link timed out: "
                                    : "procedural link failed: ") +
        linked.driverDiagnostic.value_or(linked.output));
  const auto finished = Clock::now();
  std::ifstream file(library, std::ios::binary | std::ios::ate);
  if (!file || file.tellg() <= 0 || file.tellg() > 32 * 1024 * 1024)
    throw std::runtime_error("invalid procedural image size");
  std::string bytes(static_cast<size_t>(file.tellg()), '\0');
  if (!file.seekg(0).read(bytes.data(), bytes.size()))
    throw std::runtime_error("cannot read procedural image");
  if (inspection) {
    inspection->link = finished - start;
    inspection->command = command;
    inspection->library = bytes;
  }
  consume(library, bytes);
#else
  (void)inspection;
  (void)consume;
  throw std::runtime_error("unsupported procedural host");
#endif
}
ProceduralLibrary::~ProceduralLibrary() {
#if defined(__APPLE__) || defined(__linux__)
  ::dlclose(handle);
#endif
}
MirConstantEvaluation ProceduralLibrary::invoke(int32_t input, size_t steps,
                                                size_t depth) const {
  Packet request{macro_abi::version, static_cast<uint64_t>(input), steps,
                 depth};
  const auto status = entry(request.data(), request.size());
  if (request[Version] != macro_abi::version ||
      request[Input] != static_cast<uint64_t>(input) ||
      request[StepLimit] != steps || request[DepthLimit] != depth)
    invalid();
  return decode(plan, request, status);
}
} // namespace lang::driver
