#include "package_code.h"
#include "abi.h"
#include "gti/compiled_interface_names.h"
#include "placement.h"
#include <llvm/ADT/DenseMapInfo.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <unordered_map>
#include <unordered_set>

namespace lang::native_llvm {
namespace {

// These operations keep their meaning across native module boundaries.
bool portableIntrinsic(const llvm::Function &fn) {
  switch (fn.getIntrinsicID()) {
  case llvm::Intrinsic::memcpy:
  case llvm::Intrinsic::memmove:
  case llvm::Intrinsic::memset:
  case llvm::Intrinsic::lifetime_start:
  case llvm::Intrinsic::lifetime_end:
  case llvm::Intrinsic::sadd_with_overflow:
  case llvm::Intrinsic::ssub_with_overflow:
  case llvm::Intrinsic::smul_with_overflow:
  case llvm::Intrinsic::uadd_with_overflow:
  case llvm::Intrinsic::usub_with_overflow:
  case llvm::Intrinsic::umul_with_overflow:
  case llvm::Intrinsic::bswap:
  case llvm::Intrinsic::ctpop:
  case llvm::Intrinsic::ctlz:
  case llvm::Intrinsic::cttz:
  // Operations every supported target lowers inline, without a library call.
  case llvm::Intrinsic::trap:
  case llvm::Intrinsic::assume:
  case llvm::Intrinsic::expect:
  case llvm::Intrinsic::abs:
  case llvm::Intrinsic::smin:
  case llvm::Intrinsic::smax:
  case llvm::Intrinsic::umin:
  case llvm::Intrinsic::umax:
  case llvm::Intrinsic::fshl:
  case llvm::Intrinsic::fshr:
  case llvm::Intrinsic::bitreverse:
  case llvm::Intrinsic::sadd_sat:
  case llvm::Intrinsic::ssub_sat:
  case llvm::Intrinsic::uadd_sat:
  case llvm::Intrinsic::usub_sat:
  case llvm::Intrinsic::fabs:
  case llvm::Intrinsic::copysign:
  case llvm::Intrinsic::sqrt:
  // Operations some targets lower to the C math library.
  case llvm::Intrinsic::trunc:
  case llvm::Intrinsic::floor:
  case llvm::Intrinsic::ceil:
    return true;
  default:
    return false;
  }
}

// The C math function a target without the instruction calls instead.
std::string mathLibrarySymbol(const llvm::Function &fn) {
  std::string name;
  switch (fn.getIntrinsicID()) {
  case llvm::Intrinsic::trunc:
    name = "trunc";
    break;
  case llvm::Intrinsic::floor:
    name = "floor";
    break;
  case llvm::Intrinsic::ceil:
    name = "ceil";
    break;
  default:
    return name;
  }
  return fn.getReturnType()->isFloatTy() ? name + "f" : name;
}

constexpr llvm::StringLiteral pointerCall = "gti.pointer_call";
constexpr llvm::StringLiteral pointerAdapter = "gti.pointer_adapter";
constexpr llvm::StringLiteral deferredAdapter = "gti.deferred_adapter";
constexpr llvm::StringLiteral dispatchRoot = "gti.dispatch.root";
const llvm::Function *pointerAdapterUse(const llvm::Value &value) {
  const auto *fn = llvm::dyn_cast<llvm::Function>(&value);
  return fn && !fn->isDeclaration() && fn->hasFnAttribute(pointerAdapter)
             ? fn
             : nullptr;
}

bool localConstant(const llvm::Value &v) {
  if (llvm::isa<llvm::GlobalValue, llvm::BlockAddress, llvm::InlineAsm>(v))
    return false;
  auto *constant = llvm::dyn_cast<llvm::Constant>(&v);
  return !constant ||
         std::ranges::all_of(constant->operands(), [](const llvm::Use &u) {
           return localConstant(*u);
         });
}

// Storage that the package's object shares with its consumers.
struct Root {
  std::string name, symbol;
  // Whether every access is a load or a store of the whole.
  bool scalar;
};
using Roots = std::unordered_map<const llvm::GlobalVariable *, Root>;

// Named immutable globals and their shared symbols.
using Constants = std::unordered_map<const llvm::GlobalVariable *, std::string>;

// The thread that a callback belongs to: its own business, like its code.
bool callbackOwner(const llvm::GlobalVariable &global) {
  return global.getName().starts_with("__gti_native_c_callback_") &&
         global.getName().ends_with(".owner");
}

// Immutable data without an identity of its own (string literals, failure
// locations): a private copy in the package object means the same as the
// consumer's copy. Data with an identity must be a shared constant.
// Mutable storage may be a shared root, which joins those touched.
// Visit each nontrivial constant once per operand. Its descendants contribute
// a set of roots, and encountering any forbidden descendant rejects the walk.
bool portableConstant(
    const llvm::Value &v, const Constants &shared, const Roots &roots,
    llvm::SmallPtrSetImpl<const llvm::GlobalVariable *> &touched,
    llvm::SmallPtrSetImpl<const llvm::Value *> &visited) {
  if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(&v)) {
    if (shared.contains(global))
      return true;
    if (roots.contains(global)) {
      touched.insert(global);
      return true;
    }
    if ((!global->isConstant() && !callbackOwner(*global)) ||
        !global->hasInitializer() || !global->hasLocalLinkage() ||
        global->isThreadLocal() || global->hasSection() || global->hasComdat())
      return false;
    return !visited.insert(global).second ||
           portableConstant(*global->getInitializer(), shared, roots, touched,
                            visited);
  }
  if (llvm::isa<llvm::GlobalValue, llvm::BlockAddress, llvm::InlineAsm>(v))
    return false;
  const auto *constant = llvm::dyn_cast<llvm::Constant>(&v);
  return !constant || constant->getNumOperands() == 0 ||
         !visited.insert(constant).second ||
         std::ranges::all_of(constant->operands(), [&](const llvm::Use &u) {
           return portableConstant(*u, shared, roots, touched, visited);
         });
}

bool directService(const llvm::Function &callee,
                   const LlvmPackageCode &package) {
  return portableIntrinsic(callee) ||
         (callee.isDeclaration() &&
          // What a callback from C uses to stop an exception.
          (callee.getName() == "__gxx_personality_v0" ||
           callee.getName() == "__cxa_begin_catch")) ||
         (callee.isDeclaration() &&
          package.runtimeSymbols.contains(callee.getName().str()));
}

using Effects = std::map<std::string, bool>;

// An operand starts with an empty visited set. Reuse only complete operand
// results, since a recursive result can depend on what its caller visited.
// This pass does not modify the source module or either storage classification.
class OperandPortability final {
public:
  OperandPortability(const Constants &shared, const Roots &roots)
      : shared(shared), roots(roots), results(4096) {}

  bool observe(const llvm::Value &operand, const llvm::Instruction &inst,
               Effects &observed) {
    if (!llvm::isa<llvm::Constant, llvm::InlineAsm>(operand))
      return true;
    if (const auto *value = llvm::dyn_cast<llvm::Constant>(&operand);
        value && !llvm::isa<llvm::GlobalValue, llvm::BlockAddress>(*value) &&
        value->getNumOperands() == 0)
      return true;

    auto &entry = results[llvm::DenseMapInfo<const llvm::Value *>::getHashValue(
                              &operand) %
                          results.size()];
    if (entry.operand == &operand) {
      if (entry.portable)
        record(entry.touched, inst, observed);
      return entry.portable;
    }

    llvm::SmallPtrSet<const llvm::GlobalVariable *, 4> touched;
    llvm::SmallPtrSet<const llvm::Value *, 16> visited;
    const bool portable =
        portableConstant(operand, shared, roots, touched, visited);
    if (portable)
      record(touched, inst, observed);
    // A path touching many shared roots still gets its full effect. Keep the
    // reuse table bounded in both number of operands and data per operand.
    if (!portable || touched.size() <= maxCachedRoots) {
      entry.operand = &operand;
      entry.portable = portable;
      entry.touched.clear();
      if (portable)
        entry.touched.append(touched.begin(), touched.end());
    }
    return portable;
  }

private:
  void record(const auto &touched, const llvm::Instruction &inst,
              Effects &observed) const {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    for (const auto *global : touched)
      observed[roots.at(global).name] |=
          !load || !load->isSimple() || load->getPointerOperand() != global;
  }

  static constexpr std::size_t maxCachedRoots = 4;
  struct Entry {
    const llvm::Value *operand = nullptr;
    llvm::SmallVector<const llvm::GlobalVariable *, maxCachedRoots> touched;
    bool portable = false;
  };

  const Constants &shared;
  const Roots &roots;
  std::vector<Entry> results;
};

bool portableDefinition(llvm::Function &fn, OperandPortability &operands,
                        Effects &observed) {
  const bool deferred = fn.hasFnAttribute(deferredAdapter);
  if (fn.isDeclaration() || fn.isVarArg() || fn.hasGC() ||
      (fn.hasPersonalityFn() && !deferred) || fn.hasPrefixData() ||
      fn.hasPrologueData() || fn.hasComdat() || fn.hasSection() ||
      fn.hasFnAttribute(llvm::Attribute::Naked) ||
      fn.hasFnAttribute(llvm::Attribute::ReturnsTwice) || fn.isConvergent())
    return false;
  llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>> metadata;
  fn.getAllMetadata(metadata);
  if (std::ranges::any_of(metadata, [&](const auto &entry) {
        return entry.first != fn.getContext().getMDKindID("gti.source");
      }))
    return false;
  // Some calling conventions reserve the last argument, and some ABI-only
  // operands cannot be passed through the uniform native entry point.
  if (fn.getCallingConv() != llvm::CallingConv::C)
    return false;
  for (const auto &arg : fn.args())
    if (arg.hasInAllocaAttr() ||
        arg.hasAttribute(llvm::Attribute::Preallocated) ||
        arg.hasSwiftSelfAttr() || arg.hasSwiftErrorAttr())
      return false;
  for (auto &block : fn) {
    if (block.hasAddressTaken())
      return false;
    for (auto &inst : block) {
      // Branch weights are optimization hints with no identity.
      llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>> attached;
      inst.getAllMetadata(attached);
      if ((inst.isEHPad() && !deferred) ||
          std::ranges::any_of(attached, [&](const auto &entry) {
            return entry.first != llvm::LLVMContext::MD_prof &&
                   entry.first != fn.getContext().getMDKindID(pointerCall) &&
                   entry.first != fn.getContext().getMDKindID(dispatchRoot);
          }))
        return false;
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call && ((!llvm::isa<llvm::CallInst>(call) && !deferred) ||
                   call->isInlineAsm() || call->hasOperandBundles() ||
                   call->isMustTailCall() || call->isConvergent() ||
                   call->hasFnAttr(llvm::Attribute::ReturnsTwice)))
        return false;
      // A table has the same layout wherever it is compiled.
      const auto *slot =
          call ? llvm::dyn_cast<llvm::LoadInst>(call->getCalledOperand())
               : nullptr;
      if (call && !call->getCalledFunction() &&
          !(slot && slot->getMetadata(dispatchRoot)) &&
          (!call->getMetadata(pointerCall) ||
           llvm::isa<llvm::Constant>(call->getCalledOperand())))
        return false;
      for (auto &use : inst.operands()) {
        if ((call && call->isCallee(&use)) || pointerAdapterUse(*use))
          continue;
        if (!operands.observe(*use, inst, observed))
          return false;
      }
    }
  }
  return true;
}

std::unique_ptr<llvm::Module> moduleLike(llvm::Module &source) {
  auto result =
      std::make_unique<llvm::Module>("gti.package", source.getContext());
  result->setTargetTriple(source.getTargetTriple());
  result->setDataLayout(source.getDataLayout());
  return result;
}

// A reusable native closure can reference only verified package storage and
// immutable data. Callbacks, mutable unbound data and virtual calls exclude the
// whole reverse call graph. Private callees need no separately exportable
// contract.
using Definitions =
    std::span<const std::pair<MirBodyAddress, llvm::Function *>>;
void emitCheckedEntries(llvm::Module &product, llvm::Module &module,
                        const LoweredProgram &program, Definitions definitions,
                        LlvmPackageCode &package, Abi &abi) {
  auto promised = std::move(package.storageEffects);
  package.storageEffects.clear();
  if (package.checkedEntries.empty() && package.checkedConstructors.empty() &&
      package.checkedDestructors.empty())
    return;
  Roots storage;
  std::map<std::string, std::vector<llvm::GlobalVariable *>> byName;
  const auto share = [&](const std::string &name, llvm::GlobalVariable *g,
                         std::string symbol) {
    if (!g || !g->hasInternalLinkage() || !g->hasInitializer() ||
        !localConstant(*g->getInitializer()))
      return;
    const bool scalar =
        !g->isThreadLocal() && (g->getValueType()->isIntegerTy() ||
                                g->getValueType()->isFloatingPointTy());
    storage.emplace(g, Root{name, std::move(symbol), scalar});
    byName[name].push_back(g);
  };
  for (const auto &[id, name] : package.storageSymbols) {
    share(name,
          module.getGlobalVariable("__gti_native_v1_g" + std::to_string(id),
                                   true),
          name);
    for (const auto *part : {"value", "state", "registration"})
      share(name, module.getGlobalVariable(threadLocalSymbol(id, part), true),
            sharedThreadLocalSymbol(name, part));
  }
  Constants constants;
  for (const auto &step : program.mir().programInitializationPlan().steps) {
    const auto *symbol = program.findSymbol(step.symbol);
    const auto *g = module.getGlobalVariable(
        "__gti_native_v1_g" + std::to_string(step.symbol), true);
    if (!symbol || !g)
      continue;
    if (auto name = sharedConstantSymbol(*symbol, step, *g); !name.empty()) {
      // Reading an immutable value is no effect on storage.
      storage.erase(const_cast<llvm::GlobalVariable *>(g));
      constants.emplace(g, std::move(name));
    }
  }
  // Extern C functions declared in GTI source. A call to one keeps its
  // caller portable: the object imports the symbol by name.
  std::set<std::string, std::less<>> foreign;
  for (const auto &f : program.mir().functionInstances())
    if (f.linkage != LanguageLinkage::Gti &&
        f.definitionKind == MirDefinitionKind::Declaration &&
        !f.externalSymbol.empty())
      foreign.insert(f.externalSymbol);
  const auto service = [&](const llvm::Function &fn) {
    return directService(fn, package) ||
           (fn.isDeclaration() && !fn.isIntrinsic() &&
            fn.getCallingConv() == llvm::CallingConv::C &&
            foreign.contains(fn.getName().str()));
  };
  using Fn = llvm::Function *;
  std::unordered_map<Fn, Effects> accessed;
  // What code that outlives the call accesses.
  std::unordered_map<Fn, std::set<std::string>> accessedLater;
  std::unordered_map<Fn, std::vector<Fn>> callers, callees;
  std::unordered_set<Fn> excluded;
  std::vector<Fn> pending;
  OperandPortability operands(constants, storage);
  for (auto &fn : module) {
    if (service(fn))
      continue;
    if (!portableDefinition(fn, operands, accessed[&fn])) {
      pending.push_back(&fn);
      continue;
    }
    for (auto &block : fn)
      for (auto &inst : block) {
        // A named function value runs later with this function's effects.
        for (auto &use : inst.operands())
          if (auto *callee = llvm::dyn_cast<llvm::Function>(use.get())) {
            callers[callee].push_back(&fn);
            callees[&fn].push_back(callee);
          }
      }
  }
  while (!pending.empty()) {
    auto *fn = pending.back();
    pending.pop_back();
    if (excluded.insert(fn).second)
      for (auto *parent : callers[fn])
        pending.push_back(parent);
  }
  // A native closure may touch only the roots certified by the producer.
  // Propagate reads and writes independently of the MIR proof, including SCCs.
  for (auto &[fn, row] : accessed)
    if (!row.empty() && !excluded.contains(fn))
      pending.push_back(fn);
  while (!pending.empty()) {
    auto *fn = pending.back();
    pending.pop_back();
    for (auto *parent : callers[fn]) {
      if (excluded.contains(parent) || parent == fn)
        continue;
      bool changed = false;
      auto &later = accessedLater[parent];
      const auto laterBefore = later.size();
      later.insert(accessedLater[fn].begin(), accessedLater[fn].end());
      for (const auto &[name, write] : accessed.at(fn)) {
        if (fn->hasFnAttribute(deferredAdapter)) {
          later.insert(name);
          continue;
        }
        auto [it, added] = accessed.at(parent).try_emplace(name, write);
        changed |= added || (write && !it->second);
        it->second |= write;
      }
      if (changed || later.size() != laterBefore)
        pending.push_back(parent);
    }
  }
  std::set<std::string> used;
  struct Entry {
    std::string name;
    Fn definition;
    SemanticType result;
    std::vector<SemanticType> parameters;
    bool mayFail, receiver, tracksCaller;
  };
  std::vector<Entry> roots;
  const auto &mir = program.mir();
  // Dispatch admission proves hierarchy-storage operations at each call site
  // from the callee's lowered body (a borrowed result, a published argument).
  // An entry whose signature or receiver carries hierarchy storage keeps the
  // source path so its callers keep those proofs.
  // Storage the backend cannot classify also stays on the source path.
  const auto hierarchyStorage = [&](const SemanticType &type) {
    const auto outcome = classifyHierarchyStorage(mir, type);
    return !outcome.known() || outcome.contains();
  };
  const auto carries = [&](const SemanticType &type) {
    return hierarchyStorage(type) || (type.kind == SemanticType::Reference &&
                                      type.arguments.size() == 1 &&
                                      hierarchyStorage(type.arguments.front()));
  };
  const auto hierarchySignature = [&](const Entry &entry,
                                      std::optional<HirClassInstanceId> owner) {
    if (carries(entry.result) || std::ranges::any_of(entry.parameters, carries))
      return true;
    const auto *type = owner ? mir.findClassInstance(*owner) : nullptr;
    return type && hierarchyStorage(type->type);
  };
  const auto &identities = program.instanceIdentities();
  // The entry that this definition may become, with its owner.
  const auto candidate = [&](MirBodyAddress address, Fn fn) {
    std::pair<Entry, std::optional<HirClassInstanceId>> row;
    auto &[entry, owner] = row;
    const auto id = address.owner;
    const auto name = [&](const auto &names, const auto &keys) {
      const auto found = names.find(id);
      if (found != names.end() && !keys.at(id - 1).empty())
        entry = {found->second, fn, SemanticType::Void, {}, true, true, false};
      return !entry.name.empty();
    };
    if (address.kind == MirBodyKind::Function &&
        name(package.checkedEntries, identities.functions)) {
      const auto &f = mir.functionInstances().at(id - 1);
      entry.result = f.returnType;
      entry.parameters = f.parameterTypes;
      entry.mayFail = f.mayRaiseDefinedFailure;
      entry.receiver = f.owner && !f.staticMember;
      entry.tracksCaller = f.tracksCaller;
      owner = f.owner;
    } else if (address.kind == MirBodyKind::Constructor &&
               name(package.checkedConstructors, identities.constructors)) {
      const auto &c = mir.constructorInstances().at(id - 1);
      entry.parameters = c.parameterTypes;
      entry.mayFail = c.mayRaiseDefinedFailure;
      owner = c.owner;
    } else if (address.kind == MirBodyKind::Destructor &&
               name(package.checkedDestructors, identities.destructors)) {
      const auto &d = mir.destructorInstances().at(id - 1);
      entry.mayFail = d.mayRaiseDefinedFailure;
      owner = d.owner;
    }
    return row;
  };
  // As in rustc, a consumer of optimized code compiles for itself what it may
  // want to inline: a generic instance, or a function that stays small even
  // with everything it calls inlined. But a package keeps the instances of its
  // own generics and over its own types, which its consumers would otherwise
  // compile again to the same code, and any instance too large to inline.
  constexpr unsigned inlinedSize = 100;
  std::unordered_map<Fn, unsigned> sizes;
  const auto size = [&](const auto &self, Fn fn) -> unsigned {
    if (fn->isDeclaration())
      return 0;
    // Recursion is never inlined whole.
    const auto [found, added] = sizes.try_emplace(fn, inlinedSize);
    if (!added)
      return found->second;
    unsigned total = std::min(fn->getInstructionCount(), inlinedSize);
    for (auto *callee : callees[fn]) {
      if (total >= inlinedSize)
        break;
      total += self(self, callee);
    }
    return sizes[fn] = std::min(total, inlinedSize);
  };
  // Optimization shrinks an instance more, as its arguments become constants.
  constexpr unsigned instanceSize = 400;
  // The same, with a call to whatever another entry defines.
  std::unordered_set<Fn> offered;
  for (auto [address, fn] : definitions) {
    const auto [entry, owner] = candidate(address, fn);
    if (!entry.name.empty() && !excluded.contains(fn) &&
        !hierarchySignature(entry, owner))
      offered.insert(fn);
  }
  std::unordered_map<Fn, unsigned> outlinedSizes;
  const auto outlinedSize = [&](const auto &self, Fn fn) -> unsigned {
    if (fn->isDeclaration())
      return 0;
    const auto [found, added] = outlinedSizes.try_emplace(fn, instanceSize);
    if (!added)
      return found->second;
    unsigned total = std::min(fn->getInstructionCount(), instanceSize);
    for (auto *callee : callees[fn]) {
      if (total >= instanceSize)
        break;
      const auto inner = self(self, callee);
      total += inner >= instanceSize && offered.contains(callee) ? 0 : inner;
    }
    return outlinedSizes[fn] = std::min(total, instanceSize);
  };
  std::set<ClassId> ownTypes;
  for (const auto &type : mir.classInstances())
    if (package.sourceScopes.contains(type.sourceUnit))
      ownTypes.insert(type.declaration);
  const auto mentionsOwnType = [&](const auto &self,
                                   const SemanticType &type) -> bool {
    return (type.kind == SemanticType::Class &&
            ownTypes.contains(type.classId)) ||
           std::ranges::any_of(type.arguments, [&](const auto &argument) {
             return self(self, argument);
           });
  };
  const auto compiledByConsumers =
      [&](MirBodyAddress address, Fn fn,
          std::optional<HirClassInstanceId> owner) {
        if (!package.inlineInConsumer)
          return false;
        if (size(size, fn) < inlinedSize)
          return true;
        const auto *type = owner ? mir.findClassInstance(*owner) : nullptr;
        const auto *function =
            address.kind == MirBodyKind::Function
                ? &mir.functionInstances().at(address.owner - 1)
                : nullptr;
        if (!(type && !type->type.arguments.empty()) &&
            !(function && !(function->typeArguments.empty() &&
                            function->valueArguments.empty())))
          return false;
        const auto overOwnType = [&](const auto &arguments) {
          return std::ranges::any_of(arguments, [&](const auto &argument) {
            return mentionsOwnType(mentionsOwnType, argument);
          });
        };
        if ((type && overOwnType(type->type.arguments)) ||
            (function && overOwnType(function->typeArguments)))
          return false;
        return outlinedSize(outlinedSize, fn) < instanceSize;
      };
  for (auto [address, fn] : definitions) {
    auto [entry, owner] = candidate(address, fn);
    if (entry.name.empty() || excluded.contains(fn) ||
        hierarchySignature(entry, owner) ||
        compiledByConsumers(address, fn, owner))
      continue;
    const auto &name = entry.name;
    // The body may not reach storage that its contract leaves out. A load of
    // a scalar reads it; what any other access does is the contract's to say.
    const auto found = promised.find(name);
    auto effects = found == promised.end() ? Effects{} : found->second;
    // The consumer must still share what later code accesses.
    // A constructor or destructor has no row to say so in.
    if (address.kind != MirBodyKind::Function && !accessedLater[fn].empty())
      continue;
    for (const auto &root : accessedLater[fn])
      effects.try_emplace(root, false);
    if (!std::ranges::all_of(
            accessed.at(fn),
            [&](const auto &actual) {
              const auto row = effects.find(actual.first);
              return row != effects.end() &&
                     (row->second || !actual.second ||
                      !storage.at(byName.at(actual.first).front()).scalar);
            }) ||
        !std::ranges::all_of(effects, [&](const auto &effect) {
          return effect.first == packageAnyStorage ||
                 byName.contains(effect.first);
        }))
      continue;
    if (package.omitStorageAccess && !effects.empty())
      continue;
    // A thread-local variable has three parts.
    if (roots.size() + 3 * (used.size() + effects.size()) >= packageSymbolLimit)
      continue;
    if (!effects.empty()) {
      package.storageEffects.emplace(name, effects);
      for (const auto &effect : effects)
        if (byName.contains(effect.first))
          used.insert(effect.first);
    }
    roots.push_back(std::move(entry));
    pending.push_back(fn);
  }
  llvm::ValueToValueMapTy values;
  // The application emits the same weak definition for each rebound root.
  // The linker coalesces them, including for direct submodule imports.
  for (const auto &name : used) {
    // A part that the code leaves alone is defined all the same: the
    // consumer looks for the name.
    for (auto *global : byName.at(name)) {
      const auto &symbol = storage.at(global).symbol;
      auto *shared = new llvm::GlobalVariable(
          product, global->getValueType(), false,
          llvm::GlobalValue::WeakODRLinkage, global->getInitializer(), symbol,
          nullptr, global->getThreadLocalMode());
      shared->setAlignment(global->getAlign());
      if (global->isThreadLocal()) {
        shared->setVisibility(llvm::GlobalValue::HiddenVisibility);
        const llvm::Triple &triple = product.getTargetTriple();
        package.foreignImports.insert(
            triple.isOSBinFormatMachO() ? "_tlv_bootstrap" : "__tls_get_addr");
      }
      values[global] = shared;
      package.symbols.insert(symbol);
    }
  }
  std::vector<Fn> copied;
  while (!pending.empty()) {
    auto *fn = pending.back();
    pending.pop_back();
    if (values.count(fn))
      continue;
    if (service(*fn)) {
      auto *declaration = llvm::Function::Create(
          fn->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
          fn->getAddressSpace(), fn->getName(), &product);
      declaration->setCallingConv(fn->getCallingConv());
      declaration->setAttributes(fn->getAttributes());
      values[fn] = declaration;
      if (auto math = mathLibrarySymbol(*fn); !math.empty())
        package.foreignImports.insert(math);
      if (!package.runtimeSymbols.contains(fn->getName().str()) &&
          !portableIntrinsic(*fn))
        package.foreignImports.insert(fn->getName().str());
      continue;
    }
    auto *copy = llvm::Function::Create(
        fn->getFunctionType(), llvm::GlobalValue::InternalLinkage,
        fn->getAddressSpace(), "package.local", &product);
    copy->setCallingConv(fn->getCallingConv());
    copy->setAttributes(fn->getAttributes());
    values[fn] = copy;
    copied.push_back(fn);
    for (auto *child : callees[fn])
      pending.push_back(child);
    if (fn->hasPersonalityFn())
      pending.push_back(llvm::cast<llvm::Function>(fn->getPersonalityFn()));
  }
  // Each copied closure gets private copies of the anonymous data it reads
  // and the consumer's own name for each named constant.
  std::vector<llvm::GlobalVariable *> privateData;
  std::unordered_set<const llvm::Value *> visited;
  std::vector<llvm::Value *> worklist;
  for (auto *fn : copied)
    for (auto &block : *fn)
      for (auto &inst : block)
        for (auto &use : inst.operands())
          if (llvm::isa<llvm::Constant>(use.get()) &&
              !llvm::isa<llvm::Function>(use.get()))
            worklist.push_back(use.get());
  while (!worklist.empty()) {
    auto *value = worklist.back();
    worklist.pop_back();
    if (values.count(value) || !visited.insert(value).second)
      continue;
    if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(value)) {
      if (const auto named = constants.find(global); named != constants.end()) {
        auto *copy =
            new llvm::GlobalVariable(product, global->getValueType(), false,
                                     llvm::GlobalValue::WeakODRLinkage,
                                     global->getInitializer(), named->second);
        copy->setAlignment(global->getAlign());
        values[global] = copy;
        package.symbols.insert(named->second);
        continue;
      }
      privateData.push_back(global);
      worklist.push_back(global->getInitializer());
    } else if (auto *constant = llvm::dyn_cast<llvm::Constant>(value);
               constant && !llvm::isa<llvm::GlobalValue>(constant)) {
      for (auto &use : constant->operands())
        worklist.push_back(use.get());
    }
  }
  for (auto *global : privateData) {
    auto *copy = new llvm::GlobalVariable(
        product, global->getValueType(), global->isConstant(),
        llvm::GlobalValue::PrivateLinkage, nullptr, global->getName());
    copy->setAlignment(global->getAlign());
    copy->setUnnamedAddr(global->getUnnamedAddr());
    values[global] = copy;
  }
  for (auto *global : privateData)
    llvm::cast<llvm::GlobalVariable>(values[global])
        ->setInitializer(llvm::MapValue(global->getInitializer(), values));
  for (auto *fn : copied) {
    auto *copy = llvm::cast<llvm::Function>(values.lookup(fn));
    for (auto &arg : fn->args())
      values[&arg] = copy->getArg(arg.getArgNo());
    llvm::SmallVector<llvm::ReturnInst *, 4> returns;
    llvm::CloneFunctionInto(copy, fn, values,
                            llvm::CloneFunctionChangeType::DifferentModule,
                            returns);
    copy->setDSOLocal(true);
    copy->setMetadata("gti.source", nullptr);
    copy->removeFnAttr(pointerAdapter);
    copy->removeFnAttr(deferredAdapter);
    for (auto &block : *copy)
      for (auto &inst : block)
        for (const auto kind : {pointerCall, dispatchRoot})
          inst.setMetadata(kind, nullptr);
  }
  for (const auto &f : roots) {
    auto *copy = llvm::cast<llvm::Function>(values.lookup(f.definition));
    const auto &name = f.name;
    // MIR reasons about an opaque declaration conservatively. Give it the
    // usual fallible ABI even if the producer proved this definition total.
    auto entry =
        abi.gti(f.result, f.parameters, true, f.receiver, f.tracksCaller);
    if (f.mayFail) {
      if (copy->getFunctionType() != entry.type)
        throw std::logic_error("invalid checked package ABI");
      copy->setLinkage(llvm::GlobalValue::ExternalLinkage);
      copy->setName(name);
    } else {
      auto direct =
          abi.gti(f.result, f.parameters, false, f.receiver, f.tracksCaller);
      auto *wrapper = llvm::Function::Create(
          entry.type, llvm::GlobalValue::ExternalLinkage, name, &product);
      entry.applyTo(*wrapper);
      llvm::IRBuilder<> ir(
          llvm::BasicBlock::Create(product.getContext(), "", wrapper));
      llvm::SmallVector<llvm::Value *> args;
      for (auto &arg : wrapper->args()) {
        if (arg.getArgNo() == entry.failureDestination ||
            (arg.getArgNo() == entry.resultDestination &&
             !direct.resultDestination))
          continue;
        args.push_back(&arg);
      }
      auto *result = ir.CreateCall(copy, args);
      direct.applyTo(*result);
      if (!result->getType()->isVoidTy())
        ir.CreateStore(result, wrapper->getArg(*entry.resultDestination));
      ir.CreateRet(ir.getTrue());
    }
    // Only other GTI objects in the same link call an entry. Hiding it lets
    // the linker drop the ones that none of them uses.
    product.getFunction(name)->setVisibility(
        llvm::GlobalValue::HiddenVisibility);
    package.symbols.insert(name);
  }
}

} // namespace

void markPointerCall(llvm::CallBase &call) {
  call.setMetadata(pointerCall, llvm::MDNode::get(call.getContext(), {}));
}

void markPointerAdapter(llvm::Function &fn) { fn.addFnAttr(pointerAdapter); }

void markDeferredAdapter(llvm::Function &fn) {
  markPointerAdapter(fn);
  fn.addFnAttr(deferredAdapter);
}

std::string threadLocalSymbol(SymbolId symbol, llvm::StringRef part) {
  return "__gti_native_tls_" + std::to_string(symbol) + "_" + part.str();
}

std::string sharedThreadLocalSymbol(const std::string &name,
                                    llvm::StringRef part) {
  if (part == "value")
    return name;
  const auto digest = llvm::SHA256::hash(
      llvm::arrayRefFromStringRef(llvm::StringRef(name + "|" + part.str())));
  return std::string(compiledModuleDataPrefix) +
         llvm::toHex(digest, /*LowerCase=*/true);
}

std::string sharedConstantSymbol(const LoweredSymbol &symbol,
                                 const MirProgramInitializationStep &step,
                                 const llvm::GlobalVariable &global) {
  if (symbol.kind != SymbolKind::GlobalVariable || symbol.mutableBinding ||
      symbol.generated || symbol.internalLinkage || symbol.staticMember ||
      symbol.qualifiedName.empty() || !step.dataConstant ||
      step.storageKind != ProgramStorageKind::NamespaceGlobal ||
      step.requiresActiveCleanup || global.isThreadLocal() ||
      !global.hasInitializer() || !localConstant(*global.getInitializer()) ||
      global.getDataLayout().getTypeAllocSize(global.getValueType()) > 65536)
    return {};
  // The name covers the declaration and its whole value. Every object that
  // defines it therefore holds the same bytes.
  std::string identity;
  llvm::raw_string_ostream out(identity);
  out << "gti-shared-constant-1|" << symbol.qualifiedName << '|'
      << symbol.nameSource.start << '|'
      << global.getAlign().valueOrOne().value() << '|';
  global.getValueType()->print(out);
  out << '|';
  global.getInitializer()->print(out);
  const auto digest = llvm::SHA256::hash(
      llvm::arrayRefFromStringRef(llvm::StringRef(identity)));
  return std::string(compiledModuleDataPrefix) +
         llvm::toHex(digest, /*LowerCase=*/true);
}

std::unique_ptr<llvm::Module> preparePackageCode(
    llvm::Module &module, const LoweredProgram &program,
    std::span<const std::pair<MirBodyAddress, llvm::Function *>> definitions,
    LlvmPackageCode &package, Abi &abi, bool application) {
  auto product = package.producer ? moduleLike(module) : nullptr;
  if (product)
    emitCheckedEntries(*product, module, program, definitions, package, abi);
  else {
    const auto bound = [&](std::size_t id, const std::string &name,
                           auto &entries) {
      if (!package.symbols.contains(name)) {
        if (application)
          return;
        throw std::logic_error("missing checked package object");
      }
      if (package.toolchainSymbols.contains(name)) {
        ++package.toolchainFunctions;
        return;
      }
      entries.emplace(id, name);
      if (auto *fn = module.getFunction(name))
        for (auto *use : fn->users())
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(use);
              call && call->getCalledFunction() == fn)
            ++package.reusedCalls;
    };
    for (const auto &[id, name] : program.packageEntries())
      bound(id, name, package.checkedEntries);
    for (const auto &[id, name] : program.packageConstructors())
      bound(id, name, package.checkedConstructors);
    for (const auto &[id, name] : program.packageDestructors())
      bound(id, name, package.checkedDestructors);
  }
  return product;
}
} // namespace lang::native_llvm
