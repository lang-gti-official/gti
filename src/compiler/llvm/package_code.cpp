#include "package_code.h"
#include "gti/compiled_interface_names.h"
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Transforms/Utils/Cloning.h>

namespace lang::native_llvm {
namespace {
using Captures = llvm::SmallVector<llvm::Constant *, 8>;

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
    return true;
  default:
    return false;
  }
}

enum class OperandScope { Local, Address, Unsupported };
OperandScope operandScope(const llvm::Value &value) {
  if (llvm::isa<llvm::BlockAddress, llvm::InlineAsm>(value))
    return OperandScope::Unsupported;
  if (auto *var = llvm::dyn_cast<llvm::GlobalVariable>(&value))
    return var->isThreadLocal() ? OperandScope::Unsupported
                                : OperandScope::Address;
  if (auto *fn = llvm::dyn_cast<llvm::Function>(&value))
    return fn->isIntrinsic() ? OperandScope::Unsupported
                             : OperandScope::Address;
  if (llvm::isa<llvm::GlobalValue>(value))
    return OperandScope::Unsupported;
  auto result = OperandScope::Local;
  if (auto *constant = llvm::dyn_cast<llvm::Constant>(&value))
    for (const auto &part : constant->operands()) {
      auto scope = operandScope(*part);
      if (scope == OperandScope::Unsupported)
        return scope;
      if (scope == OperandScope::Address)
        result = scope;
    }
  if (result == OperandScope::Address && !value.getType()->isPointerTy())
    return OperandScope::Unsupported;
  return result;
}

bool directService(const llvm::Function &callee,
                   const LlvmPackageCode &package) {
  return portableIntrinsic(callee) ||
         (callee.isDeclaration() &&
          package.runtimeSymbols.contains(callee.getName().str()));
}

// Each pointer crossing the object boundary is supplied by the consumer.
// This preserves the address of its statics, literal storage and callbacks.
// Capture the whole constant operand, including any GEP or address-space cast.
std::optional<Captures> bodyCaptures(llvm::Function &fn,
                                     const LlvmPackageCode &package) {
  if (fn.isDeclaration() || fn.isVarArg() || fn.hasGC() ||
      fn.hasPersonalityFn() || fn.hasPrefixData() || fn.hasPrologueData() ||
      fn.hasComdat() || fn.hasSection() ||
      fn.hasFnAttribute(llvm::Attribute::AlwaysInline) ||
      fn.hasFnAttribute(llvm::Attribute::InlineHint) ||
      fn.hasFnAttribute(llvm::Attribute::Naked) ||
      fn.hasFnAttribute(llvm::Attribute::ReturnsTwice) || fn.isConvergent())
    return {};
  llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>> metadata;
  fn.getAllMetadata(metadata);
  if (std::ranges::any_of(metadata, [&](const auto &entry) {
        return entry.first != fn.getContext().getMDKindID("gti.source");
      }))
    return {};
  // Some calling conventions reserve the last argument, and some ABI-only
  // operands cannot be passed through the uniform native entry point.
  if (fn.getCallingConv() != llvm::CallingConv::C)
    return {};
  for (const auto &arg : fn.args())
    if (arg.hasInAllocaAttr() ||
        arg.hasAttribute(llvm::Attribute::Preallocated) ||
        arg.hasSwiftSelfAttr() || arg.hasSwiftErrorAttr())
      return {};
  Captures captures;
  for (auto &block : fn) {
    if (block.hasAddressTaken())
      return {};
    for (auto &inst : block) {
      if (inst.hasMetadata() || inst.isEHPad())
        return {};
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call && (!llvm::isa<llvm::CallInst>(call) || call->isInlineAsm() ||
                   call->hasOperandBundles() || call->isMustTailCall() ||
                   call->isConvergent() ||
                   call->hasFnAttr(llvm::Attribute::ReturnsTwice)))
        return {};
      for (auto &use : inst.operands()) {
        if (call && call->isCallee(&use)) {
          if (auto *target = call->getCalledFunction()) {
            if (directService(*target, package))
              continue;
            // ABI attributes on an indirect call must be explicit at its
            // site. Keep unfamiliar native and intrinsic calls on the
            // ordinary compilation path.
            if (target->isDeclaration() || target->isIntrinsic() ||
                target->getCallingConv() != call->getCallingConv() ||
                target->getAttributes().getRetAttrs() !=
                    call->getAttributes().getRetAttrs())
              return {};
            for (unsigned i = 0; i < target->arg_size(); ++i)
              if (target->getAttributes().getParamAttrs(i) !=
                  call->getAttributes().getParamAttrs(i))
                return {};
          }
        }
        switch (operandScope(*use)) {
        case OperandScope::Local:
          break;
        case OperandScope::Unsupported:
          return {};
        case OperandScope::Address: {
          if (!package.allowBindings ||
              (call && call->isArgOperand(&use) &&
               call->paramHasAttr(call->getArgOperandNo(&use),
                                  llvm::Attribute::ImmArg)))
            return {};
          auto *constant = llvm::cast<llvm::Constant>(use.get());
          if (!llvm::is_contained(captures, constant))
            captures.push_back(constant);
          if (captures.size() > 16)
            return {};
          break;
        }
        }
      }
    }
  }
  return captures;
}

llvm::Function *external(llvm::Module &module, const llvm::Function &original,
                         llvm::StringRef name, const Captures &captures) {
  llvm::SmallVector<llvm::Type *> types(original.getFunctionType()->params());
  for (const auto *value : captures)
    types.push_back(value->getType());
  auto *type = llvm::FunctionType::get(original.getReturnType(), types,
                                       original.isVarArg());
  if (auto *existing = module.getFunction(name)) {
    if (existing->getFunctionType() != type ||
        existing->getCallingConv() != original.getCallingConv())
      throw std::logic_error("incompatible compiled package function identity");
    return existing;
  }
  auto *fn = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                                    original.getAddressSpace(), name, &module);
  fn->setCallingConv(original.getCallingConv());
  fn->setAttributes(original.getAttributes());
  if (!captures.empty())
    fn->removeFnAttr(llvm::Attribute::Memory);
  return fn;
}

void cloneBody(llvm::Module &module, llvm::Function &source,
               llvm::StringRef name, const Captures &captures,
               const LlvmPackageCode &package) {
  auto *copy = external(module, source, name, captures);
  if (!copy->isDeclaration())
    return;
  llvm::ValueToValueMapTy values;
  for (auto &arg : source.args())
    values[&arg] = copy->getArg(arg.getArgNo());
  for (size_t i = 0; i < captures.size(); ++i)
    values[captures[i]] = copy->getArg(source.arg_size() + i);
  for (auto &block : source)
    for (auto &inst : block)
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst))
        if (auto *fn = call->getCalledFunction();
            fn && directService(*fn, package))
          values[fn] = external(module, *fn, fn->getName(), {});
  llvm::SmallVector<llvm::ReturnInst *, 4> returns;
  llvm::CloneFunctionInto(copy, &source, values,
                          llvm::CloneFunctionChangeType::DifferentModule,
                          returns);
  if (!captures.empty())
    copy->removeFnAttr(llvm::Attribute::Memory);
  copy->setMetadata("gti.source", nullptr);
  for (auto &block : *copy) {
    block.setName("");
    for (auto &inst : block)
      inst.setName("");
  }
  for (auto &arg : copy->args())
    arg.setName("");
}

std::unique_ptr<llvm::Module> moduleLike(llvm::Module &source) {
  auto result =
      std::make_unique<llvm::Module>("gti.package", source.getContext());
  result->setTargetTriple(source.getTargetTriple());
  result->setDataLayout(source.getDataLayout());
  return result;
}

struct Binding {
  llvm::Function *source;
  std::string symbol;
  Captures captures;
};
void bindDefinition(llvm::Module &module, const Binding &binding,
                    LlvmPackageCode &package) {
  auto &original = *binding.source;
  const auto &captures = binding.captures;
  auto *callee = external(module, original, binding.symbol, captures);
  llvm::SmallVector<llvm::CallInst *> calls;
  for (auto *use : original.users())
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(use);
        call && call->getCalledFunction() == &original &&
        !call->isMustTailCall() && !call->hasOperandBundles() &&
        !call->hasMetadata() &&
        call->getFunctionType() == original.getFunctionType() &&
        call->getCallingConv() == original.getCallingConv())
      if (!llvm::is_contained(calls, call))
        calls.push_back(call);
  // Keep the source function's address available for vtables and callbacks.
  // Rewrite direct calls with their original ABI and the consumer's bindings.
  for (auto *call : calls) {
    if (captures.empty()) {
      call->setCalledFunction(callee);
    } else {
      llvm::SmallVector<llvm::Value *> args(call->args());
      args.append(captures.begin(), captures.end());
      auto *replacement = llvm::CallInst::Create(
          callee->getFunctionType(), callee, args, "", call->getIterator());
      replacement->setCallingConv(call->getCallingConv());
      replacement->setAttributes(call->getAttributes());
      replacement->removeFnAttr(llvm::Attribute::Memory);
      replacement->setDebugLoc(call->getDebugLoc());
      replacement->copyMetadata(*call);
      replacement->takeName(call);
      call->replaceAllUsesWith(replacement);
      call->eraseFromParent();
    }
    ++package.reusedCalls;
  }
}
} // namespace

std::unique_ptr<llvm::Module> preparePackageCode(
    llvm::Module &module, const LoweredProgram &program,
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>
        definitions,
    LlvmPackageCode &package) {
  auto product = package.producer ? moduleLike(module) : nullptr;
  std::vector<Binding> bindings;
  for (const auto &[id, fn] : definitions) {
    const auto *instance = program.findFunctionInstance(id);
    if (!instance)
      continue;
    const auto owner = package.sourceScopes.find(instance->sourceUnit);
    if (owner == package.sourceScopes.end())
      continue;
    auto captures = bodyCaptures(*fn, package);
    if (!captures)
      continue;
    auto candidate = moduleLike(module);
    cloneBody(*candidate, *fn, "body", *captures, package);
    std::string contract;
    llvm::raw_string_ostream stream(contract);
    stream << owner->second << '\n';
    candidate->print(stream, nullptr);
    const auto digest =
        llvm::SHA256::hash(llvm::arrayRefFromStringRef(contract));
    auto symbol =
        std::string(compiledModuleFunctionPrefix) + llvm::toHex(digest, true);
    if (product) {
      if (package.symbols.size() >= 4096)
        continue;
      cloneBody(*product, *fn, symbol, *captures, package);
      package.symbols.insert(std::move(symbol));
    } else if (package.symbols.contains(symbol)) {
      if (module.getNamedValue(symbol))
        throw BackendUnsupportedError(
            "package native symbol collides with an existing declaration");
      bindings.push_back({fn, std::move(symbol), std::move(*captures)});
    }
  }
  for (const auto &binding : bindings)
    bindDefinition(module, binding, package);
  return product;
}
} // namespace lang::native_llvm
