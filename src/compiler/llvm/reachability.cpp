#include "reachability.h"
#include "gti/llvm_backend.h"
#include "gti/mir_effects.h"
#include "native_c_contract.h"

#include <algorithm>
#include <stdexcept>

namespace lang::native_llvm {

Reachability::Reachability(std::vector<MirBodyAddress> bodies,
                           std::vector<LoweredGeneratedItemIdentity> generated,
                           bool conservative, BodyIndex bodyIndex,
                           GeneratedIndex generatedIndex)
    : bodies(std::move(bodies)), generated(std::move(generated)),
      conservative(conservative), bodyIndex(std::move(bodyIndex)),
      generatedIndex(std::move(generatedIndex)) {}

bool Reachability::contains(MirBodyAddress address) const {
  return bodyIndex.contains({address.kind, address.owner});
}
bool Reachability::contains(LoweredGeneratedItemIdentity identity) const {
  return generatedIndex.contains(
      {identity.kind, identity.owner, identity.ordinal});
}

std::vector<MirBodyAddress>
dispatchSourceBodies(const LoweredProgram &program,
                     HirClassInstanceId activeClass) {
  const auto *active = program.mir().findClassInstance(activeClass);
  if (!active)
    throw std::logic_error("LLVM dispatch demand has no sealed active class");
  std::vector<MirBodyAddress> result;
  for (const auto &selection : active->virtualDispatch) {
    const auto *target = program.mir().findFunctionInstance(selection.target);
    if (!target)
      throw std::logic_error("LLVM dispatch demand lost its selected target");
    // Unsupported pure/declaration/runtime targets retain their independent
    // representation/admission gates; they never acquire fabricated bodies.
    if (target->pureVirtual ||
        target->definitionKind != MirDefinitionKind::Source)
      continue;
    const MirBodyAddress address{MirBodyKind::Function, target->id};
    const auto *body = program.findBody(address);
    if (!body || body->role != LoweredBodyRole::SourceExecutable ||
        !findMirBody(program.mir(), address))
      throw std::logic_error(
          "LLVM selected source dispatch target has no sealed executable body");
    if (std::find(result.begin(), result.end(), address) == result.end())
      result.push_back(address);
  }
  return result;
}

std::optional<HirClassInstanceId>
dynamicOwnerAllocation(const MirProgram &program,
                       const MirInstruction &instruction) {
  if (instruction.tombstone ||
      (instruction.kind != MirInstructionKind::AllocateObject &&
       instruction.intrinsic != IntrinsicKind::AllocateUniqueOwner) ||
      instruction.info.type.kind != SemanticType::UniqueOwner ||
      instruction.info.type.arguments.size() != 1 ||
      instruction.info.type.arguments.front().kind != SemanticType::Class)
    return std::nullopt;
  const MirClassInstance *selected = nullptr;
  for (const auto &candidate : program.classInstances())
    if (candidate.type == instruction.info.type.arguments.front()) {
      if (selected)
        throw std::logic_error(
            "LLVM dynamic owner allocation has ambiguous class identity");
      selected = &candidate;
    }
  if (!selected)
    throw std::logic_error("LLVM dynamic owner allocation has no sealed class");
  if (!selected->polymorphic)
    return std::nullopt;
  return selected->id;
}

namespace {
// Package compilation has no hosted entry. Start from concrete definitions
// with a statically known call closure. The ordinary reachability walk and
// normal LLVM admission still validate every selected instruction.
std::vector<MirBodyAddress> packageRoots(const LoweredProgram &program,
                                         const LlvmPackageCode &package) {
  const auto &mir = program.mir();
  std::map<HirFunctionInstanceId, std::vector<HirFunctionInstanceId>>
      candidates;
  for (const auto &fn : mir.functionInstances()) {
    const auto *decl = program.findFunctionDeclaration(fn.declaration);
    if (!decl || !package.sourceScopes.contains(decl->sourceUnit))
      continue;
    const auto *body = findMirBody(mir, {MirBodyKind::Function, fn.id});
    if (!body || !body->dropObligations.empty())
      continue;
    std::vector<HirFunctionInstanceId> calls;
    const bool supported =
        std::ranges::all_of(body->blocks, [&](const auto &block) {
          return std::ranges::all_of(block.instructions, [&](const auto &i) {
            if (i.tombstone)
              return true;
            if (i.lambdaTarget || i.constructorTarget ||
                i.functionPointerFunctionTarget ||
                i.functionPointerLambdaTarget || i.nativeCalleeType ||
                i.nativeCallbackAdapter || i.callableInvocation ||
                i.replacementCleanup || i.dispatch == CallDispatch::Virtual ||
                i.threadTaskAdapter || !i.scopedThreadTasks.empty())
              return false;
            if (i.functionTarget)
              calls.push_back(*i.functionTarget);
            return true;
          });
        });
    if (supported)
      candidates.emplace(fn.id, std::move(calls));
  }
  std::set<HirFunctionInstanceId> selected;
  std::vector<MirBodyAddress> result;
  for (unsigned round = 0; round < 8; ++round) {
    const auto previousSize = selected.size();
    for (const auto &[fn, calls] : candidates)
      if (!selected.contains(fn) && std::ranges::all_of(calls, [&](auto id) {
            return selected.contains(id);
          })) {
        selected.insert(fn);
        result.push_back({MirBodyKind::Function, fn});
      }
    if (previousSize == selected.size())
      break;
  }
  return result;
}

} // namespace

Reachability reachableProgram(const LoweredProgram &program,
                              const LlvmPackageCode *packageCode,
                              const LlvmReplacement *replacement) {
  std::vector<MirBodyAddress> pendingBodies;
  std::vector<LoweredGeneratedItemIdentity> pendingGenerated;
  Reachability::BodyIndex bodyIndex;
  Reachability::GeneratedIndex generatedIndex;
  bool conservative = false;
  const auto &mir = program.mir();
  auto body = [&](MirBodyAddress address) {
    if (!program.packageSymbol(address).empty())
      return;
    if (address.kind == MirBodyKind::Function) {
      const auto *binding = program.compiledScalarBinding(address.owner);
      const auto *module = program.compiledModuleBinding(address.owner);
      if ((binding && binding->imported) || (module && module->imported))
        return;
    }
    if (program.findBody(address) &&
        bodyIndex.insert({address.kind, address.owner}).second)
      pendingBodies.push_back(address);
  };
  auto generated = [&](LoweredGeneratedItemIdentity identity) {
    if (generatedIndex.insert({identity.kind, identity.owner, identity.ordinal})
            .second)
      pendingGenerated.push_back(identity);
  };
  // The classes whose dispatch tables are required.
  std::vector<HirClassInstanceId> tables;
  const auto active = [&](HirClassInstanceId owner) {
    for (const auto target : dispatchSourceBodies(program, owner))
      body(target);
    if (std::find(tables.begin(), tables.end(), owner) == tables.end())
      tables.push_back(owner);
  };
  const auto virtualCall = [&](const MirInstruction &instruction) {
    const auto *selected =
        instruction.functionTarget
            ? mir.findFunctionInstance(*instruction.functionTarget)
            : nullptr;
    const auto *owner = selected && selected->owner
                            ? mir.findClassInstance(*selected->owner)
                            : nullptr;
    if (!owner)
      return false;
    std::vector<HirFunctionInstanceId> roots;
    for (const auto &row : owner->virtualDispatch)
      if (row.target == selected->id)
        roots.push_back(row.root);
    if (roots.empty())
      return false;
    // Retain every possible sealed implementation, not just the receiver's
    // statically named target. This is a conservative call-graph union, not
    // devirtualization or a proof of the receiver's dynamic class.
    for (const auto &candidate : mir.classInstances())
      for (const auto &row : candidate.virtualDispatch) {
        if (std::find(roots.begin(), roots.end(), row.root) == roots.end())
          continue;
        const auto *target = mir.findFunctionInstance(row.target);
        if (!target)
          throw std::logic_error(
              "LLVM virtual dependency lost its sealed target");
        if (!target->pureVirtual &&
            target->definitionKind == MirDefinitionKind::Source) {
          const MirBodyAddress address{MirBodyKind::Function, target->id};
          const auto *definition = program.findBody(address);
          if (!definition ||
              definition->role != LoweredBodyRole::SourceExecutable ||
              !findMirBody(mir, address))
            throw std::logic_error(
                "LLVM virtual dependency has no sealed body");
          body(address);
        }
      }
    return true;
  };
  const auto cleanup = [&](const MirDropType &root) {
    std::vector<const MirDropType *> pending{&root};
    while (!pending.empty()) {
      const auto &recipe = *pending.back();
      pending.pop_back();
      if (recipe.destructor)
        body({MirBodyKind::Destructor, *recipe.destructor});
      // A dynamic owner's complete cleanup is demanded where that complete
      // object was allocated, below; every runtime pointee came from one.
      if (!recipe.polymorphicCleanup &&
          recipe.type.kind == SemanticType::Class && recipe.classInstance)
        active(*recipe.classInstance);
      for (const auto &child : recipe.aggregate)
        pending.push_back(&child);
    }
  };
  body({MirBodyKind::Module, 0});
  // Callers bound to the previous build do not lead here.
  if (replacement)
    for (const auto &[kind, owner] : replacement->bodies)
      if (replacement->base->bodies.contains({kind, owner}))
        body({kind, owner});
  if (packageCode && packageCode->producer) {
    if (packageCode->roots == LlvmPackageRoots::Concrete) {
      for (const auto &function : mir.functionInstances()) {
        const auto *decl =
            program.findFunctionDeclaration(function.declaration);
        if (decl && packageCode->sourceScopes.contains(decl->sourceUnit) &&
            !function.proceduralFunction && !function.pureVirtual &&
            function.definitionKind == MirDefinitionKind::Source)
          body({MirBodyKind::Function, function.id});
      }
      const auto own = [&](MirBodyKind kind, const auto &instances,
                           const auto &entries) {
        for (const auto &instance : instances)
          if (entries.contains(instance.id) &&
              packageCode->sourceScopes.contains(instance.sourceUnit))
            body({kind, instance.id});
      };
      own(MirBodyKind::Constructor, program.constructorInstances(),
          packageCode->checkedConstructors);
      own(MirBodyKind::Destructor, program.destructorInstances(),
          packageCode->checkedDestructors);
    } else if (packageCode->roots == LlvmPackageRoots::StaticCalls) {
      for (auto root : packageRoots(program, *packageCode))
        body(root);
    }
  }
  for (const auto &binding : program.compiledModuleBindings())
    if (!binding.imported)
      body({MirBodyKind::Function, binding.function});
  for (const auto &binding : program.compiledScalarBindings())
    if (!binding.imported)
      body({MirBodyKind::Function, binding.function});
  if (mir.hostedStartupPlan())
    body({MirBodyKind::HostedStartup, mir.hostedStartupPlan()->entry});
  if (program.embeddingPlan())
    for (const auto &selected : program.embeddingPlan()->exports)
      body({MirBodyKind::Function, selected.function});
  for (const auto &function : mir.functionInstances())
    if (function.linkage == LanguageLinkage::C &&
        function.definitionKind == MirDefinitionKind::Source)
      body({MirBodyKind::Function, function.id});
  for (const auto &step : mir.programInitializationPlan().steps)
    if (step.sourceCleanup)
      cleanup(*step.sourceCleanup);
  for (const auto &storage : mir.threadLocalStorage()) {
    body({MirBodyKind::ThreadLocalInitializer, storage.symbol});
    cleanup(storage.cleanup);
  }

  std::size_t nextBody = 0, nextGenerated = 0, nextTable = 0;
  while (nextBody < pendingBodies.size() ||
         nextGenerated < pendingGenerated.size() || nextTable < tables.size()) {
    while (nextTable < tables.size()) {
      const auto owner = tables[nextTable++];
      if (!replacement || !replacement->owned.contains(owner))
        continue;
      if (const auto complete =
              mirUniqueCleanupType(mir, mir.findClassInstance(owner)->type))
        cleanup(*complete);
    }
    while (nextBody < pendingBodies.size()) {
      const auto address = pendingBodies[nextBody++];
      const auto *row = program.findBody(address);
      const auto *input = findMirBody(mir, address);
      if (!row || !input)
        throw std::logic_error("LLVM dependency has no sealed body");
      if (address.kind == MirBodyKind::Constructor) {
        const auto *constructor = mir.findConstructorInstance(address.owner);
        if (!constructor)
          throw std::logic_error(
              "LLVM required constructor has no sealed instance");
        if (constructor->dispatchState)
          active(constructor->dispatchState->activeClass);
      }
      for (auto identity : row->requiredGeneratedItems)
        generated(identity);
      for (const auto &obligation : input->dropObligations)
        cleanup(obligation.dropType);
      for (const auto &block : input->blocks)
        for (const auto &instruction : block.instructions) {
          if (instruction.tombstone)
            continue;
          if (instruction.functionTarget)
            body({MirBodyKind::Function, *instruction.functionTarget});
          if (const auto owned = dynamicOwnerAllocation(mir, instruction)) {
            if (replacement && replacement->unowned.contains(*owned))
              throw BackendUnsupportedError(
                  "edited body is the first to allocate its class");
            // The allocated class's descriptors carry its complete cleanup.
            active(*owned);
            const auto &object = *mir.findClassInstance(*owned);
            if (const auto complete = mirUniqueCleanupType(mir, object.type))
              cleanup(*complete);
            else if (object.requiresActiveCleanup)
              throw std::logic_error(
                  "LLVM dynamic owner lost its complete cleanup recipe");
          }
          if (instruction.functionPointerFunctionTarget)
            body({MirBodyKind::Function,
                  *instruction.functionPointerFunctionTarget});
          if (instruction.constructorTarget)
            body({MirBodyKind::Constructor, *instruction.constructorTarget});
          const bool generatedCopy =
              (instruction.kind == MirInstructionKind::Load &&
               instruction.operands.size() == 1 &&
               instruction.operands.front().kind == MirOperandKind::Copy) ||
              (instruction.kind == MirInstructionKind::Construct &&
               !instruction.constructorTarget &&
               instruction.constructorKind == ConstructorKind::Copy);
          const bool generatedMove =
              (instruction.kind == MirInstructionKind::Move &&
               instruction.operands.size() == 1 &&
               instruction.operands.front().kind == MirOperandKind::Move) ||
              (instruction.kind == MirInstructionKind::Construct &&
               !instruction.constructorTarget &&
               instruction.constructorKind == ConstructorKind::Move);
          if (instruction.info.type.kind == SemanticType::Class &&
              (generatedCopy || generatedMove)) {
            const MirClassInstance *object = nullptr;
            for (const auto &candidate : mir.classInstances())
              if (candidate.type == instruction.info.type) {
                if (object)
                  throw std::logic_error(
                      "LLVM transfer demand has ambiguous class identity");
                object = &candidate;
              }
            if (!object)
              throw std::logic_error(
                  "LLVM transfer demand has no sealed class");
            const auto status = generatedCopy ? object->copyConstructor
                                              : object->moveConstructor;
            if (status == SpecialMemberStatus::Generated)
              active(object->id);
            // Demand is not admission: nested, by-value, replacement and
            // uncertain source-obligation transfers retain their own gates.
          }
          if (!instruction.constructorTarget &&
              instruction.constructorKind == ConstructorKind::Ordinary &&
              instruction.operands.empty() &&
              instruction.parameterTypes.empty() &&
              instruction.info.type.kind == SemanticType::Class &&
              (instruction.kind == MirInstructionKind::Construct ||
               instruction.kind == MirInstructionKind::InitializeBase)) {
            const MirClassInstance *object = nullptr;
            for (const auto &candidate : mir.classInstances())
              if (candidate.type == instruction.info.type) {
                if (object)
                  throw std::logic_error(
                      "LLVM generated default has ambiguous class identity");
                object = &candidate;
              }
            if (!object)
              throw std::logic_error(
                  "LLVM generated default has no sealed class");
            if (object->defaultConstructor == SpecialMemberStatus::Generated &&
                !object->generatedDefaultRequiresSchedule) {
              if (instruction.kind == MirInstructionKind::InitializeBase) {
                const auto *constructor =
                    address.kind == MirBodyKind::Constructor
                        ? mir.findConstructorInstance(address.owner)
                        : nullptr;
                if (!constructor || instruction.constructorInitializer == 0 ||
                    instruction.constructorInitializer >
                        constructor->initializers.size())
                  throw std::logic_error(
                      "LLVM generated base demand lost its source stage");
                const auto &initializer =
                    constructor
                        ->initializers[instruction.constructorInitializer - 1];
                if (initializer.kind !=
                        ConstructorInitializerTargetKind::Base ||
                    initializer.base != object->id ||
                    initializer.targetType != object->type ||
                    !initializer.generatedDefault ||
                    initializer.constructorTarget ||
                    !initializer.arguments.empty())
                  throw std::logic_error(
                      "LLVM generated base demand lost its selected identity");
              }
              active(object->id);
            }
          }
          if (instruction.lambdaTarget)
            body({MirBodyKind::Lambda, *instruction.lambdaTarget});
          if (instruction.functionPointerLambdaTarget)
            body({MirBodyKind::Lambda,
                  *instruction.functionPointerLambdaTarget});
          if (instruction.bodyTarget)
            body(*instruction.bodyTarget);
          if (instruction.elementCleanup)
            cleanup(*instruction.elementCleanup);
          if (instruction.replacementCleanup)
            cleanup(*instruction.replacementCleanup);
          const bool nativeCall = nativeCIndirectCallContract(
              mir, program.target(), *input, instruction);
          const bool callback = nativeCCallbackStageContract(
              mir, program.target(), *input, instruction);
          // A managed task adapter statically selects its exact entry body;
          // its task and result values are cleaned by their sealed recipes.
          const auto task = [&](MirThreadTaskAdapterId id) {
            const auto *adapter = mir.findThreadTaskAdapter(id);
            if (!adapter || adapter->functionTarget.has_value() ==
                                adapter->lambdaTarget.has_value())
              return false;
            if (adapter->functionTarget)
              body({MirBodyKind::Function, *adapter->functionTarget});
            else
              body({MirBodyKind::Lambda, *adapter->lambdaTarget});
            for (const auto *type : {&adapter->taskType, &adapter->resultType})
              if (*type != SemanticType::Void)
                if (const auto recipe = mirUniqueCleanupType(mir, *type))
                  cleanup(*recipe);
            return true;
          };
          bool exactTasks = true;
          if (instruction.threadTaskAdapter)
            exactTasks = task(*instruction.threadTaskAdapter);
          for (const auto &scoped : instruction.scopedThreadTasks)
            exactTasks = task(scoped.adapter) && exactTasks;
          if ((instruction.dispatch == CallDispatch::Virtual &&
               !virtualCall(instruction)) ||
              (instruction.nativeCalleeType && !nativeCall) ||
              (instruction.callableInvocation && !instruction.lambdaTarget &&
               !instruction.functionTarget && !nativeCall) ||
              (instruction.nativeCallbackAdapter && !callback) || !exactTasks)
            conservative = true;
        }
    }
    while (nextGenerated < pendingGenerated.size()) {
      const auto *item =
          program.findGeneratedItem(pendingGenerated[nextGenerated++]);
      if (!item)
        throw std::logic_error("LLVM dependency has no sealed generated item");
      if (item->sourceKind == LoweredGeneratedItemSourceKind::Body)
        body(item->sourceBody);
      else
        conservative = true;
      for (auto dependency : item->dependencies)
        generated(dependency);
    }
  }
  // Compiled-library exports are explicit roots above, just like hosted and
  // embedding entries. Unselected imported standard-library bodies must not
  // turn an otherwise bounded producer into a whole-module conservative root.
  // Truly rootless units and unmodeled dependencies still retain everything.
  if (!mir.hostedStartupPlan() && !program.embeddingPlan() &&
      !program.compiledNativeProducer() &&
      !(packageCode && packageCode->producer))
    conservative = true;
  if (conservative) {
    for (const auto &row : program.bodies())
      if (row.role == LoweredBodyRole::SourceExecutable)
        body(row.identity.address);
    for (const auto &item : program.generatedItems())
      generated(item.identity);
  }
  // Diagnostic/emission order follows sealed inventory, not graph traversal.
  std::vector<MirBodyAddress> ordered;
  ordered.reserve(pendingBodies.size());
  for (const auto &row : program.bodies())
    if (bodyIndex.contains(
            {row.identity.address.kind, row.identity.address.owner}))
      ordered.push_back(row.identity.address);
  return {std::move(ordered), std::move(pendingGenerated), conservative,
          std::move(bodyIndex), std::move(generatedIndex)};
}

} // namespace lang::native_llvm
