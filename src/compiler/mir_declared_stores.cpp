#include "mir_declared_stores.h"

#include "mir_carrier_flow.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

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
                                    : *activeMirCarrierAnalysis(program)) {}

  MirVerificationResult verify() {
    for (const auto &function : program.functionInstances()) {
      verifyDeclaredStores(function);
      verifyDispatchedStores(function);
      verifyReferentStores(function.body, function.id);
      verifyMovedBorrows(function.body, function.id, &function);
      verifyHeldBorrows(function.body, function.id);
      verifyErasedStores(function.body, function.id);
    }
    for (const auto &constructor : program.constructorInstances()) {
      verifyReferentStores(constructor.body, constructor.id);
      verifyMovedBorrows(constructor.body, constructor.id, nullptr);
      verifyHeldBorrows(constructor.body, constructor.id);
      verifyErasedStores(constructor.body, constructor.id);
    }
    for (const auto &destructor : program.destructorInstances()) {
      verifyReferentStores(destructor.body, destructor.id);
      verifyMovedBorrows(destructor.body, destructor.owner, nullptr);
      verifyHeldBorrows(destructor.body, destructor.owner);
      verifyErasedStores(destructor.body, destructor.owner);
    }
    for (const auto &lambda : program.lambdaInstances()) {
      verifyReferentStores(lambda.body, lambda.id);
      verifyMovedBorrows(lambda.body, lambda.id, nullptr);
      verifyHeldBorrows(lambda.body, lambda.id);
      verifyErasedStores(lambda.body, lambda.id);
    }
    for (const auto &instance : program.classInstances()) {
      verifyReferentStores(instance.fieldInitializers, instance.id);
      verifyReferentStores(instance.staticFieldInitializers, instance.id);
      verifyMovedBorrows(instance.fieldInitializers, instance.id, nullptr);
      verifyHeldBorrows(instance.fieldInitializers, instance.id);
      verifyHeldBorrows(instance.staticFieldInitializers, instance.id);
      verifyMovedBorrows(instance.staticFieldInitializers, instance.id,
                         nullptr);
    }
    verifyReferentStores(program.module(), 0);
    verifyMovedBorrows(program.module(), 0, nullptr);
    verifyHeldBorrows(program.module(), 0);
    verifyErasedStores(program.module(), 0);
    for (const auto &storage : program.threadLocalStorage())
      verifyReferentStores(storage.initializer, storage.symbol);
    return std::move(result);
  }

private:
  const MirProgram &program;
  std::unique_ptr<MirCarrierAnalysis> ownAnalysis;
  MirCarrierAnalysis &carrierAnalysis;
  MirVerificationResult result;
  std::unordered_map<const MirBody *, MirCarrierFlow> flows;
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

  const MirInstruction *definition(const MirBody &body, MirValueId id) const {
    const auto *value = body.findValue(id);
    const auto *block =
        value ? body.findBlock(value->definitionBlock) : nullptr;
    if (!block)
      return nullptr;
    const auto found =
        std::find_if(block->instructions.begin(), block->instructions.end(),
                     [&](const auto &i) { return i.id == value->definition; });
    return found == block->instructions.end() ? nullptr : &*found;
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
      const auto *producer = definition(body, operand.value);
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

  // Borrows that an object carries move with it. A callee whose stores are
  // not resolved may keep the object, and this body would no longer know it.
  // `function` is the body's function, when it is one: its inferred ownerless
  // text formals carry nothing of this body (until phase 4 retires them).
  void verifyMovedBorrows(const MirBody &body, std::size_t owner,
                          const MirFunctionInstance *function) {
    const auto stored = [&](const MirLoan &loan) {
      const auto *source = loan.entry ? body.findPlace(loan.source) : nullptr;
      const auto index =
          function && source && source->projections.empty() &&
                  source->root == MirPlaceRootKind::Binding &&
                  (source->type.kind == SemanticType::StringView ||
                   source->type.kind == SemanticType::CString)
              ? mirRetainingParameterIndex(body, function->parameterTypes,
                                           function->parameterBindings,
                                           {source->root, source->binding})
              : std::nullopt;
      return loan.kind == MirLoanKind::Stored &&
             !(index &&
               std::find(function->ownerlessTextParameters.begin(),
                         function->ownerlessTextParameters.end(),
                         *index) != function->ownerlessTextParameters.end());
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
          if (target->parameterTypes[index].kind != SemanticType::Class)
            continue;
          const auto &operand = instruction.operands[index];
          const auto *producer = operand.kind == MirOperandKind::Value
                                     ? definition(body, operand.value)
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
                                       ? definition(body, operand.value)
                                       : nullptr;
            if (!producer || operand.type.kind != SemanticType::Class)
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
  // unknown while it could keep text, cannot be converted to one: callers
  // through the pointer would not know to keep that input borrowed.
  void verifyErasedStores(const MirBody &body, std::size_t owner) {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone ||
            instruction.intrinsic != IntrinsicKind::FunctionPointerFromItem)
          continue;
        bool erases = false;
        if (instruction.functionPointerFunctionTarget) {
          if (const auto *target = program.findFunctionInstance(
                  *instruction.functionPointerFunctionTarget)) {
            const auto &effects = retainedBy(*target);
            erases =
                !effects.effects.empty() ||
                (!effects.complete &&
                 std::any_of(target->parameterTypes.begin(),
                             target->parameterTypes.end(),
                             [&](const SemanticType &type) {
                               return type.kind == SemanticType::StringView ||
                                      type.kind == SemanticType::CString;
                             }) &&
                 mirHasMutableRetainingDestination(program, *target));
          }
        }
        if (erases)
          result.errors.push_back(
              {.bodyKind = body.kind,
               .owner = owner,
               .block = block.id,
               .instruction = instruction.id,
               .message = "callable conversion erases a retaining-input "
                          "contract",
               .borrow = {.kind = MirBorrowRejectionKind::ErasedRetention}});
      }
  }

  // A callee whose signature lets it keep a borrow of a reference argument
  // needs that argument kept borrowed. Only two kinds can be: this body's own
  // local, held by a Stored loan and kept in another local, and a read-only
  // reference formal, whose caller answers for it. Anything else is rejected.
  void verifyReferentStores(const MirBody &body, std::size_t owner) {
    for (const auto &block : body.blocks)
      for (const auto &instruction : block.instructions) {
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

  bool declaredStoreResolved(const MirBody &body, const MirInstruction &call,
                             const MirFunctionInstance &target,
                             const DeclaredStore &store) {
    if (store.source == 0 || store.source > call.operands.size())
      return false;
    const auto &type = target.parameterTypes[store.source - 1];
    if (!mirTypeMayHoldBorrow(program, type))
      return true;
    const auto &flow = carriers(body);
    const auto inputs = flow.retainingInputs.find(call.id);
    const auto targets = flow.storeTargets.find(call.id);
    if (inputs == flow.retainingInputs.end() ||
        targets == flow.storeTargets.end() || targets->second.empty())
      return false;
    const auto input =
        inputs->second.find({MirPlaceRootKind::Binding,
                             target.parameterBindings[store.source - 1]});
    return input != inputs->second.end() && input->second &&
           !input->second->empty();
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
      if (const auto *stage = definition(body, argument->value);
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

MirVerificationResult verifyMirDeclaredStores(const MirProgram &program) {
  return DeclaredStores(program).verify();
}

} // namespace lang::mir_detail
