#include "package_code.h"
#include "abi.h"
#include "placement.h"
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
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
    return true;
  default:
    return false;
  }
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

// Immutable data without an identity of its own (string literals, failure
// locations): a private copy in the package object means the same as the
// consumer's copy.
bool portableConstant(const llvm::Value &v,
                      std::unordered_set<const llvm::Value *> &visiting) {
  if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(&v)) {
    if (!global->isConstant() || !global->hasInitializer() ||
        !global->hasLocalLinkage() || global->isThreadLocal() ||
        global->hasSection() || global->hasComdat())
      return false;
    return !visiting.insert(global).second ||
           portableConstant(*global->getInitializer(), visiting);
  }
  if (llvm::isa<llvm::GlobalValue, llvm::BlockAddress, llvm::InlineAsm>(v))
    return false;
  const auto *constant = llvm::dyn_cast<llvm::Constant>(&v);
  return !constant ||
         std::ranges::all_of(constant->operands(), [&](const llvm::Use &u) {
           return portableConstant(*u, visiting);
         });
}

bool portableConstant(const llvm::Value &v) {
  std::unordered_set<const llvm::Value *> visiting;
  return portableConstant(v, visiting);
}

bool directService(const llvm::Function &callee,
                   const LlvmPackageCode &package) {
  return portableIntrinsic(callee) ||
         (callee.isDeclaration() &&
          package.runtimeSymbols.contains(callee.getName().str()));
}

using Roots = std::unordered_map<llvm::GlobalVariable *, std::string>;
using Effects = std::map<std::string, bool>;
bool portableDefinition(llvm::Function &fn, const Roots &roots,
                        Effects &observed) {
  if (fn.isDeclaration() || fn.isVarArg() || fn.hasGC() ||
      fn.hasPersonalityFn() || fn.hasPrefixData() || fn.hasPrologueData() ||
      fn.hasComdat() || fn.hasSection() ||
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
      if (inst.isEHPad() ||
          std::ranges::any_of(attached, [](const auto &entry) {
            return entry.first != llvm::LLVMContext::MD_prof;
          }))
        return false;
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call && (!llvm::isa<llvm::CallInst>(call) || call->isInlineAsm() ||
                   call->hasOperandBundles() || call->isMustTailCall() ||
                   call->isConvergent() ||
                   call->hasFnAttr(llvm::Attribute::ReturnsTwice)))
        return false;
      if (call && !call->getCalledFunction())
        return false;
      for (auto &use : inst.operands()) {
        if ((call && call->isCallee(&use)) || portableConstant(*use))
          continue;
        // Accept direct scalar loads/stores only. An escaping address or
        // pointer arithmetic cannot be justified by a root read/write row.
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(use.get());
        if (!global || !roots.contains(global))
          return false;
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
            load && load->isSimple() && load->getPointerOperand() == global)
          observed.try_emplace(roots.at(global), false);
        else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                 store && store->isSimple() &&
                 store->getPointerOperand() == global)
          observed[roots.at(global)] = true;
        else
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
// immutable data, which it copies privately. Callbacks, mutable unbound data
// and indirect calls exclude the whole reverse call graph. Private callees
// need no separately exportable contract.
using Definitions =
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>;
void emitCheckedEntries(llvm::Module &product, llvm::Module &module,
                        const LoweredProgram &program, Definitions definitions,
                        LlvmPackageCode &package, Abi &abi) {
  auto promised = std::move(package.storageEffects);
  package.storageEffects.clear();
  if (package.checkedEntries.empty())
    return;
  Roots storage;
  std::map<std::string, llvm::GlobalVariable *> byName;
  for (const auto &[id, name] : package.storageSymbols) {
    auto *g = module.getGlobalVariable("__gti_native_v1_g" + std::to_string(id),
                                       true);
    if (g && g->hasInternalLinkage() && !g->isThreadLocal() &&
        g->hasInitializer() &&
        (g->getValueType()->isIntegerTy() ||
         g->getValueType()->isFloatingPointTy()) &&
        localConstant(*g->getInitializer())) {
      storage.emplace(g, name);
      byName.emplace(name, g);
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
  std::unordered_map<Fn, std::vector<Fn>> callers, callees;
  std::unordered_set<Fn> excluded;
  std::vector<Fn> pending;
  for (auto &fn : module) {
    if (service(fn))
      continue;
    if (!portableDefinition(fn, storage, accessed[&fn])) {
      pending.push_back(&fn);
      continue;
    }
    for (auto &block : fn)
      for (auto &inst : block) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          auto *callee = call->getCalledFunction();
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
      for (const auto &[name, write] : accessed.at(fn)) {
        auto [it, added] = accessed.at(parent).try_emplace(name, write);
        changed |= added || (write && !it->second);
        it->second |= write;
      }
      if (changed)
        pending.push_back(parent);
    }
  }
  std::set<std::string> used;
  std::vector<std::pair<HirFunctionInstanceId, Fn>> roots;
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
  const auto hierarchySignature = [&](const MirFunctionInstance &f) {
    if (carries(f.returnType) || std::ranges::any_of(f.parameterTypes, carries))
      return true;
    const auto *owner = f.owner ? mir.findClassInstance(*f.owner) : nullptr;
    return owner && hierarchyStorage(owner->type);
  };
  for (auto [id, fn] : definitions) {
    if (!package.checkedEntries.contains(id) || excluded.contains(fn) ||
        program.instanceIdentities().functions.at(id - 1).empty() ||
        hierarchySignature(mir.functionInstances().at(id - 1)))
      continue;
    const auto &name = package.checkedEntries.at(id);
    const auto &actual = accessed.at(fn);
    auto expected = promised.find(name);
    if (expected == promised.end() ? !actual.empty()
                                   : expected->second != actual)
      continue;
    if (roots.size() + used.size() + actual.size() >= 4096)
      continue;
    if (!actual.empty()) {
      package.storageEffects.emplace(name, actual);
      for (const auto &effect : actual)
        used.insert(effect.first);
    }
    roots.emplace_back(id, fn);
    pending.push_back(fn);
  }
  llvm::ValueToValueMapTy values;
  // The application emits the same weak definition for each rebound root.
  // The linker coalesces them, including for direct submodule imports.
  for (const auto &name : used) {
    auto *global = byName.at(name);
    auto *shared = new llvm::GlobalVariable(
        product, global->getValueType(), false,
        llvm::GlobalValue::WeakODRLinkage, global->getInitializer(), name);
    shared->setAlignment(global->getAlign());
    values[global] = shared;
    package.symbols.insert(name);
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
      if (!directService(*fn, package))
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
  }
  // Each copied closure gets private copies of the immutable data it reads.
  std::vector<llvm::GlobalVariable *> constants;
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
      constants.push_back(global);
      worklist.push_back(global->getInitializer());
    } else if (auto *constant = llvm::dyn_cast<llvm::Constant>(value);
               constant && !llvm::isa<llvm::GlobalValue>(constant)) {
      for (auto &use : constant->operands())
        worklist.push_back(use.get());
    }
  }
  for (auto *global : constants) {
    auto *copy = new llvm::GlobalVariable(product, global->getValueType(), true,
                                          llvm::GlobalValue::PrivateLinkage,
                                          nullptr, global->getName());
    copy->setAlignment(global->getAlign());
    copy->setUnnamedAddr(global->getUnnamedAddr());
    values[global] = copy;
  }
  for (auto *global : constants)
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
  }
  for (auto [id, fn] : roots) {
    auto *copy = llvm::cast<llvm::Function>(values.lookup(fn));
    auto &name = package.checkedEntries.at(id);
    const auto &f = program.mir().functionInstances().at(id - 1);
    // MIR reasons about an opaque declaration conservatively. Give it the
    // usual fallible ABI even if the producer proved this definition total.
    const bool receiver = f.owner && !f.staticMember;
    auto entry =
        abi.gti(f.returnType, f.parameterTypes, true, receiver, f.tracksCaller);
    if (f.mayRaiseDefinedFailure) {
      if (copy->getFunctionType() != entry.type)
        throw std::logic_error("invalid checked package ABI");
      copy->setLinkage(llvm::GlobalValue::ExternalLinkage);
      copy->setName(name);
    } else {
      auto direct = abi.gti(f.returnType, f.parameterTypes, false, receiver,
                            f.tracksCaller);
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
    package.symbols.insert(name);
  }
}

} // namespace

std::unique_ptr<llvm::Module> preparePackageCode(
    llvm::Module &module, const LoweredProgram &program,
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>
        definitions,
    LlvmPackageCode &package, Abi &abi) {
  auto product = package.producer ? moduleLike(module) : nullptr;
  if (product)
    emitCheckedEntries(*product, module, program, definitions, package, abi);
  else {
    for (const auto &[id, name] : program.packageEntries()) {
      if (!package.symbols.contains(name))
        throw std::logic_error("missing checked package object");
      package.checkedEntries.emplace(id, name);
      if (auto *fn = module.getFunction(name))
        for (auto *use : fn->users())
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(use);
              call && call->getCalledFunction() == fn)
            ++package.reusedCalls;
    }
  }
  return product;
}
} // namespace lang::native_llvm
