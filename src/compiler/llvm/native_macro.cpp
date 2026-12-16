#include "../mir_native_macro.h"
#include "session.h"

#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Error.h>

#include <map>
#include <stdexcept>

namespace lang::macro_native {
namespace {

template <class T> T checked(llvm::Expected<T> result) {
  if (!result)
    throw std::runtime_error(llvm::toString(result.takeError()));
  return std::move(*result);
}

// All addresses belong to this invocation. The generated module has no
// imports, process symbol generator, GTI runtime, or user-provided IR.
struct NativeImage final : Image {
  std::unique_ptr<llvm::orc::LLJIT> jit;
};

class Lowering {
  llvm::Module &module;
  llvm::IRBuilder<> ir;
  Services services;
  llvm::PointerType *ptr = ir.getPtrTy();
  llvm::IntegerType *word = ir.getInt64Ty();
  llvm::FunctionType *service =
      llvm::FunctionType::get(word, {ptr, ptr, ptr}, false);
  std::map<std::tuple<MirOperation, unsigned, bool>, llvm::Function *>
      arithmetic;

  template <class T> llvm::Constant *address(T *pointer) {
    return llvm::ConstantExpr::getIntToPtr(
        ir.getInt64(reinterpret_cast<std::uintptr_t>(pointer)), ptr);
  }

  llvm::Value *kernel(const MirInstruction &instruction) {
    auto *none = llvm::ConstantPointerNull::get(ptr);
    if (instruction.kind != MirInstructionKind::Compute)
      return none;
    const auto domain = constantIntegerDomain(instruction.info.type);
    if (!domain || domain->width > 64 || !domain->width)
      return none;
    const bool sign = domain->signedValue;
    llvm::Intrinsic::ID id;
    switch (instruction.operation) {
    case MirOperation::Add:
      id = sign ? llvm::Intrinsic::sadd_with_overflow
                : llvm::Intrinsic::uadd_with_overflow;
      break;
    case MirOperation::Subtract:
      id = sign ? llvm::Intrinsic::ssub_with_overflow
                : llvm::Intrinsic::usub_with_overflow;
      break;
    case MirOperation::Multiply:
      id = sign ? llvm::Intrinsic::smul_with_overflow
                : llvm::Intrinsic::umul_with_overflow;
      break;
    default:
      return none;
    }
    auto &fn = arithmetic[{instruction.operation, domain->width, sign}];
    if (fn)
      return fn;
    llvm::IRBuilderBase::InsertPointGuard saved(ir);
    fn = llvm::Function::Create(
        llvm::FunctionType::get(word, {word, word, ptr}, false),
        llvm::Function::InternalLinkage, "checked", module);
    ir.SetInsertPoint(
        llvm::BasicBlock::Create(module.getContext(), "entry", fn));
    auto *type = ir.getIntNTy(domain->width);
    auto *pair = ir.CreateBinaryIntrinsic(
        id, ir.CreateTruncOrBitCast(fn->getArg(0), type),
        ir.CreateTruncOrBitCast(fn->getArg(1), type));
    ir.CreateStore(ir.CreateZExt(ir.CreateExtractValue(pair, 1), word),
                   fn->getArg(2));
    ir.CreateRet(ir.CreateIntCast(ir.CreateExtractValue(pair, 0), word, sign));
    return fn;
  }

public:
  Lowering(llvm::Module &module, Services services)
      : module(module), ir(module.getContext()), services(services) {}

  void emit(const MirBody &body, const std::string &name) {
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(ir.getVoidTy(), {ptr}, false),
        llvm::Function::ExternalLinkage, name, module);
    auto block = [&] {
      return llvm::BasicBlock::Create(module.getContext(), "", fn);
    };
    auto *entry = block();
    auto *stop = block();
    ir.SetInsertPoint(stop);
    ir.CreateRetVoid();
    std::unordered_map<MirBlockId, llvm::BasicBlock *> labels;
    for (const auto &bb : body.blocks)
      labels.emplace(bb.id, block());
    ir.SetInsertPoint(entry);
    ir.CreateBr(labels.at(body.entry));
    for (const auto &bb : body.blocks) {
      ir.SetInsertPoint(labels.at(bb.id));
      for (const auto &inst : bb.instructions) {
        auto *success =
            ir.CreateCall(service, address(services.instruction(inst.kind)),
                          {fn->getArg(0), address(&inst), kernel(inst)});
        auto *next = block();
        ir.CreateCondBr(ir.CreateIsNotNull(success), next, stop);
        ir.SetInsertPoint(next);
      }

      // Zero stops this frame (return, exception, failure or exhausted limit).
      // Only verified static successors can be entered, even for switches.
      const auto &term = bb.terminator;
      auto *target = ir.CreateCall(
          service, address(services.terminator(term.kind)),
          {fn->getArg(0), address(&bb), llvm::ConstantPointerNull::get(ptr)});
      switch (term.kind) {
      case MirTerminatorKind::Goto:
      case MirTerminatorKind::Invoke:
        ir.CreateCondBr(ir.CreateIsNotNull(target), labels.at(term.target),
                        stop);
        break;
      case MirTerminatorKind::Branch:
      case MirTerminatorKind::Switch: {
        auto *dispatch = ir.CreateSwitch(target, stop);
        auto add = [&](MirBlockId label) {
          auto *key = ir.getInt64(label);
          if (dispatch->findCaseValue(key) == dispatch->case_default())
            dispatch->addCase(key, labels.at(label));
        };
        add(term.target);
        if (term.kind == MirTerminatorKind::Branch)
          add(term.elseTarget);
        else
          for (const auto &arm : term.switchTargets)
            add(arm.target);
        break;
      }
      default:
        ir.CreateRetVoid();
        break;
      }
    }
  }
};

} // namespace

std::unique_ptr<Image> compile(const MirProgram &program, Services services) {
  native_llvm::initializeHostTarget();
  auto image = std::make_unique<NativeImage>();
  auto host = checked(llvm::orc::JITTargetMachineBuilder::detectHost());
  host.setCodeGenOptLevel(llvm::CodeGenOptLevel::None);
  image->jit = checked(llvm::orc::LLJITBuilder()
                           .setJITTargetMachineBuilder(std::move(host))
                           .setLinkProcessSymbolsByDefault(false)
                           .setPlatformSetUp(llvm::orc::setUpInactivePlatform)
                           .setNumCompileThreads(0)
                           .create());
  auto context = std::make_unique<llvm::LLVMContext>();
  auto module = std::make_unique<llvm::Module>("macro", *context);
  module->setDataLayout(image->jit->getDataLayout());
  module->setTargetTriple(image->jit->getTargetTriple());
  std::vector<std::pair<const MirBody *, std::string>> names;
  {
    Lowering lowering(*module, services);
    for (auto address : enumerateMirBodyAddresses(program)) {
      const auto *body = findMirBody(program, address);
      if (!body || body->blocks.empty())
        continue;
      auto &item =
          names.emplace_back(body, "macro_" + std::to_string(names.size()));
      lowering.emit(*body, item.second);
    }
  }
  std::string reason;
  llvm::raw_string_ostream diagnostics(reason);
  if (llvm::verifyModule(*module, &diagnostics))
    throw std::runtime_error(reason);
  if (auto err =
          image->jit->addIRModule({std::move(module), std::move(context)}))
    throw std::runtime_error(llvm::toString(std::move(err)));
  for (const auto &[body, name] : names)
    image->bodies.emplace(body,
                          checked(image->jit->lookup(name)).toPtr<Body>());
  return image;
}
} // namespace lang::macro_native
