#include "mir_declared_stores.h"

#include "mir_body_verification_key.h"
#include "mir_carrier_flow.h"
#include "mir_kept_inputs.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"
#include "mir_verification_support.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lang::mir_detail {
namespace {

// RFC 0004 store contracts: a body stores an input only where its signature's
// lifetimes allow, and a caller keeps protected what a callee may keep. These
// checks read MIR loans and the carrier flow only; text is a borrow like any
// other here (L-OWN-02 phase 4).
class DeclaredStores {
public:
  explicit DeclaredStores(const MirProgram &program)
      : program(program),
        ownAnalysis(activeMirCarrierAnalysis(program)
                        ? nullptr
                        : std::make_unique<MirCarrierAnalysis>(program)),
        carrierAnalysis(ownAnalysis ? *ownAnalysis
                                    : *activeMirCarrierAnalysis(program)),
        keptInputs(program, carrierAnalysis,
                   [this](const MirBody &body) -> const MirCarrierFlow & {
                     return carriers(body);
                   }) {}

  MirVerificationResult verify() {
    for (const auto &function : program.functionInstances()) {
      verifyDeclaredStores(function);
      verifyDispatchedStores(function);
      verifyReferentStores(function.body, function.id);
      verifyMovedBorrows(function.body, function.id);
      verifyHeldBorrows(function.body, function.id);
      verifyUnknownCallStores(function.body, function.id,
                              function.parameterBindings);
      // A virtual call does not name the override it runs.
      verifyUnknownOpaqueStores(function.body, function.id,
                                function.virtualMethod ||
                                        function.overrideMethod
                                    ? std::vector<HirBindingId>{}
                                    : function.parameterBindings);
      verifyUnknownObjectStores(function.body, function.id);
      verifyErasedStores(function.body, function.id);
    }
    for (const auto &constructor : program.constructorInstances()) {
      verifyReferentStores(constructor.body, constructor.id);
      verifyMovedBorrows(constructor.body, constructor.id);
      verifyHeldBorrows(constructor.body, constructor.id);
      verifyUnknownCallStores(constructor.body, constructor.id,
                              constructor.parameterBindings);
      verifyUnknownOpaqueStores(constructor.body, constructor.id,
                                constructor.parameterBindings);
      verifyUnknownObjectStores(constructor.body, constructor.id);
      verifyErasedStores(constructor.body, constructor.id);
    }
    for (const auto &destructor : program.destructorInstances()) {
      verifyReferentStores(destructor.body, destructor.id);
      verifyMovedBorrows(destructor.body, destructor.id);
      verifyHeldBorrows(destructor.body, destructor.id);
      verifyUnknownCallStores(destructor.body, destructor.id, {});
      verifyErasedStores(destructor.body, destructor.id);
      verifyUnknownOpaqueStores(destructor.body, destructor.id, {});
      verifyUnknownObjectStores(destructor.body, destructor.id);
    }
    for (const auto &lambda : program.lambdaInstances()) {
      verifyReferentStores(lambda.body, lambda.id);
      verifyMovedBorrows(lambda.body, lambda.id);
      verifyHeldBorrows(lambda.body, lambda.id);
      verifyUnknownCallStores(lambda.body, lambda.id, lambda.parameterBindings);
      verifyUnknownOpaqueStores(lambda.body, lambda.id,
                                lambda.parameterBindings);
      verifyUnknownObjectStores(lambda.body, lambda.id);
      verifyErasedStores(lambda.body, lambda.id);
    }
    for (const auto &instance : program.classInstances()) {
      verifyReferentStores(instance.fieldInitializers, instance.id);
      verifyReferentStores(instance.staticFieldInitializers, instance.id);
      verifyMovedBorrows(instance.fieldInitializers, instance.id);
      verifyHeldBorrows(instance.fieldInitializers, instance.id);
      verifyHeldBorrows(instance.staticFieldInitializers, instance.id);
      verifyUnknownCallStores(instance.fieldInitializers, instance.id, {});
      verifyUnknownCallStores(instance.staticFieldInitializers, instance.id,
                              {});
      verifyMovedBorrows(instance.staticFieldInitializers, instance.id);
    }
    verifyReferentStores(program.module(), 0);
    verifyMovedBorrows(program.module(), 0);
    verifyHeldBorrows(program.module(), 0);
    verifyUnknownCallStores(program.module(), 0, {});
    verifyErasedStores(program.module(), 0);
    for (const auto &storage : program.threadLocalStorage())
      verifyReferentStores(storage.initializer, storage.symbol);
    return std::move(result);
  }

private:
  const MirProgram &program;
  std::unique_ptr<MirCarrierAnalysis> ownAnalysis;
  MirCarrierAnalysis &carrierAnalysis;
  KeptInputs keptInputs;
  MirVerificationResult result;
  std::unordered_map<const MirBody *, MirCarrierFlow> flows;
  std::vector<std::pair<SemanticType, bool>> opaqueTypes;
  std::unordered_map<std::size_t, MirRetainingStoreEffects> retainingWrites;

  const MirCarrierFlow &carriers(const MirBody &body) {
    auto [flow, fresh] = flows.try_emplace(&body);
    if (fresh)
      flow->second = carrierAnalysis.flow(body);
    return flow->second;
  }

  const MirRetainingStoreEffects &
  retainedBy(const MirFunctionInstance &target) {
    auto [effect, fresh] = retainingWrites.try_emplace(target.id);
    if (fresh)
      effect->second = carrierAnalysis.retainingStores(target.id);
    return effect->second;
  }

  // The binding or receiver that an operand reads or borrows from.
  std::optional<MirCarrierRoot> operandRoot(const MirBody &body,
                                            const MirOperand &operand,
                                            std::size_t depth) {
    const auto placeRoot =
        [&](const auto &self, MirPlaceId id,
            std::size_t limit) -> std::optional<MirCarrierRoot> {
      const auto *place = body.findPlace(id);
      if (!place || place->capture || limit == 0)
        return std::nullopt;
      if (place->root == MirPlaceRootKind::Binding)
        return MirCarrierRoot{place->root, place->binding};
      if (place->root == MirPlaceRootKind::This)
        return MirCarrierRoot{place->root, 0};
      if (place->root == MirPlaceRootKind::Loan)
        if (const auto *loan = body.findLoan(place->loan))
          return self(self, loan->source, limit - 1);
      if (place->root == MirPlaceRootKind::Value)
        return operandRoot(
            body, {.kind = MirOperandKind::Value, .value = place->value},
            limit - 1);
      return std::nullopt;
    };
    if (depth == 0)
      return std::nullopt;
    if (operand.kind == MirOperandKind::Loan) {
      const auto *loan = body.findLoan(operand.loan);
      return loan ? placeRoot(placeRoot, loan->source, depth) : std::nullopt;
    }
    if (operand.kind == MirOperandKind::Value) {
      const auto *producer = mirProducer(body, operand.value);
      if (!producer || producer->operands.empty())
        return std::nullopt;
      return operandRoot(body, producer->operands.front(), depth - 1);
    }
    return placeRoot(placeRoot, operand.place, depth);
  }
  // A body stores an input only where its signature's lifetimes allow (RFC
  // 0004). The stores are derived from the body, so a helper's count too.
  void verifyDeclaredStores(const MirFunctionInstance &function) {
    if (function.declaredStores.empty() ||
        function.definitionKind != MirDefinitionKind::Source ||
        program.checkedPackageDefinition(function.id))
      return;
    const auto input =
        [&](const MirCarrierRoot &root) -> std::optional<std::size_t> {
      if (root.kind == MirPlaceRootKind::This)
        return 0;
      const auto index =
          mirRetainingParameterIndex(function.body, function.parameterTypes,
                                     function.parameterBindings, root);
      return index ? std::optional{*index + 1} : std::nullopt;
    };
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto &writes = retainedBy(function).writeEffects;
        const auto found = writes.find(instruction.id);
        if (instruction.tombstone || found == writes.end())
          continue;
        for (const auto &effect : found->second)
          for (const auto &store : function.declaredStores)
            if (!store.permitted &&
                (store.source == 0 ||
                 (store.source <= function.parameterTypes.size() &&
                  mirTypeMayHoldBorrow(
                      program, function.parameterTypes[store.source - 1]))) &&
                input(effect.destination) == store.destination &&
                input(effect.source) == store.source) {
              result.errors.push_back(
                  {.bodyKind = function.body.kind,
                   .owner = function.id,
                   .block = block.id,
                   .instruction = instruction.id,
                   .message = "a body stores an input its signature's "
                              "lifetimes do not allow",
                   .borrow = {.kind = MirBorrowRejectionKind::UndeclaredStore,
                              .storeDestination = store.destination,
                              .storeSource = store.source}});
              return;
            }
      }
    // A call whose stores are unknown, given both a destination and an input
    // that may not be stored in it, could store it. So could a call whose
    // writes only this body's flow assumes, as for a lambda: the signature
    // check above sees only the writes its summary states.
    const auto &flow = carriers(function.body);
    const auto &stated = retainedBy(function).writeEffects;
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        const bool unknown =
            std::find(flow.incompleteEffectInstructions.begin(),
                      flow.incompleteEffectInstructions.end(),
                      instruction.id) !=
            flow.incompleteEffectInstructions.end();
        const auto assumed = flow.storeTargets.find(instruction.id);
        if (instruction.tombstone ||
            instruction.kind != MirInstructionKind::Call ||
            (!unknown &&
             (assumed == flow.storeTargets.end() || assumed->second.empty() ||
              stated.contains(instruction.id))))
          continue;
        std::set<std::size_t> inputs;
        const auto add = [&](const MirOperand &operand) {
          if (const auto root = operandRoot(function.body, operand, 8))
            if (const auto index = input(*root))
              inputs.insert(*index);
        };
        for (const auto &operand : instruction.operands)
          add(operand);
        if (instruction.receiver)
          add(*instruction.receiver);
        for (const auto &store : function.declaredStores)
          if (!store.permitted && inputs.contains(store.destination) &&
              inputs.contains(store.source) &&
              (store.source == 0 ||
               mirTypeMayHoldBorrow(
                   program, function.parameterTypes[store.source - 1]))) {
            result.errors.push_back(
                {.bodyKind = function.body.kind,
                 .owner = function.id,
                 .block = block.id,
                 .instruction = instruction.id,
                 .message = "unresolved stores may break declared lifetimes",
                 .borrow = {.kind = MirBorrowRejectionKind::UnresolvedStore}});
            return;
          }
      }
  }

  // The type an input root names in `function`: its receiver's class or one
  // of its formals.
  const SemanticType *inputType(const MirFunctionInstance &function,
                                const MirCarrierRoot &root) const {
    if (root.kind == MirPlaceRootKind::This) {
      const auto *record =
          function.owner ? program.findClassInstance(*function.owner) : nullptr;
      return record ? &record->type : nullptr;
    }
    const auto index =
        mirRetainingParameterIndex(function.body, function.parameterTypes,
                                   function.parameterBindings, root);
    return index && *index < function.parameterTypes.size()
               ? &function.parameterTypes[*index]
               : nullptr;
  }

  // Whether every virtual call that can reach `function` is told of a store
  // from input `sourceInput` into input `destinationInput` (numbered as in
  // DeclaredStore) by the lifetimes of the method it names: this one, or one
  // it overrides. A referent store also needs each method to let the body
  // keep a borrow of the referent.
  bool dispatchDeclares(const MirFunctionInstance &function,
                        std::size_t destination, std::size_t source,
                        bool referent) {
    if (!function.owner)
      return false;
    const auto declares = [&](const MirFunctionInstance &method) {
      return std::any_of(method.declaredStores.begin(),
                         method.declaredStores.end(), [&](const auto &store) {
                           return store.destination == destination &&
                                  store.source == source && store.permitted &&
                                  store.assumed &&
                                  (!referent || store.referent);
                         });
    };
    if (!declares(function))
      return false;
    std::set<HirClassInstanceId> ancestors;
    std::vector<HirClassInstanceId> pending{*function.owner};
    while (!pending.empty()) {
      const auto *record = program.findClassInstance(pending.back());
      pending.pop_back();
      if (!record)
        return false;
      for (const auto *bases : {&record->bases, &record->structuralBases})
        for (const auto &base : *bases)
          if (ancestors.insert(base.instance).second)
            pending.push_back(base.instance);
    }
    // A root missing here may still be called from another package.
    std::set<FunctionId> roots(function.virtualRoots.begin(),
                               function.virtualRoots.end());
    roots.erase(function.declaration);
    for (const auto &method : program.functionInstances()) {
      if (method.id == function.id || !method.owner ||
          !ancestors.contains(*method.owner))
        continue;
      const bool related =
          roots.contains(method.declaration) ||
          std::any_of(method.virtualRoots.begin(), method.virtualRoots.end(),
                      [&](FunctionId root) {
                        return std::find(function.virtualRoots.begin(),
                                         function.virtualRoots.end(),
                                         root) != function.virtualRoots.end();
                      });
      if (!related)
        continue;
      if (!declares(method))
        return false;
      roots.erase(method.declaration);
    }
    return roots.empty();
  }

  // A virtual call cannot tell which override it reaches, so a borrow one
  // keeps has no owner its caller could hold unchanged, unless every method
  // the call may name declares that store in its signature (RFC 0004). Text
  // is a borrow like any other here (L-OWN-02 phase 4).
  void verifyDispatchedStores(const MirFunctionInstance &function) {
    if ((!function.virtualMethod && !function.overrideMethod) ||
        function.definitionKind != MirDefinitionKind::Source ||
        program.checkedPackageDefinition(function.id))
      return;
    for (const auto &store : function.declaredStores)
      if (store.referent &&
          !dispatchDeclares(function, store.destination, store.source, true)) {
        result.errors.push_back(
            {.bodyKind = function.body.kind,
             .owner = function.id,
             .block = function.body.entry,
             .message = "override keeps a referent its base does not declare",
             .borrow = {.kind = MirBorrowRejectionKind::DispatchedRetention}});
        return;
      }
    const auto input =
        [&](const MirCarrierRoot &root) -> std::optional<std::size_t> {
      if (root.kind == MirPlaceRootKind::This)
        return 0;
      const auto index =
          mirRetainingParameterIndex(function.body, function.parameterTypes,
                                     function.parameterBindings, root);
      return index ? std::optional{*index + 1} : std::nullopt;
    };
    const auto report = [&](MirBlockId block, MirInstructionId instruction) {
      result.errors.push_back(
          {.bodyKind = function.body.kind,
           .owner = function.id,
           .block = block,
           .instruction = instruction,
           .message = "override keeps a borrow its virtual callers passed",
           .borrow = {.kind = MirBorrowRejectionKind::DispatchedRetention}});
    };
    const auto &retained = retainedBy(function);
    std::set<MirCarrierRoot> destinations;
    for (const auto &effect : retained.effects) {
      if (effect.source == effect.destination)
        continue;
      const auto destination = input(effect.destination);
      const auto source = input(effect.source);
      const auto *type = inputType(function, effect.source);
      if (!type || !mirTypeMayCarryTextOrReference(program, *type))
        continue;
      if (destination && source &&
          dispatchDeclares(function, *destination, *source, false))
        continue;
      destinations.insert(effect.destination);
    }
    const auto outer =
        destinations.empty()
            ? MirOuterStores{}
            : carrierAnalysis.outerStores(
                  function.body, function.parameterTypes,
                  function.parameterBindings,
                  function.staticMember ? std::nullopt : function.owner);
    std::set<MirInstructionId> reported;
    for (const auto &store : outer.stores)
      if (destinations.contains(store.target) &&
          reported.insert(store.instruction).second)
        report(store.block, store.instruction);
    if (!destinations.empty() && reported.empty())
      report(function.body.entry, 0);
    if (retained.complete)
      return;
    // A call whose stores are not resolved may keep a borrow it is passed
    // into storage the override's caller supplied. The flow's retaining
    // inputs say what each such argument holds; one known to hold nothing
    // cannot be kept.
    const auto &flow = carriers(function.body);
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        const auto *target =
            !instruction.tombstone &&
                    instruction.kind == MirInstructionKind::Call &&
                    instruction.dispatch == CallDispatch::Static &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!target || reported.contains(instruction.id) ||
            target->parameterBindings.size() != target->parameterTypes.size())
          continue;
        const auto &effects = retainedBy(*target);
        // Mapping every source to its destination can fail even when
        // ordinary carrier flow proves that no borrow leaves the callee
        // through a store. Keep partial obligations and unknown targets.
        // This says nothing about what the return value may hold.
        if (!effects.complete && effects.effects.empty())
          if (const auto targets = carrierAnalysis.functionTargets(target->id);
              targets && targets->empty())
            continue;
        const auto stored = flow.storeTargets.find(instruction.id);
        // A resolved store into this body's own locals keeps nothing.
        if (effects.complete &&
            (stored == flow.storeTargets.end() ||
             std::none_of(stored->second.begin(), stored->second.end(),
                          [&](const MirCarrierRoot &root) {
                            return mirCallerStorage(function.body, root) ||
                                   mirMovedFormal(function.body, root);
                          })))
          continue;
        const auto inputs = flow.retainingInputs.find(instruction.id);
        for (std::size_t index = 0; index < target->parameterTypes.size() &&
                                    index < instruction.operands.size();
             ++index) {
          // A by-value view the callee may keep; references to storage are
          // destinations, and a carrier's contents move with its summary.
          const auto kind = target->parameterTypes[index].kind;
          if ((kind != SemanticType::StringView &&
               kind != SemanticType::CString) ||
              (effects.complete &&
               std::none_of(effects.effects.begin(), effects.effects.end(),
                            [&](const auto &effect) {
                              return mirRetainingParameterIndex(
                                         target->body, target->parameterTypes,
                                         target->parameterBindings,
                                         effect.source) == index;
                            })))
            continue;
          if (inputs != flow.retainingInputs.end())
            if (const auto held =
                    inputs->second.find({MirPlaceRootKind::Binding,
                                         target->parameterBindings[index]});
                held != inputs->second.end() && held->second &&
                held->second->empty())
              continue;
          report(block.id, instruction.id);
          reported.insert(instruction.id);
          break;
        }
      }
  }

  // By-value classes and payload enums both carry dependencies through their
  // fields. The recursive type query below decides whether a concrete value
  // can actually contain a checked borrow.
  static bool byValueAggregate(const SemanticType &type) {
    return type.kind == SemanticType::Class || type.kind == SemanticType::Enum;
  }

  // Borrows that an object carries move with it. A callee whose stores are
  // not resolved may keep the object, and this body would no longer know it.
  void verifyMovedBorrows(const MirBody &body, std::size_t owner) {
    // Borrows the caller supplied (entry loans) are the caller's: it sees
    // this body's summary, incomplete where the callee's is.
    const auto stored = [&](const MirLoan &loan) {
      return loan.kind == MirLoanKind::Stored && !loan.entry;
    };
    if (std::none_of(body.loans.begin(), body.loans.end(), stored))
      return;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            instruction.kind != MirInstructionKind::Call ||
            instruction.dispatch != CallDispatch::Static ||
            !instruction.functionTarget)
          continue;
        const auto *target =
            program.findFunctionInstance(*instruction.functionTarget);
        if (!target || retainedBy(*target).complete)
          continue;
        for (std::size_t index = 0; index < target->parameterTypes.size() &&
                                    index < instruction.operands.size();
             ++index) {
          if (!byValueAggregate(target->parameterTypes[index]))
            continue;
          const auto &operand = instruction.operands[index];
          const auto *producer = operand.kind == MirOperandKind::Value
                                     ? mirProducer(body, operand.value)
                                     : nullptr;
          if (!producer)
            continue;
          const auto &flow = carriers(body);
          const auto read = flow.reads.find(producer->id);
          if (read == flow.reads.end() || !read->second ||
              std::none_of(read->second->begin(), read->second->end(),
                           [&](MirLoanId id) {
                             const auto *loan = body.findLoan(id);
                             return loan && stored(*loan);
                           }) ||
              !mirTypeMayCarryTextOrReference(program,
                                              target->parameterTypes[index]) ||
              !mirHasMutableRetainingDestination(program, *target))
            continue;
          result.errors.push_back(
              {.bodyKind = body.kind,
               .owner = owner,
               .block = block.id,
               .instruction = instruction.id,
               .message = "moved borrow crosses unresolved retaining effects",
               .borrow = {.kind =
                              MirBorrowRejectionKind::UnrepresentedRetention}});
          break;
        }
      }
  }

  // Whether a loan borrows something for an object to hold, for this body only.
  static bool heldHere(const MirBody &body, MirLoanId id) {
    const auto *loan = body.findLoan(id);
    return loan && loan->kind == MirLoanKind::Stored && !loan->entry &&
           loan->access == AccessMode::ReadOnly && mirBodyDependency(body, id);
  }

  // Text or a reference must stay borrowed for as long as something holds it.
  // That needs the holder's contents to be known, or the loan to name it.
  void verifyHeldBorrows(const MirBody &body, std::size_t owner) {
    if (std::none_of(
            body.loans.begin(), body.loans.end(),
            [&](const MirLoan &loan) { return heldHere(body, loan.id); }))
      return;
    const auto &flow = carriers(body);
    const auto holds = [&](const MirCarriedLoans &held) {
      return held && std::any_of(held->begin(), held->end(), [&](MirLoanId id) {
               return heldHere(body, id);
             });
    };
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        bool lost = false;
        if (const auto hidden = flow.hiddenStores.find(instruction.id);
            hidden != flow.hiddenStores.end())
          for (const auto &[root, held] : hidden->second)
            lost = lost ||
                   (root.kind == MirPlaceRootKind::Binding && held &&
                    std::any_of(held->begin(), held->end(), [&](MirLoanId id) {
                      const auto *loan = body.findLoan(id);
                      return heldHere(body, id) &&
                             std::find(loan->carriers.begin(),
                                       loan->carriers.end(),
                                       root.identity) == loan->carriers.end();
                    }));
        // An object moved into a result whose contents are unknown.
        if (!lost && !instruction.loan &&
            std::find(flow.unknownResults.begin(), flow.unknownResults.end(),
                      instruction.id) != flow.unknownResults.end() &&
            mirTypeMayCarryTextOrReference(program, instruction.info.type))
          for (const auto &operand : instruction.operands) {
            const auto *producer = operand.kind == MirOperandKind::Value
                                       ? mirProducer(body, operand.value)
                                       : nullptr;
            if (!producer || !byValueAggregate(operand.type))
              continue;
            const auto read = flow.reads.find(producer->id);
            lost =
                lost || (read != flow.reads.end() && holds(read->second) &&
                         mirTypeMayCarryTextOrReference(program, operand.type));
          }
        if (lost)
          result.errors.push_back(
              {.bodyKind = body.kind,
               .owner = owner,
               .block = block.id,
               .instruction = instruction.id,
               .message = "held borrow is hidden by unknown contents",
               .borrow = {.kind =
                              MirBorrowRejectionKind::UnrepresentedRetention}});
      }
  }

  // An invocation pointer's signature carries no input-store relation, as
  // Rust's erased `fn` types state none beyond their own lifetimes. A named
  // target that keeps one input's borrows in another, or whose stores are
  // unknown while it could keep a borrow, cannot be converted to one: callers
  // through the pointer would not know to keep that input borrowed.
  void verifyErasedStores(const MirBody &body, std::size_t owner) {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            instruction.intrinsic != IntrinsicKind::FunctionPointerFromItem)
          continue;
        bool erases = false;
        // Where a lambda target's store is written: its first instruction.
        const MirLambdaInstance *lambdaTarget = nullptr;
        MirBlockId lambdaBlock = 0;
        MirInstructionId lambdaInstruction = 0;
        if (instruction.functionPointerFunctionTarget) {
          if (const auto *target = program.findFunctionInstance(
                  *instruction.functionPointerFunctionTarget)) {
            const auto &effects = retainedBy(*target);
            erases = !effects.effects.empty() ||
                     (!effects.complete &&
                      std::any_of(target->parameterTypes.begin(),
                                  target->parameterTypes.end(),
                                  [&](const SemanticType &type) {
                                    return mirTypeMayCarryTextOrReference(
                                        program, type);
                                  }) &&
                      mirHasMutableRetainingDestination(program, *target));
          }
        } else if (instruction.functionPointerLambdaTarget) {
          // Unsafe operations do not discharge the enclosing callable's
          // store obligations. A missing summary cannot certify an empty
          // write set when an argument could retain another input.
          const auto *target =
              program.findLambda(*instruction.functionPointerLambdaTarget);
          const auto targets =
              target ? carrierAnalysis.lambdaTargets(
                           *instruction.functionPointerLambdaTarget)
                     : std::nullopt;
          if (target)
            for (const auto &lambdaBlockRow : target->body.blocks)
              for (const auto &step : lambdaBlockRow.instructions) {
                if (step.tombstone)
                  continue;
                if (!lambdaInstruction) {
                  lambdaBlock = lambdaBlockRow.id;
                  lambdaInstruction = step.id;
                }
              }
          const bool input =
              target &&
              std::any_of(
                  target->parameterTypes.begin(), target->parameterTypes.end(),
                  [&](const SemanticType &type) {
                    return mirTypeMayCarryTextOrReference(program, type);
                  });
          const bool destination =
              target &&
              std::any_of(
                  target->parameterTypes.begin(), target->parameterTypes.end(),
                  [&](const SemanticType &type) {
                    return type.kind == SemanticType::Reference &&
                           type.referenceAccess == AccessMode::Mutable &&
                           mirTypeMayCarryTextOrReference(program, type);
                  });
          erases = input && (targets ? !targets->empty() : destination);
          lambdaTarget = target;
        }
        // The lambda is where the store is written: report it there, not in
        // the generic conversion that erases it.
        if (erases)
          result.errors.push_back(
              {.bodyKind = lambdaTarget ? lambdaTarget->body.kind : body.kind,
               .owner = lambdaTarget ? lambdaTarget->id : owner,
               .block = lambdaTarget ? lambdaBlock : block.id,
               .instruction = lambdaTarget ? lambdaInstruction : instruction.id,
               .message = "callable conversion erases a retaining-input "
                          "contract",
               .borrow = {.kind = MirBorrowRejectionKind::ErasedRetention}});
      }
  }

  // A call or construction whose stores are unknown may keep what it is passed
  // in any storage it is passed. Where it is passed both storage that outlives
  // what it is given and something it may keep, the store would escape the
  // borrow check: no summary states it, so it is rejected. The same holds in
  // every body, whatever kind of callee the call names.
  void verifyUnknownCallStores(const MirBody &body, std::size_t owner,
                               const std::vector<HirBindingId> &formals) {
    const auto &flow = carriers(body);
    if (flow.incompleteEffectInstructions.empty())
      return;
    const auto textType = [](const SemanticType &type) {
      return type.kind == SemanticType::StringView ||
             type.kind == SemanticType::CString;
    };
    const auto bodyLoan = [&](MirLoanId id) {
      return mirBodyDependency(body, id) &&
             !immutableStaticLoan(body, id, &program);
    };
    // Whether storage an operand refers to outlives this body, or may.
    const auto outlives = [&](const MirOperand &operand,
                              const MirCarrierFlow::UnresolvedInput *facts) {
      if (facts && facts->storage && !facts->storage->empty())
        return std::any_of(facts->storage->begin(), facts->storage->end(),
                           [&](const auto &root) {
                             return root == mirCallerReach ||
                                    mirCallerStorage(body, root);
                           });
      const auto root = mirOperandRoot(body, operand);
      return !root || mirCallerStorage(body, *root);
    };
    const auto storage = [&](const MirOperand &operand,
                             const MirCarrierFlow::UnresolvedInput *facts) {
      if (facts && facts->storage && !facts->storage->empty())
        return *facts->storage;
      const auto root = mirOperandRoot(body, operand);
      return root ? std::vector{*root} : std::vector<MirCarrierRoot>{};
    };
    // Whether a closure reaches storage that text can point into.
    const auto lendsCaptured = [&](const MirLambdaInstance &closure) {
      for (std::size_t index = 0; index < closure.captureModes.size() &&
                                  index < closure.captureTypes.size();
           ++index)
        if (isBorrowingCapture(closure.captureModes[index]) &&
            keptInputs.lendsText(closure.captureTypes[index]))
          return true;
      return false;
    };
    struct Destination {
      std::size_t input = 0;
      std::optional<MirCarrierRoot> root;
      // Whether it outlives this body.
      bool outlives = false;
      bool holdsText = false;
      std::vector<MirCarrierRoot> storage;
      // The input holds a reference to it.
      bool held = false;
    };
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            (instruction.kind != MirInstructionKind::Call &&
             instruction.kind != MirInstructionKind::Construct) ||
            std::find(flow.incompleteEffectInstructions.begin(),
                      flow.incompleteEffectInstructions.end(),
                      instruction.id) ==
                flow.incompleteEffectInstructions.end())
          continue;
        const auto *target =
            instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        // A callee whose lifetimes declare its stores is checked by them.
        const bool declared = target && !target->declaredStores.empty();
        const bool sourceCallee =
            target || instruction.lambdaTarget || instruction.constructorTarget;
        const auto inputs = flow.unresolvedInputs.find(instruction.id);
        const auto supplied =
            [&](std::size_t index) -> const MirCarrierFlow::UnresolvedInput * {
          return inputs != flow.unresolvedInputs.end() &&
                         index < inputs->second.size()
                     ? &inputs->second[index]
                     : nullptr;
        };
        std::vector<Destination> destinations;
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index) {
          const auto &operand = instruction.operands[index];
          if (operand.type.kind != SemanticType::Reference ||
              operand.type.referenceAccess != AccessMode::Mutable)
            continue;
          const auto root = mirOperandRoot(body, operand);
          destinations.push_back(
              {index, root, outlives(operand, supplied(index)),
               mirTypeMayCarryTextOrReference(program, operand.type),
               storage(operand, supplied(index))});
        }
        // A mutable receiver is a destination like a mutable reference. What
        // it keeps of a formal, the callers of this body are told.
        if (instruction.receiver && target &&
            target->receiverMutability == ReceiverMutability::Mutable)
          destinations.push_back(
              {KeptInputs::receiver,
               mirOperandRoot(body, *instruction.receiver), false,
               mirTypeMayCarryTextOrReference(program,
                                              instruction.receiver->type),
               storage(*instruction.receiver,
                       supplied(instruction.operands.size()))});
        // What an operand borrows mutably and holds, as a closure does its
        // captures and an object its reference fields, may be stored in.
        const auto *closure =
            instruction.lambdaTarget
                ? program.findLambda(*instruction.lambdaTarget)
                : nullptr;
        const auto addLent = [&](std::size_t index, std::size_t input) {
          const auto *facts = supplied(index);
          if (!facts || !facts->held) {
            // Unknown captures may be anywhere. This body's callers answer
            // for a closure that they supplied.
            const auto &operand = index < instruction.operands.size()
                                      ? instruction.operands[index]
                                      : *instruction.receiver;
            const auto &type = operand.type.kind == SemanticType::Reference
                                   ? operand.type.arguments.front()
                                   : operand.type;
            const auto *captured = type.kind == SemanticType::Lambda
                                       ? program.findLambdaForType(type)
                                       : nullptr;
            const auto root = mirOperandRoot(body, operand);
            if (captured &&
                (!root || (!mirCallerStorage(body, *root) &&
                           std::find(formals.begin(), formals.end(),
                                     root->identity) == formals.end())) &&
                std::find(captured->captureModes.begin(),
                          captured->captureModes.end(),
                          LambdaCaptureMode::BorrowMut) !=
                    captured->captureModes.end())
              destinations.push_back({.input = input,
                                      .outlives = true,
                                      .holdsText = true,
                                      .held = true});
            return;
          }
          for (const auto id : *facts->held) {
            const auto *loan = body.findLoan(id);
            // What a formal brought in, this body's callers answer for.
            if (!loan || loan->entry || loan->access != AccessMode::Mutable)
              continue;
            const auto add = [&](MirPlaceId source) {
              const auto *place = body.findPlace(source);
              const auto root = mirOperandRoot(
                  body, {.kind = MirOperandKind::Copy, .place = source});
              if (place)
                destinations.push_back(
                    {input, root, !root || mirCallerStorage(body, *root),
                     mirTypeMayCarryTextOrReference(program, place->type),
                     root ? std::vector{*root} : std::vector<MirCarrierRoot>{},
                     true});
            };
            add(loan->source);
            for (const auto &dependency : loan->additionalDependencies)
              if (dependency.access == AccessMode::Mutable)
                add(dependency.source);
          }
        };
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index)
          addLent(index, index);
        if (instruction.receiver)
          addLent(instruction.operands.size(),
                  closure ? KeptInputs::closure : KeptInputs::receiver);
        if (destinations.empty())
          continue;
        // Beside a destination of its own, a callee may also be passed an
        // object that this body pointed at another one. Callers answer for
        // their own text, as for a mutable receiver.
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index)
          for (const auto &root :
               keptInputs.connectedTo(body, instruction.operands[index]))
            destinations.push_back(
                {.input = index, .root = root, .storage = {root}});
        // Text whose owner may be this body's: not a literal, and not text
        // the caller supplied (an entry loan or a formal).
        const auto bodyText = [&](const auto &self, const MirOperand &operand,
                                  std::size_t depth) -> bool {
          if (depth == 0)
            return true;
          if (operand.kind == MirOperandKind::Loan) {
            const auto *loan = body.findLoan(operand.loan);
            return !loan || !loan->entry;
          }
          if (operand.kind == MirOperandKind::Value) {
            const auto *producer = mirProducer(body, operand.value);
            if (!producer)
              return true;
            if (producer->literal)
              return false;
            // An argument passes on what its one operand holds.
            if ((producer->kind == MirInstructionKind::CallInput ||
                 producer->kind == MirInstructionKind::Load) &&
                producer->operands.size() == 1)
              return self(self, producer->operands.front(), depth - 1);
            return true;
          }
          const auto *place = body.findPlace(operand.place);
          return !place || place->root != MirPlaceRootKind::Binding ||
                 !place->projections.empty() ||
                 std::find(formals.begin(), formals.end(), place->binding) ==
                     formals.end();
        };
        const auto escapes = [&](std::size_t index, const MirOperand &operand,
                                 std::size_t input) {
          const bool text = textType(operand.type);
          const bool reference = operand.type.kind == SemanticType::Reference;
          const bool lends =
              !text && (input == KeptInputs::closure
                            ? lendsCaptured(*closure)
                            : (reference || input != index) &&
                                  keptInputs.lendsText(operand.type));
          // An object passed to a function by value is judged by the borrows
          // it moves there.
          if (!text &&
              (!sourceCallee || (!reference && input == index && target) ||
               (!lends &&
                !mirTypeMayCarryTextOrReference(program, operand.type))))
            return false;
          const bool holdsClosure =
              input == KeptInputs::closure ||
              operand.type.kind == SemanticType::Lambda ||
              (reference &&
               operand.type.arguments.front().kind == SemanticType::Lambda);
          const auto root = mirOperandRoot(body, operand);
          const auto *facts = supplied(index);
          const bool outer = root && outlives(operand, facts);
          // Whether it holds, or lends, something that this body keeps alive.
          bool local = false;
          bool empty = false;
          if (text) {
            // A literal, or other text with no owner, may be kept anywhere.
            empty = facts && facts->held && facts->held->empty();
            local = bodyText(bodyText, operand, 8);
          } else {
            if (facts && facts->held) {
              local = std::any_of(facts->held->begin(), facts->held->end(),
                                  bodyLoan);
              empty = facts->held->empty() && !lends;
            } else {
              local = !outer || mirStoredInto(flow, *root, bodyLoan);
            }
            local = local || (lends && !outer);
          }
          if (empty)
            return false;
          return std::any_of(
              destinations.begin(), destinations.end(),
              [&](const Destination &destination) {
                // Only a closure may hold text beside a reference to where it
                // stores it.
                if (destination.input == input &&
                    !(destination.held && holdsClosure))
                  return false;
                if (!text && (!destination.holdsText ||
                              (destination.root && destination.root == root)))
                  return false;
                if (!destination.outlives && (!local || declared))
                  return false;
                return !sourceCallee ||
                       keptInputs.calleeKeeps(
                           instruction, input,
                           destination.storage.empty()
                               ? KeptInputs::everywhere
                               : KeptInputs::route(destination.input) |
                                     keptInputs.routesTo(body, instruction,
                                                         destination.storage));
              });
        };
        bool rejected = false;
        for (std::size_t index = 0;
             index < instruction.operands.size() && !rejected; ++index)
          rejected = escapes(index, instruction.operands[index], index);
        if (instruction.receiver && !rejected)
          rejected =
              escapes(instruction.operands.size(), *instruction.receiver,
                      closure ? KeptInputs::closure : KeptInputs::receiver);
        if (!rejected)
          continue;
        result.errors.push_back(
            {.bodyKind = body.kind,
             .owner = owner,
             .block = block.id,
             .instruction = instruction.id,
             .message = "unresolved stores may keep a borrow in caller storage",
             .borrow = {.kind =
                            MirBorrowRejectionKind::UnrepresentedRetention}});
        break;
      }
  }

  // RFC 0003 M6: a value whose borrows no field path of its type names, such
  // as a container whose elements borrow, moves those borrows into whatever
  // keeps it. A call whose own stores are unknown may keep such a value in
  // any storage it can write, and no summary says which, so the loan check
  // could not keep the value's owners borrowed for as long as that storage
  // holds it. Unknown is never "stores nothing": the call is rejected. Calls
  // whose store targets are known are widened by carrier flow instead.
  // `formals` are the parameters that this body's callers answer for: they
  // meet the same unknown call, with what they passed.
  void verifyUnknownOpaqueStores(const MirBody &body, std::size_t owner,
                                 const std::vector<HirBindingId> &formals) {
    const auto &flow = carriers(body);
    if (flow.incompleteEffectInstructions.empty())
      return;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        const bool constructs =
            instruction.kind == MirInstructionKind::Construct &&
            instruction.constructorTarget;
        if (instruction.tombstone ||
            (!constructs && (instruction.kind != MirInstructionKind::Call ||
                             instruction.dispatch != CallDispatch::Static)) ||
            std::find(flow.incompleteEffectInstructions.begin(),
                      flow.incompleteEffectInstructions.end(),
                      instruction.id) ==
                flow.incompleteEffectInstructions.end())
          continue;
        const auto inputs = flow.unresolvedInputs.find(instruction.id);
        const auto none = [](const MirCarriedLoans &loans) {
          return loans && loans->empty();
        };
        const auto callers = [&](const MirCarriedLoans &loans) {
          return loans &&
                 std::none_of(loans->begin(), loans->end(), [&](MirLoanId id) {
                   return mirBodyDependency(body, id);
                 });
        };
        // An argument whose borrows this body made, or that are not known.
        const auto borrows = [&](std::size_t index) {
          const auto &operand = instruction.operands[index];
          if (!opaqueOperand(operand.type))
            return false;
          const auto *facts = inputs != flow.unresolvedInputs.end() &&
                                      index < inputs->second.size()
                                  ? &inputs->second[index]
                                  : nullptr;
          if (facts && none(facts->held) && none(facts->access))
            return false;
          if (formals.empty())
            return !constructs || (facts && facts->held);
          if (facts && callers(facts->held) && callers(facts->access))
            return false;
          const auto root = mirOperandRoot(body, operand);
          return !(root && root->kind == MirPlaceRootKind::Binding &&
                   std::find(formals.begin(), formals.end(), root->identity) !=
                       formals.end()) &&
                 (!constructs || (facts && facts->held));
        };
        bool any = false;
        for (std::size_t index = 0; index < instruction.operands.size();
             ++index)
          any = any || borrows(index);
        if (!any)
          continue;
        const auto *target =
            instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        bool writable = constructs || instruction.lambdaTarget ||
                        (instruction.receiver && target &&
                         receiverAllowsMutation(target->receiverMutability));
        for (const auto &operand : instruction.operands)
          writable =
              writable || (operand.type.kind == SemanticType::Reference &&
                           operand.type.referenceAccess == AccessMode::Mutable);
        if (!writable)
          continue;
        if (target && (retainedBy(*target).complete ||
                       carrierAnalysis.functionTargets(target->id) ||
                       keepsEveryOpaqueInput(instruction, *target) || [&] {
                         std::set<HirFunctionInstanceId> visited;
                         return unresolvedOnlyByDispatch(*target, visited);
                       }()))
          continue;
        result.errors.push_back(
            {.bodyKind = body.kind,
             .owner = owner,
             .block = block.id,
             .instruction = instruction.id,
             .message = "unresolved stores may keep a value that borrows",
             .borrow = {.kind =
                            MirBorrowRejectionKind::UnrepresentedRetention}});
        return;
      }
  }

  // RFC 0003 M6: an interface method that declares no stores, given an
  // object by `mut` reference, may run an override that calls the object's
  // own methods, which keep what the object holds where it reaches. Carrier
  // flow models that input by input when the call's result can hold no
  // borrow. Otherwise its stores are unknown, and no summary says where the
  // override keeps what its inputs hold: unknown is never "stores nothing",
  // so a call whose inputs hold borrows is rejected.
  void verifyUnknownObjectStores(const MirBody &body, std::size_t owner) {
    const auto &flow = carriers(body);
    if (flow.incompleteEffectInstructions.empty())
      return;
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            instruction.kind != MirInstructionKind::Call ||
            instruction.dispatch != CallDispatch::Virtual ||
            !instruction.functionTarget || instruction.lambdaTarget ||
            std::find(flow.incompleteEffectInstructions.begin(),
                      flow.incompleteEffectInstructions.end(),
                      instruction.id) ==
                flow.incompleteEffectInstructions.end())
          continue;
        const auto *target =
            program.findFunctionInstance(*instruction.functionTarget);
        if (!target || !target->declaredStores.empty() ||
            std::none_of(
                instruction.operands.begin(), instruction.operands.end(),
                [&](const MirOperand &operand) {
                  const auto *place = body.findPlace(operand.place);
                  const SemanticType &type =
                      operand.type.kind == SemanticType::Unknown && place
                          ? place->type
                          : operand.type;
                  return type.kind == SemanticType::Reference &&
                         type.referenceAccess == AccessMode::Mutable &&
                         type.arguments.size() == 1 &&
                         type.arguments.front().kind == SemanticType::Class;
                }))
          continue;
        // Inputs known to hold nothing give the override nothing to keep.
        if (const auto read = flow.reads.find(instruction.id);
            read != flow.reads.end() && read->second && read->second->empty())
          continue;
        result.errors.push_back(
            {.bodyKind = body.kind,
             .owner = owner,
             .block = block.id,
             .instruction = instruction.id,
             .message = "unresolved stores may keep what an object holds",
             .borrow = {.kind =
                            MirBorrowRejectionKind::UnrepresentedRetention}});
        return;
      }
  }

  // Whether a partial summary already moves each opaque argument into every
  // storage the call can write, as `vector::push_back` of a container whose
  // elements' cleanup reads a borrow does. Its other unknown effects then
  // cannot keep that argument anywhere the caller does not already account
  // for, as for a carrier element. A pack is not mapped, so it is not kept.
  bool keepsEveryOpaqueInput(const MirInstruction &instruction,
                             const MirFunctionInstance &target) {
    if (target.parameterBindings.size() != target.parameterTypes.size() ||
        target.parameterTypes.size() != instruction.operands.size())
      return false;
    std::vector<MirCarrierRoot> destinations;
    if (instruction.receiver && target.owner && !target.staticMember &&
        receiverAllowsMutation(target.receiverMutability))
      destinations.push_back({MirPlaceRootKind::This, 0});
    std::vector<MirCarrierRoot> inputs;
    for (std::size_t index = 0; index < target.parameterTypes.size(); ++index) {
      const auto &type = target.parameterTypes[index];
      const MirCarrierRoot formal{MirPlaceRootKind::Binding,
                                  target.parameterBindings[index]};
      if (type.kind == SemanticType::Reference &&
          type.referenceAccess == AccessMode::Mutable)
        destinations.push_back(formal);
      if (opaqueOperand(instruction.operands[index].type))
        inputs.push_back(formal);
    }
    const auto &effects = retainedBy(target).effects;
    return !destinations.empty() &&
           std::all_of(inputs.begin(), inputs.end(), [&](const auto &input) {
             return std::all_of(
                 destinations.begin(), destinations.end(),
                 [&](const auto &destination) {
                   return std::any_of(
                       effects.begin(), effects.end(), [&](const auto &effect) {
                         return effect.source == input &&
                                effect.destination == destination;
                       });
                 });
           });
  }

  // Whether the only calls with unknown stores that `function` reaches are
  // virtual ones, as in `int feed(mut Sink& s, std::vector<Guard> g)` that
  // calls `s.put(std::move(g))`. No override may keep what its base does not
  // declare, so nothing keeps such an argument beyond the known stores.
  bool unresolvedOnlyByDispatch(const MirFunctionInstance &function,
                                std::set<HirFunctionInstanceId> &visited) {
    if (!visited.insert(function.id).second)
      return true; // A recursive path adds no store of its own.
    const auto &retained = retainedBy(function);
    if (retained.complete)
      return true;
    if (!retained.otherwiseComplete)
      return false;
    // Recursion below may add summaries, so keep this one's list.
    const auto unresolved = retained.unresolved;
    std::size_t found = 0;
    for (const auto &block : function.body.blocks)
      for (const auto &instruction : block.instructions) {
        if (std::find(unresolved.begin(), unresolved.end(), instruction.id) ==
            unresolved.end())
          continue;
        ++found;
        const auto *target =
            instruction.kind == MirInstructionKind::Call &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!target)
          return false;
        if (instruction.dispatch == CallDispatch::Virtual
                ? !target->declaredStores.empty()
                : !unresolvedOnlyByDispatch(*target, visited))
          return false;
      }
    return found == unresolved.size();
  }

  // Whether a by-value operand of this type holds borrows no field path of
  // its type names. A body asks about the same few types many times.
  bool opaqueOperand(const SemanticType &type) {
    if (type.kind != SemanticType::Class && type.kind != SemanticType::Enum &&
        type.kind != SemanticType::Array)
      return false;
    for (const auto &[known, answer] : opaqueTypes)
      if (known == type)
        return answer;
    const bool answer = opaqueBorrowResult(program, type);
    opaqueTypes.emplace_back(type, answer);
    return answer;
  }

  // A callee whose signature lets it keep a borrow of a reference argument
  // needs that argument kept borrowed. Only two kinds can be: this body's own
  // local, held by a Stored loan and kept in another local, and a read-only
  // reference formal, whose caller answers for it. Anything else is rejected.
  void verifyReferentStores(const MirBody &body, std::size_t owner) {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (!constructedReferentsProtected(body, instruction)) {
          result.errors.push_back(
              {.bodyKind = body.kind,
               .owner = owner,
               .block = block.id,
               .instruction = instruction.id,
               .message = "a construction may keep a borrow that nothing "
                          "protects",
               .borrow = {.kind = MirBorrowRejectionKind::UnprotectedStore}});
          continue;
        }
        const auto *target =
            !instruction.tombstone &&
                    instruction.kind == MirInstructionKind::Call &&
                    instruction.functionTarget
                ? program.findFunctionInstance(*instruction.functionTarget)
                : nullptr;
        if (!target ||
            target->parameterBindings.size() != target->parameterTypes.size())
          continue;
        for (const auto &store : target->declaredStores) {
          // An override's body is unknown, so a store it may perform needs a
          // known input and destination here.
          const bool unresolved =
              instruction.dispatch == CallDispatch::Virtual && store.assumed &&
              !store.referent &&
              !declaredStoreResolved(body, instruction, *target, store);
          if (!unresolved &&
              (!store.referent ||
               referentProtected(body, instruction, *target, store)))
            continue;
          result.errors.push_back(
              {.bodyKind = body.kind,
               .owner = owner,
               .block = block.id,
               .instruction = instruction.id,
               .message = "a call may keep a borrow that nothing protects",
               .borrow = {.kind = MirBorrowRejectionKind::UnprotectedStore}});
          break;
        }
      }
  }

  // A constructor that keeps a reference parameter's referent in the object
  // (a declared store, as `Idx(int&<a> x) { this.items.push_back(...); }`)
  // needs that argument kept borrowed by the object, as a call's stored
  // argument does: this body's own local or a reference formal. An element
  // a call returned, such as `xs[0]`, is neither.
  bool constructedReferentsProtected(const MirBody &body,
                                     const MirInstruction &instruction) {
    if (instruction.tombstone ||
        instruction.kind != MirInstructionKind::Construct ||
        !instruction.constructorTarget)
      return true;
    const auto *constructor =
        program.findConstructorInstance(*instruction.constructorTarget);
    if (!constructor ||
        instruction.operands.size() != constructor->parameterTypes.size() ||
        constructor->parameterBindings.size() !=
            constructor->parameterTypes.size())
      return true;
    const auto &bindings = constructor->parameterBindings;
    for (const auto &row : constructor->body.referentStores) {
      if (row.destination != 0)
        continue;
      const auto found =
          std::find(bindings.begin(), bindings.end(), row.source);
      if (found == bindings.end())
        continue;
      const auto index = static_cast<std::size_t>(found - bindings.begin());
      if (constructor->parameterTypes[index].kind != SemanticType::Reference)
        continue;
      const MirOperand *argument = &instruction.operands[index];
      if (argument->kind == MirOperandKind::Value)
        if (const auto *stage = mirProducer(body, argument->value);
            stage && stage->kind == MirInstructionKind::CallInput &&
            stage->operands.size() == 1)
          argument = &stage->operands.front();
      if (argument->kind == MirOperandKind::Loan
              ? mirReferentFormal(body, argument->loan).has_value()
          : argument->kind == MirOperandKind::BorrowRead
              ? mirReferentFormalPlace(body, argument->place).has_value()
              : false)
        continue;
      const auto localPlace = [&](MirPlaceId id) {
        const auto *place = body.findPlace(id);
        return place && place->root == MirPlaceRootKind::Binding &&
               !place->capture &&
               std::all_of(place->projections.begin(), place->projections.end(),
                           [](const auto &part) {
                             return part.kind == MirProjectionKind::Field;
                           });
      };
      const auto *loan = argument->kind == MirOperandKind::Loan
                             ? body.findLoan(argument->loan)
                             : nullptr;
      if (loan && loan->access == AccessMode::ReadOnly && !loan->entry &&
          localPlace(loan->source))
        continue;
      if (argument->kind == MirOperandKind::BorrowRead &&
          localPlace(argument->place))
        continue;
      return false;
    }
    return true;
  }

  bool declaredStoreResolved(const MirBody &body, const MirInstruction &call,
                             const MirFunctionInstance &target,
                             const DeclaredStore &store) {
    if (store.source == 0 || store.source > call.operands.size())
      return false;
    const auto &type = target.parameterTypes[store.source - 1];
    if (!mirTypeMayHoldBorrow(program, type))
      return true;
    if (store.destination > target.parameterBindings.size())
      return false;
    const MirCarrierRoot destination =
        store.destination == 0
            ? MirCarrierRoot{MirPlaceRootKind::This, 0}
            : MirCarrierRoot{MirPlaceRootKind::Binding,
                             target.parameterBindings[store.destination - 1]};
    return hasResolvedVirtualStore(
        carriers(body), call.id,
        {MirPlaceRootKind::Binding, target.parameterBindings[store.source - 1]},
        destination);
  }

  bool referentProtected(const MirBody &body, const MirInstruction &call,
                         const MirFunctionInstance &target,
                         const DeclaredStore &store) {
    if (store.source == 0 || store.source > call.operands.size() ||
        store.source > target.parameterBindings.size())
      return false;
    const auto &flow = carriers(body);
    const auto writes = flow.storeInputsByTarget.find(call.id);
    const bool resolved =
        writes != flow.storeInputsByTarget.end() && !writes->second.empty();
    const MirOperand *argument = &call.operands[store.source - 1];
    if (argument->kind == MirOperandKind::Value)
      if (const auto *stage = mirProducer(body, argument->value);
          stage && stage->kind == MirInstructionKind::CallInput &&
          stage->operands.size() == 1)
        argument = &stage->operands.front();
    const auto formal = argument->kind == MirOperandKind::Loan
                            ? mirReferentFormal(body, argument->loan)
                        : argument->kind == MirOperandKind::BorrowRead
                            ? mirReferentFormalPlace(body, argument->place)
                            : std::nullopt;
    const auto *loan = argument->kind == MirOperandKind::Loan
                           ? body.findLoan(argument->loan)
                           : nullptr;
    const auto *source = loan ? body.findPlace(loan->source) : nullptr;
    const bool local =
        loan && loan->kind == MirLoanKind::Stored &&
        loan->access == AccessMode::ReadOnly && !loan->entry && source &&
        source->root == MirPlaceRootKind::Binding && !source->capture &&
        std::all_of(source->projections.begin(), source->projections.end(),
                    [](const auto &part) {
                      return part.kind == MirProjectionKind::Field;
                    });
    if (!formal && !local)
      return false;
    const auto declared = [&](const MirCarrierRoot &root) {
      return formal &&
             std::any_of(body.referentStores.begin(), body.referentStores.end(),
                         [&](const MirReferentStore &row) {
                           return row.source == *formal &&
                                  (row.destination == 0
                                       ? root.kind == MirPlaceRootKind::This
                                       : root.kind ==
                                                 MirPlaceRootKind::Binding &&
                                             root.identity == row.destination);
                         });
    };
    // This body passes both on, and its own signature declares the store.
    if (!resolved) {
      const MirOperand *destination =
          store.destination == 0 ? (call.receiver ? &*call.receiver : nullptr)
          : store.destination <= call.operands.size()
              ? &call.operands[store.destination - 1]
              : nullptr;
      const auto root =
          destination ? operandRoot(body, *destination, 8) : std::nullopt;
      return root && declared(*root);
    }
    return std::all_of(
        writes->second.begin(), writes->second.end(), [&](const auto &write) {
          const MirCarrierRoot &root = write.first;
          if (root.kind != MirPlaceRootKind::This &&
              root.kind != MirPlaceRootKind::Binding)
            return false;
          const bool held =
              formal || (write.second &&
                         std::find(write.second->begin(), write.second->end(),
                                   loan->id) != write.second->end());
          if (!mirCallerStorage(body, root) && !mirMovedFormal(body, root))
            return held;
          return declared(root);
        });
  }
};

} // namespace

bool hasResolvedVirtualStore(const MirCarrierFlow &flow, MirInstructionId call,
                             MirCarrierRoot source,
                             MirCarrierRoot destination) {
  const auto stores = flow.mappedVirtualStores.find(call);
  if (stores == flow.mappedVirtualStores.end())
    return false;
  const auto mapped = stores->second.find({source, destination});
  if (mapped == stores->second.end() || !mapped->second)
    return false;
  const auto inputs = flow.retainingInputs.find(call);
  if (inputs == flow.retainingInputs.end())
    return false;
  const auto input = inputs->second.find(source);
  return input != inputs->second.end() && input->second &&
         !input->second->empty();
}

MirVerificationResult verifyMirDeclaredStores(const MirProgram &program) {
  return DeclaredStores(program).verify();
}

} // namespace lang::mir_detail
