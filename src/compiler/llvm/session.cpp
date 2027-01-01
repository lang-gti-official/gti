#include "session.h"
#include "abi.h"
#include "checked_float.h"
#include "checked_offsets.h"
#include "checked_ranges.h"
#include "checked_reductions.h"
#include "debug_info.h"
#include "dispatch.h"
#include "failure.h"
#include "gti/support.h"
#include "instrumentation.h"
#include "loop_invariants.h"
#include "optimized_units.h"
#include "package_code.h"
#include "private_atomics.h"

#include <filesystem>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/xxhash.h>
#include <llvm/Transforms/IPO/StripDeadPrototypes.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/CodeGen/TargetLowering.h>
#include <llvm/CodeGen/TargetSubtargetInfo.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/ConstantRange.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DiagnosticInfo.h>
#include <llvm/IR/DiagnosticPrinter.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Operator.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/thread.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/IPO/ElimAvailExtern.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/IPO/HotColdSplitting.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/SplitModule.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <exception>
#include <functional>
#include <latch>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

namespace lang::native_llvm {

bool specializeBoundedRecursion(llvm::Module &module) {
  // This is a bounded first profile of call-site range specialization. These
  // operations bound every defined result without a memory, path, nowrap or
  // undef assumption. In particular, never look through freeze: freezing a
  // poison remainder may yield a value outside the remainder's domain.
  const auto maximum = [](llvm::Value *value) -> std::optional<llvm::APInt> {
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      if (binary->getOpcode() == llvm::Instruction::URem) {
        const auto *divisor =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (divisor && !divisor->isZero())
          return divisor->getValue() - 1;
      }
      if (binary->getOpcode() == llvm::Instruction::And)
        for (auto &operand : binary->operands())
          if (const auto *mask =
                  llvm::dyn_cast<llvm::ConstantInt>(operand.get()))
            return mask->getValue();
    }
    if (const auto *extension = llvm::dyn_cast<llvm::ZExtInst>(value))
      return llvm::APInt::getLowBitsSet(
          value->getType()->getIntegerBitWidth(),
          extension->getSrcTy()->getIntegerBitWidth());
    return std::nullopt;
  };
  constexpr unsigned maximumClones = 8;
  constexpr unsigned maximumBodyInstructions = 192;
  constexpr unsigned maximumAddedInstructions = 1024;
  llvm::SmallVector<llvm::Function *> candidates;
  for (auto &function : module)
    if (!function.isDeclaration() && function.hasLocalLinkage() &&
        !function.isVarArg() && !function.hasPersonalityFn() &&
        !function.hasAddressTaken() && !function.hasComdat() &&
        !function.hasFnAttribute("gti.range-specialized") &&
        !function.hasFnAttribute(llvm::Attribute::OptimizeNone) &&
        !function.hasFnAttribute(llvm::Attribute::OptimizeForSize) &&
        !function.hasFnAttribute(llvm::Attribute::MinSize) &&
        !function.hasFnAttribute(llvm::Attribute::Convergent) &&
        !function.hasFnAttribute(llvm::Attribute::NoDuplicate) &&
        !function.hasFnAttribute(llvm::Attribute::ReturnsTwice) &&
        function.size() <= 32 &&
        function.getInstructionCount() <= maximumBodyInstructions)
      candidates.push_back(&function);
  unsigned clones = 0, added = 0;
  for (auto *function : candidates) {
    llvm::SmallVector<llvm::CallInst *> recursive;
    bool eligible = true, checkedArithmetic = false;
    for (auto &block : *function) {
      if (block.hasAddressTaken())
        eligible = false;
      for (auto &instruction : block) {
        if (llvm::isa<llvm::WithOverflowInst>(instruction))
          checkedArithmetic = true;
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
          if (!llvm::isa<llvm::CallInst>(call) || call->isConvergent() ||
              call->cannotDuplicate() || call->getNumOperandBundles() ||
              call->hasFnAttr(llvm::Attribute::ReturnsTwice) ||
              llvm::cast<llvm::CallInst>(call)->isMustTailCall())
            eligible = false;
          if (call->getCalledFunction() == function) {
            if (call->getFunctionType() != function->getFunctionType() ||
                call->getCallingConv() != function->getCallingConv())
              eligible = false;
            else if (auto *direct = llvm::dyn_cast<llvm::CallInst>(call))
              recursive.push_back(direct);
          }
        }
      }
    }
    if (!eligible || !checkedArithmetic || recursive.empty())
      continue;
    llvm::SmallVector<std::pair<unsigned, llvm::APInt>> bounds;
    for (auto &argument : function->args()) {
      const auto *integer =
          llvm::dyn_cast<llvm::IntegerType>(argument.getType());
      if (!integer || integer->getBitWidth() < 8 ||
          integer->getBitWidth() > 64 ||
          argument.hasAttribute(llvm::Attribute::Range))
        continue;
      std::optional<llvm::APInt> bound;
      for (auto *call : recursive) {
        const auto known = maximum(call->getArgOperand(argument.getArgNo()));
        if (!known) {
          bound.reset();
          break;
        }
        bound = bound ? llvm::APIntOps::umax(*bound, *known) : *known;
      }
      // Leave minor refinements to ordinary interprocedural propagation.
      if (bound && bound->getActiveBits() + 4 <= integer->getBitWidth()) {
        bounds.emplace_back(argument.getArgNo(), *bound);
        if (bounds.size() == 2)
          break;
      }
    }
    const auto cost = function->getInstructionCount();
    if (bounds.empty() || clones == maximumClones ||
        cost > maximumAddedInstructions - added)
      continue;
    llvm::ValueToValueMapTy mapping;
    auto *specialized = llvm::CloneFunction(function, mapping);
    specialized->setName(function->getName() + ".bounded");
    specialized->addFnAttr("gti.range-specialized");
    function->addFnAttr("gti.range-specialized");
    for (const auto &[index, bound] : bounds)
      specialized->addParamAttr(
          index, llvm::Attribute::get(
                     module.getContext(), llvm::Attribute::Range,
                     llvm::ConstantRange(llvm::APInt(bound.getBitWidth(), 0),
                                         bound + 1)));
    // A parameter range preserves poison semantics; unlike llvm.assume it
    // does not introduce a new poison-consuming operation at function entry.
    // Both the original and cloned self calls satisfy the recorded ranges.
    // Other callers keep the original unrestricted signature and failures.
    for (auto *call : recursive) {
      auto *copy = llvm::cast<llvm::CallInst>(mapping.lookup(call));
      copy->setCalledFunction(specialized);
      call->setCalledFunction(specialized);
    }
    ++clones;
    added += cost;
  }
  return clones != 0;
}

void promotePrivateScalarResults(
    llvm::Module &module,
    llvm::function_ref<void(llvm::Function &, llvm::Function &)> replaced) {
  const auto nextInstruction = [](llvm::Instruction *instruction) {
    do {
      instruction = instruction->getNextNode();
    } while (llvm::isa_and_nonnull<llvm::DbgInfoIntrinsic>(instruction));
    return instruction;
  };
  const auto previousInstruction = [](llvm::Instruction *instruction) {
    do {
      instruction = instruction->getPrevNode();
    } while (llvm::isa_and_nonnull<llvm::DbgInfoIntrinsic>(instruction));
    return instruction;
  };
  llvm::SmallVector<llvm::Function *> candidates;
  for (auto &function : module)
    if (!function.isDeclaration() && function.hasLocalLinkage() &&
        !function.isVarArg() && function.arg_size() > 0 &&
        function.getReturnType()->isIntegerTy(1) &&
        function.getAttributes().hasParamAttr(0, "gti.scalar-result"))
      candidates.push_back(&function);
  for (auto *function : candidates) {
    llvm::SmallVector<llvm::CallInst *> calls;
    bool eligible = !function->use_empty();
    for (auto &use : function->uses()) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
      if (!call || !call->isCallee(&use) ||
          call->getFunctionType() != function->getFunctionType() ||
          call->isMustTailCall() || call->getNumOperandBundles() != 0 ||
          call->isConvergent()) {
        eligible = false;
        break;
      }
      calls.push_back(call);
    }
    if (!eligible)
      continue;
    llvm::Type *scalar = nullptr;
    llvm::Align alignment(1);
    llvm::SmallVector<llvm::StoreInst *> stores;
    llvm::SmallVector<llvm::ReturnInst *> returns;
    auto *destination = function->getArg(0);
    // The result address never participates in the computation or escapes.
    // Each write is the final operation of a successful return, so moving it
    // to the caller cannot reorder it with another observable callee action,
    // even if the caller's destination aliases an ordinary input.
    for (auto *user : destination->users()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
      auto *returned =
          store
              ? llvm::dyn_cast_or_null<llvm::ReturnInst>(nextInstruction(store))
              : nullptr;
      auto *status =
          returned
              ? llvm::dyn_cast<llvm::ConstantInt>(returned->getReturnValue())
              : nullptr;
      auto *type = store ? store->getValueOperand()->getType() : nullptr;
      if (!store || store->getPointerOperand() != destination ||
          store->isVolatile() || store->isAtomic() || !status ||
          !status->isOne() ||
          (!type->isIntegerTy() && !type->isFloatTy() && !type->isDoubleTy()) ||
          (type->isIntegerTy() && type->getIntegerBitWidth() > 64) ||
          (scalar && scalar != type)) {
        eligible = false;
        break;
      }
      alignment = stores.empty() ? store->getAlign()
                                 : std::min(alignment, store->getAlign());
      scalar = type;
      stores.push_back(store);
    }
    if (!eligible || stores.empty())
      continue;
    for (auto &block : *function)
      if (auto *returned =
              llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator())) {
        auto *status =
            llvm::dyn_cast<llvm::ConstantInt>(returned->getReturnValue());
        auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(
            previousInstruction(returned));
        if (!status ||
            (status->isOne() &&
             (!store || store->getPointerOperand() != destination))) {
          eligible = false;
          break;
        }
        returns.push_back(returned);
      }
    if (!eligible)
      continue;
    auto &context = module.getContext();
    auto *resultType =
        llvm::StructType::get(scalar, llvm::Type::getInt1Ty(context));
    llvm::SmallVector<llvm::Type *> parameterTypes;
    llvm::SmallVector<llvm::AttributeSet> parameterAttributes;
    for (unsigned index = 1; index < function->arg_size(); ++index) {
      parameterTypes.push_back(function->getArg(index)->getType());
      parameterAttributes.push_back(
          function->getAttributes().getParamAttrs(index));
    }
    auto *promoted = llvm::Function::Create(
        llvm::FunctionType::get(resultType, parameterTypes, false),
        function->getLinkage(), function->getName() + ".scalar", module);
    promoted->copyAttributesFrom(function);
    promoted->setAttributes(llvm::AttributeList::get(
        context, function->getAttributes().getFnAttrs(), {},
        parameterAttributes));
    promoted->copyMetadata(function, 0);
    promoted->setSubprogram(function->getSubprogram());
    for (unsigned index = 1; index < function->arg_size(); ++index) {
      auto *argument = promoted->getArg(index - 1);
      argument->takeName(function->getArg(index));
      function->getArg(index)->replaceAllUsesWith(argument);
    }
    promoted->splice(promoted->begin(), function);
    for (auto *returned : returns) {
      auto *status = llvm::cast<llvm::ConstantInt>(returned->getReturnValue());
      llvm::Value *value = llvm::PoisonValue::get(scalar);
      if (status->isOne()) {
        auto *store =
            llvm::cast<llvm::StoreInst>(previousInstruction(returned));
        value = store->getValueOperand();
        store->eraseFromParent();
      }
      llvm::IRBuilder<> builder(returned);
      llvm::Value *result = builder.CreateInsertValue(
          llvm::PoisonValue::get(resultType), value, 0);
      result = builder.CreateInsertValue(result, status, 1);
      builder.CreateRet(result);
      returned->eraseFromParent();
    }
    for (auto *call : calls) {
      llvm::SmallVector<llvm::Value *> arguments;
      llvm::SmallVector<llvm::AttributeSet> attributes;
      for (unsigned index = 1; index < call->arg_size(); ++index) {
        arguments.push_back(call->getArgOperand(index));
        attributes.push_back(call->getAttributes().getParamAttrs(index));
      }
      llvm::IRBuilder<> builder(call);
      auto *result = builder.CreateCall(promoted, arguments);
      result->setCallingConv(call->getCallingConv());
      result->setAttributes(llvm::AttributeList::get(
          context, call->getAttributes().getFnAttrs(), {}, attributes));
      result->setDebugLoc(call->getDebugLoc());
      auto *status = builder.CreateExtractValue(result, 1);
      call->replaceAllUsesWith(status);
      auto *publication =
          llvm::SplitBlockAndInsertIfThen(status, call->getNextNode(), false);
      builder.SetInsertPoint(publication);
      builder.CreateAlignedStore(builder.CreateExtractValue(result, 0),
                                 call->getArgOperand(0), alignment);
      call->eraseFromParent();
    }
    promoted->takeName(function);
    if (replaced)
      replaced(*function, *promoted);
    function->eraseFromParent();
  }
}

namespace {

class Diagnostics final : public llvm::DiagnosticHandler {
public:
  Diagnostics(std::vector<std::string> &messages, bool &failed)
      : messages(messages), failed(failed) {}
  bool handleDiagnostics(const llvm::DiagnosticInfo &info) override {
    std::string text;
    llvm::raw_string_ostream stream(text);
    llvm::DiagnosticPrinterRawOStream printer(stream);
    info.print(printer);
    messages.push_back(std::move(text));
    // Only procedural bodies ask for a frame bound (procedural_limits.cpp).
    failed |= info.getSeverity() == llvm::DS_Error ||
              info.getKind() == llvm::DK_StackSize;
    return true;
  }

private:
  std::vector<std::string> &messages;
  bool &failed;
};

void initializeTarget() {
  static std::once_flag once;
  static bool failed = false;
  std::call_once(once, [] {
    failed = llvm::InitializeNativeTarget() ||
             llvm::InitializeNativeTargetAsmPrinter();
  });
  if (failed)
    throw std::runtime_error("LLVM native target initialization failed");
}

llvm::CodeGenOptLevel codegenLevel(LlvmCodegenOptimization level) {
  switch (level) {
  case LlvmCodegenOptimization::None:
    return llvm::CodeGenOptLevel::None;
  case LlvmCodegenOptimization::Less:
    return llvm::CodeGenOptLevel::Less;
  case LlvmCodegenOptimization::Default:
    return llvm::CodeGenOptLevel::Default;
  case LlvmCodegenOptimization::Aggressive:
    return llvm::CodeGenOptLevel::Aggressive;
  }
  throw std::invalid_argument("invalid LLVM optimization policy");
}

llvm::OptimizationLevel pipelineLevel(LlvmCodegenOptimization level) {
  switch (level) {
  case LlvmCodegenOptimization::None:
    return llvm::OptimizationLevel::O0;
  case LlvmCodegenOptimization::Less:
    return llvm::OptimizationLevel::O1;
  case LlvmCodegenOptimization::Default:
    return llvm::OptimizationLevel::O2;
  case LlvmCodegenOptimization::Aggressive:
    return llvm::OptimizationLevel::O3;
  }
  throw std::invalid_argument("invalid LLVM optimization policy");
}

InstrumentationMode diagnosticMode(LlvmInstrumentationMode mode) {
  switch (mode) {
  case LlvmInstrumentationMode::None:
    return InstrumentationMode::None;
  case LlvmInstrumentationMode::Address:
    return InstrumentationMode::Address;
  case LlvmInstrumentationMode::UndefinedMemory:
    return InstrumentationMode::UndefinedMemory;
  case LlvmInstrumentationMode::AddressAndUndefinedMemory:
    return InstrumentationMode::AddressAndUndefinedMemory;
  case LlvmInstrumentationMode::Thread:
    return InstrumentationMode::Thread;
  }
  throw std::invalid_argument("invalid LLVM instrumentation policy");
}

} // namespace

std::unique_ptr<llvm::TargetMachine> makeMachine(const TargetInfo &target,
                                                 LlvmBackendOptions options) {
  const auto host = TargetInfo::host();
  if (target.os != host.os || target.vendor != host.vendor ||
      target.arch != host.arch || target.dataLayout != host.dataLayout ||
      !((target.os == "macos" && target.arch == "arm64") ||
        (target.os == "linux" && target.arch == "x86_64")))
    throw BackendUnsupportedError("LLVM native emission requires a supported "
                                  "macOS arm64 or Linux x86_64 host target");
  static_cast<void>(llvmInstrumentationModeName(options.instrumentation));
  if (options.instrumentation == LlvmInstrumentationMode::Thread)
    throw BackendUnsupportedError(
        "LLVM Thread instrumentation requires verified communicating runtime "
        "and native-provider instrumentation provenance");
  initializeTarget();
  // LLVM's Darwin default includes the running kernel version. An installed
  // library must be usable across OS updates, down to the first arm64 macOS.
  const llvm::Triple triple(options.distributedLibrary && target.os == "macos"
                                ? "arm64-apple-macosx11.0.0"
                                : llvm::sys::getDefaultTargetTriple());
#if LLVM_VERSION_MAJOR >= 21
  const auto &machineTriple = triple;
#else
  const auto machineTriple = triple.str();
#endif
  std::string error;
  const auto *registered =
      llvm::TargetRegistry::lookupTarget(machineTriple, error);
  if (!registered)
    throw std::runtime_error("LLVM target lookup failed: " + error);
  llvm::TargetOptions targetOptions;
  targetOptions.AllowFPOpFusion = llvm::FPOpFusion::Strict;
  // A program drops the package functions it does not use when it links. ELF
  // needs a section for each; Mach-O divides a section at its symbols.
  targetOptions.FunctionSections = targetOptions.DataSections =
      options.packageCode && options.packageCode->producer;
  // No fast-math flags or function attributes are supplied. LLVM 23 removed
  // older target-wide fast-math toggles in favor of those per-operation facts.
  std::unique_ptr<llvm::TargetMachine> machine(registered->createTargetMachine(
      machineTriple, "generic", "", targetOptions, llvm::Reloc::PIC_,
      std::nullopt, codegenLevel(options.optimization)));
  if (!machine)
    throw std::runtime_error("LLVM target machine construction failed");
  return machine;
}

std::string_view tuneCpu(const TargetInfo &target) {
  return target.os == "macos" && target.arch == "arm64" ? "apple-m1" : "";
}

void verifyTargetLayout(const TargetInfo &target,
                        const llvm::DataLayout &layout,
                        llvm::LLVMContext &context) {
  if (!target.supported() || !target.dataLayout.supported() ||
      layout.isLittleEndian() != target.dataLayout.littleEndian() ||
      layout.getPointerSizeInBits(0) != target.dataLayout.pointerWidthBits() ||
      layout.isNonIntegralAddressSpace(0))
    throw BackendUnsupportedError(
        "LLVM target data layout disagrees with the sealed GTI target");
  for (std::size_t index = 0; index < targetScalarKindCount; ++index) {
    const auto kind = static_cast<TargetScalarKind>(index);
    const auto expected = target.dataLayout.scalarLayout(kind);
    llvm::Type *storage = nullptr;
    if (kind == TargetScalarKind::Pointer)
      storage = llvm::PointerType::get(context, 0);
    else if (kind == TargetScalarKind::Float32)
      storage = llvm::Type::getFloatTy(context);
    else if (kind == TargetScalarKind::Float64)
      storage = llvm::Type::getDoubleTy(context);
    else
      storage = llvm::IntegerType::get(context, expected->sizeBytes * 8);
    if (layout.getTypeAllocSize(storage) != expected->sizeBytes ||
        layout.getABITypeAlign(storage).value() !=
            expected->abiAlignmentBytes ||
        layout.getPrefTypeAlign(storage).value() !=
            expected->preferredAlignmentBytes)
      throw BackendUnsupportedError(
          "LLVM scalar layout disagrees with GTI for " +
          std::string(targetScalarKindName(kind)));
  }
}

Session::Session(VerifiedLoweredProgram program, LlvmBackendOptions options)
    : input_(std::move(program)), mir_(&this->program().mir()),
      options_(options),
      machine_(makeMachine(this->program().target(), options)),
      module_("gti.native.v" + std::to_string(executionAbiVersion), context_) {
  initialize(this->program().target());
}

Session::Session(const ProceduralLowering &plan)
    : input_(plan), mir_(&plan.mir()), options_(),
      machine_(makeMachine(plan.host(), options_)),
      module_("gti.procedural", context_) {
  // Macros are compiled while a build or an editor waits and run for
  // milliseconds. LLVM's O0 selector on arm64 is GlobalISel, with which a large
  // macro takes about 1.6 times as long to emit. x86-64 has FastISel already.
  // Without GlobalISel, LLVM selects with FastISel at O0 by default; the second
  // line only makes that choice explicit.
  machine_->setGlobalISel(false);
  machine_->setO0WantsFastISel(true);
  initialize(plan.host());
}
void Session::initialize(const TargetInfo &target) {
  context_.setDiagnosticHandler(
      std::make_unique<Diagnostics>(diagnostics_, diagnosticError_));
  module_.setDataLayout(machine_->createDataLayout());
#if LLVM_VERSION_MAJOR >= 21
  module_.setTargetTriple(machine_->getTargetTriple());
#else
  module_.setTargetTriple(machine_->getTargetTriple().str());
#endif
  verifyTargetLayout(target, dataLayout(), context_);
  module_.addModuleFlag(llvm::Module::Error, "gti.execution.abi",
                        executionAbiVersion);
  layouts_ = std::unique_ptr<Layouts>(new Layouts(*this));
  abi_ = std::unique_ptr<Abi>(new Abi(*this, *layouts_));
  static_cast<void>(diagnosticMode(options_.instrumentation));
  if (options_.debugInfo)
    debugInfo_ = std::make_unique<DebugInfo>(*this);
}

Session::~Session() = default;
const LoweredProgram &Session::program() const {
  return std::get<VerifiedLoweredProgram>(input_).program();
}
std::string Session::instanceSuffix(MirBodyAddress address) const {
  if (procedural())
    return std::to_string(address.owner);
  const auto &ids = program().instanceIdentities();
  auto suffix = [&](const std::vector<std::string> &keys) {
    if (address.owner && address.owner <= keys.size() &&
        !keys[address.owner - 1].empty())
      return "s1_" + keys[address.owner - 1];
    return std::to_string(address.owner);
  };
  switch (address.kind) {
  case MirBodyKind::Function:
    return suffix(ids.functions);
  case MirBodyKind::Constructor:
    return suffix(ids.constructors);
  case MirBodyKind::Destructor:
    return suffix(ids.destructors);
  case MirBodyKind::Lambda:
    return suffix(ids.lambdas);
  case MirBodyKind::FieldInitializers:
  case MirBodyKind::StaticFieldInitializers:
    return suffix(ids.classes);
  case MirBodyKind::ThreadLocalInitializer:
  case MirBodyKind::HostedStartup:
  case MirBodyKind::Module:
    return std::to_string(address.owner);
  }
  throw std::logic_error("unknown private symbol kind");
}

std::string Session::privateSymbol(MirBodyAddress address) const {
  if (const auto *edit = options_.replacement) {
    const auto known = edit->base->bodies.find({address.kind, address.owner});
    if (known != edit->base->bodies.end())
      return known->second;
    return "__gti_edit_" + std::to_string(static_cast<unsigned>(address.kind)) +
           "_" + std::to_string(address.owner);
  }
  constexpr const char *privatePrefix =
#if defined(GTI_LLVM_C04_NATIVE_UNWIND)
      "__gti_c04_unwind_v";
#elif defined(GTI_LLVM_C04_MIR_EVALUATION)
      "__gti_c04_status_v";
#else
      "__gti_native_v";
#endif

  if (address.kind == MirBodyKind::Function)
    return privatePrefix + std::to_string(executionAbiVersion) + "_f" +
           instanceSuffix(address);
  return "__gti_native_v1_body_" +
         std::to_string(static_cast<unsigned>(address.kind)) + "_" +
         instanceSuffix(address);
}

bool Session::supportsNativeAtomic(const llvm::Function &function,
                                   unsigned bits,
                                   std::uint64_t alignment) const {
  if (function.getParent() != &module_ ||
      (bits != 8 && bits != 16 && bits != 32 && bits != 64) ||
      !std::has_single_bit(alignment) || alignment < bits / 8)
    return false;
  const auto *subtarget = machine_->getSubtargetImpl(function);
  const auto *lowering = subtarget ? subtarget->getTargetLowering() : nullptr;
  return lowering && bits <= lowering->getMaxAtomicSizeInBitsSupported() &&
         bits >= lowering->getMinCmpXchgSizeInBits();
}
const llvm::DataLayout &Session::dataLayout() const {
  return module_.getDataLayout();
}

void Session::verify() const {
  if (diagnosticError_)
    throw std::runtime_error("LLVM emission diagnostic: " +
                             diagnostics_.back());
  if (module_.getDataLayout() != machine_->createDataLayout())
    throw std::logic_error(
        "LLVM module changed its planned target data layout");
#if LLVM_VERSION_MAJOR >= 21
  if (module_.getTargetTriple() != machine_->getTargetTriple())
#else
  if (module_.getTargetTriple() != machine_->getTargetTriple().str())
#endif
    throw std::logic_error("LLVM module changed its planned target triple");
  // Like Clang and rustc, trust the generated IR outside validation.
  if (!procedural() && !loweredProgramSealValidation())
    return;
  std::string error;
  llvm::raw_string_ostream stream(error);
  if (llvm::verifyModule(module_, &stream))
    throw std::logic_error("invalid LLVM module: " + error);
}

void Session::requireDefinition(llvm::Function &function) {
  if (function.getParent() != &module_)
    throw std::logic_error(
        "LLVM definition obligation belongs to another module");
  if (std::find(requiredDefinitions_.begin(), requiredDefinitions_.end(),
                &function) == requiredDefinitions_.end())
    requiredDefinitions_.push_back(&function);
}

// A consumer compiles a generic instance of a package's code itself, as in
// rustc. Any other package body it defines is one the package did not
// precompile.
void Session::reportSourceCompiledPackageBodies() {
  auto &package = *options_.packageCode;
  const auto generic = [&](std::optional<LoweredClassInstanceId> owner,
                           const auto &instance) {
    const auto *type = owner ? program().findClassInstance(*owner) : nullptr;
    return !instance.typeArguments.empty() ||
           !instance.valueArguments.empty() ||
           (type &&
            (!type->typeArguments.empty() || !type->valueArguments.empty()));
  };
  for (const auto &[address, function] : bodies_) {
    if (!function || function->isDeclaration())
      continue;
    const SourceSpan *source = nullptr;
    SourceUnitId unit = 0;
    if (address.kind == MirBodyKind::Function) {
      const auto *instance = program().findFunctionInstance(address.owner);
      if (instance && !generic(instance->owner, *instance)) {
        source = &instance->source;
        unit = instance->sourceUnit;
      }
    } else if (address.kind == MirBodyKind::Constructor) {
      const auto *instance = program().findConstructorInstance(address.owner);
      if (instance && !generic(instance->owner, *instance)) {
        source = &instance->source;
        unit = instance->sourceUnit;
      }
    } else if (address.kind == MirBodyKind::Destructor) {
      const auto *instance = program().findDestructorInstance(address.owner);
      const auto *type =
          instance ? program().findClassInstance(instance->owner) : nullptr;
      if (type && type->typeArguments.empty() && type->valueArguments.empty()) {
        source = &instance->source;
        unit = instance->sourceUnit;
      }
    }
    if (source && package.partitionSources.contains(unit))
      package.sourceCompiled.push_back(
          std::filesystem::path(source->source).filename().string() + ":" +
          std::to_string(source->line));
  }
  std::ranges::sort(package.sourceCompiled);
}

void Session::requireSourceDefinition(HirFunctionInstanceId id,
                                      llvm::Function &function) {
  const auto *source = program().mir().findFunctionInstance(id);
  if (!source || source->definitionKind != MirDefinitionKind::Source)
    throw std::logic_error("LLVM source definition lost its sealed identity");
  requireDefinition(function);
  for (const auto &[previous, output] : sourceDefinitions_) {
    if (previous == id || output == &function) {
      if (previous != id || output != &function)
        throw std::logic_error("LLVM source definition identity is ambiguous");
      return;
    }
  }
  sourceDefinitions_.emplace_back(id, &function);
}

// Followed by the hash of the text.
static const std::string sharedText = "gti.text.";

llvm::GlobalVariable *Session::textLiteral(std::string_view text) {
  const std::string key(text);
  if (const auto found = textLiterals_.find(key); found != textLiterals_.end())
    return found->second;
  auto *data = llvm::ConstantDataArray::getString(context_, text, true);
  const auto name = options_.codegen.incremental || options_.replacement
                        ? sharedText + llvm::toHex(llvm::SHA256::hash(
                                           llvm::arrayRefFromStringRef(text)))
                        : std::string("gti.text");
  auto *storage =
      new llvm::GlobalVariable(module_, data->getType(), true,
                               llvm::GlobalValue::PrivateLinkage, data, name);
  // The address of a text literal is not source-observable beyond this shared
  // identity, so later constant merging may fold it with an equal constant.
  storage->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  textLiterals_.emplace(key, storage);
  return storage;
}

bool Session::hasSourceDefinition(HirFunctionInstanceId id,
                                  const llvm::Function &function) const {
  return std::any_of(sourceDefinitions_.begin(), sourceDefinitions_.end(),
                     [&](const auto &registered) {
                       return registered.first == id &&
                              registered.second == &function;
                     });
}

void reuseCheckedArithmeticResults(llvm::Module &module) {
  // Keeping the separate NSW/NUW result through LLVM's normal optimization
  // pipeline exposes induction/range facts. At instruction selection, however,
  // it can duplicate a live detector (e.g. CMN + ADD instead of ADDS). Reuse
  // the already computed wrapping lane only here, after those facts were
  // consumed. Replacing a poison result with a defined value is a valid
  // refinement; the original non-poisoning detector and all its uses remain
  // unchanged.
  using Operands = std::pair<llvm::Value *, llvm::Value *>;
  using Checks =
      llvm::DenseMap<Operands, llvm::SmallVector<llvm::IntrinsicInst *, 2>>;
  const auto family = [](unsigned opcode) -> std::optional<unsigned> {
    switch (opcode) {
    case llvm::Instruction::Add:
      return 0;
    case llvm::Instruction::Sub:
      return 1;
    case llvm::Instruction::Mul:
      return 2;
    default:
      return std::nullopt;
    }
  };
  const auto operands = [](unsigned group, llvm::Value *left,
                           llvm::Value *right) {
    if (group != 1 && std::less<llvm::Value *>{}(right, left))
      std::swap(left, right);
    return Operands{left, right};
  };
  for (auto &function : module) {
    std::array<Checks, 3> checks;
    llvm::SmallVector<llvm::BinaryOperator *, 16> results;
    llvm::DenseMap<llvm::Value *, llvm::SmallVector<llvm::ICmpInst *, 2>>
        comparisons;
    for (auto &block : function)
      for (auto &instruction : block) {
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
            binary && family(binary->getOpcode()) &&
            (binary->hasNoSignedWrap() || binary->hasNoUnsignedWrap()))
          results.push_back(binary);
        if (auto *comparison = llvm::dyn_cast<llvm::ICmpInst>(&instruction)) {
          llvm::Value *tested = comparison->getOperand(0);
          if (llvm::isa<llvm::ConstantInt>(tested))
            tested = comparison->getOperand(1);
          comparisons[tested].push_back(comparison);
          if (auto *bias = llvm::dyn_cast<llvm::BinaryOperator>(tested);
              bias && bias->getOpcode() == llvm::Instruction::Add &&
              !bias->hasNoSignedWrap() && !bias->hasNoUnsignedWrap()) {
            if (llvm::isa<llvm::ConstantInt>(bias->getOperand(1)))
              comparisons[bias->getOperand(0)].push_back(comparison);
            else if (llvm::isa<llvm::ConstantInt>(bias->getOperand(0)))
              comparisons[bias->getOperand(1)].push_back(comparison);
          }
        }
        auto *check = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
        if (!check)
          continue;
        unsigned group;
        switch (check->getIntrinsicID()) {
        case llvm::Intrinsic::sadd_with_overflow:
        case llvm::Intrinsic::uadd_with_overflow:
          group = 0;
          break;
        case llvm::Intrinsic::ssub_with_overflow:
        case llvm::Intrinsic::usub_with_overflow:
          group = 1;
          break;
        case llvm::Intrinsic::smul_with_overflow:
        case llvm::Intrinsic::umul_with_overflow:
          group = 2;
          break;
        default:
          continue;
        }
        checks[group][operands(group, check->getArgOperand(0),
                               check->getArgOperand(1))]
            .push_back(check);
      }
    if (results.empty())
      continue;
    const llvm::DominatorTree dominators(function);
    llvm::DenseMap<llvm::IntrinsicInst *, llvm::Value *> lanes;
    // Range checks may replace a constant overflow intrinsic during
    // InstCombine. Reconstruct only an exactly equivalent full-domain
    // predicate; a merely sufficient range, speculative fact, or flagged bias
    // is not enough. Index by tested SSA value to avoid comparing every
    // arithmetic instruction with every condition in large functions. Recheck
    // current operands below because earlier result replacements can invalidate
    // cached keys.
    struct Recovery {
      llvm::IntrinsicInst *check = nullptr;
      llvm::ICmpInst *comparison = nullptr;
      llvm::Value *left = nullptr, *right = nullptr;
      unsigned group = 0;
      bool isSigned = false, meansSuccess = false;
    };
    // Existing detector lanes are reused wherever dominance permits. Creating
    // a detector is more restrictive: do not move arithmetic out of a rare
    // conditional region or into a frequently executed loop condition. Admit
    // only the same straight-line block, or the immediate success edge of the
    // equivalent comparison. A merged result must be guarded on that very
    // incoming edge. This is a structural frequency bound, not a target-cost
    // claim for every constant; target-specific profitability still needs
    // representative optimized measurements.
    const auto nearbyExecution = [](llvm::ICmpInst *comparison,
                                    llvm::Instruction *point,
                                    llvm::BinaryOperator *result,
                                    bool meansSuccess) {
      auto *checkedBlock = comparison->getParent();
      auto *resultBlock = result->getParent();
      const bool mergedEdge = point != result;
      if (!mergedEdge && checkedBlock == resultBlock)
        return true;
#if LLVM_VERSION_MAJOR >= 23
      const auto *branch =
          llvm::dyn_cast<llvm::CondBrInst>(checkedBlock->getTerminator());
      if (!branch)
        return false;
#else
      const auto *branch =
          llvm::dyn_cast<llvm::BranchInst>(checkedBlock->getTerminator());
      if (!branch || !branch->isConditional())
        return false;
#endif
      if (branch->getCondition() != comparison ||
          branch->getSuccessor(meansSuccess ? 0 : 1) != resultBlock ||
          branch->getSuccessor(meansSuccess ? 1 : 0) == resultBlock)
        return false;
      return mergedEdge ? point == checkedBlock->getTerminator()
                        : resultBlock->getSinglePredecessor() == checkedBlock;
    };
    const auto findRecovery =
        [&](unsigned group, llvm::Value *left, llvm::Value *right,
            llvm::Instruction *point,
            llvm::BinaryOperator *result) -> std::optional<Recovery> {
      const auto key = operands(group, left, right);
      const auto candidates = checks[group].find(key);
      if (candidates != checks[group].end())
        for (auto *check : candidates->second)
          if (operands(group, check->getArgOperand(0),
                       check->getArgOperand(1)) == key &&
              dominators.dominates(check, point))
            return Recovery{check};
      auto *constant = llvm::dyn_cast<llvm::ConstantInt>(right);
      if (!constant && group != 1) {
        constant = llvm::dyn_cast<llvm::ConstantInt>(left);
        if (constant)
          std::swap(left, right);
      }
      if (!constant || !left->getType()->isIntegerTy())
        return std::nullopt;
      const auto rangeCandidates = comparisons.find(left);
      if (rangeCandidates == comparisons.end())
        return std::nullopt;
      for (auto *comparison : rangeCandidates->second) {
        if (!dominators.dominates(comparison, point))
          continue;
        auto *bound =
            llvm::dyn_cast<llvm::ConstantInt>(comparison->getOperand(1));
        auto *tested = comparison->getOperand(0);
        auto predicate = comparison->getPredicate();
        if (!bound) {
          bound = llvm::dyn_cast<llvm::ConstantInt>(comparison->getOperand(0));
          tested = comparison->getOperand(1);
          predicate = llvm::CmpInst::getSwappedPredicate(predicate);
        }
        if (!bound || tested->getType() != left->getType())
          continue;
        auto region = llvm::ConstantRange::makeExactICmpRegion(
            predicate, bound->getValue());
        bool compoundPredicate = false;
        if (tested != left) {
          auto *bias = llvm::dyn_cast<llvm::BinaryOperator>(tested);
          if (!bias || bias->getOpcode() != llvm::Instruction::Add ||
              bias->hasNoSignedWrap() || bias->hasNoUnsignedWrap())
            continue;
          llvm::Value *base = bias->getOperand(0);
          auto *offset = llvm::dyn_cast<llvm::ConstantInt>(bias->getOperand(1));
          if (!offset) {
            offset = llvm::dyn_cast<llvm::ConstantInt>(bias->getOperand(0));
            base = bias->getOperand(1);
          }
          if (!offset || base != left)
            continue;
          region = region.subtract(offset->getValue());
          compoundPredicate = !offset->isZero();
        }
        // A bare comparison plus direct arithmetic is already a cheap target
        // idiom. Fusing it can worsen recurrence/branch scheduling despite
        // reducing instruction count (observed on AArch64 conditional counts).
        // Bound reconstruction to compound biased predicates, or to enabling
        // complete incoming-edge reuse of a merged result. Do not impose this
        // profitability boundary on reuse of an already existing intrinsic.
        if (point == result && !compoundPredicate)
          continue;
        for (bool isSigned : {true, false}) {
          if (isSigned ? !result->hasNoSignedWrap()
                       : !result->hasNoUnsignedWrap())
            continue;
          const auto valid = llvm::ConstantRange::makeExactNoWrapRegion(
              static_cast<llvm::Instruction::BinaryOps>(result->getOpcode()),
              constant->getValue(),
              isSigned ? llvm::OverflowingBinaryOperator::NoSignedWrap
                       : llvm::OverflowingBinaryOperator::NoUnsignedWrap);
          if (valid.isFullSet() || valid.isEmptySet())
            continue;
          const bool meansSuccess = region == valid;
          if (!meansSuccess && region != valid.inverse())
            continue;
          if (!nearbyExecution(comparison, point, result, meansSuccess))
            continue;
          return Recovery{nullptr, comparison, left,        right,
                          group,   isSigned,   meansSuccess};
        }
      }
      return std::nullopt;
    };
    const auto materialize = [&](const Recovery &recovery) {
      if (recovery.check)
        return recovery.check;
      const llvm::Intrinsic::ID ids[3][2] = {
          {llvm::Intrinsic::uadd_with_overflow,
           llvm::Intrinsic::sadd_with_overflow},
          {llvm::Intrinsic::usub_with_overflow,
           llvm::Intrinsic::ssub_with_overflow},
          {llvm::Intrinsic::umul_with_overflow,
           llvm::Intrinsic::smul_with_overflow}};
      llvm::IRBuilder<> builder(recovery.comparison);
      builder.SetCurrentDebugLocation(recovery.comparison->getDebugLoc());
      auto *check = llvm::cast<llvm::IntrinsicInst>(
          builder.CreateBinaryIntrinsic(ids[recovery.group][recovery.isSigned],
                                        recovery.left, recovery.right));
      auto *overflow = builder.CreateExtractValue(check, 1, "checked.overflow");
      recovery.comparison->replaceAllUsesWith(
          recovery.meansSuccess ? builder.CreateNot(overflow) : overflow);
      checks[recovery.group]
            [operands(recovery.group, recovery.left, recovery.right)]
                .push_back(check);
      return check;
    };
    const auto laneFor = [&](llvm::IntrinsicInst *check) {
      auto *&lane = lanes[check];
      if (!lane) {
        llvm::IRBuilder<> builder(check->getParent(),
                                  std::next(check->getIterator()));
        builder.SetCurrentDebugLocation(check->getDebugLoc());
        lane = builder.CreateExtractValue(check, 0, "checked.result");
      }
      return lane;
    };
    // Visit later consumers first to retain keys in ordinary arithmetic chains.
    for (auto iterator = results.rbegin(); iterator != results.rend();
         ++iterator) {
      auto *result = *iterator;
      const auto group = *family(result->getOpcode());
      if (auto recovery = findRecovery(group, result->getOperand(0),
                                       result->getOperand(1), result, result)) {
        result->replaceAllUsesWith(laneFor(materialize(*recovery)));
        result->eraseFromParent();
        continue;
      }
      // SimplifyCFG may sink equivalent checked arithmetic into a merge block.
      // Recover an edge-wise result only when every incoming edge already has
      // an identical dominating detector or exactly equivalent range guard.
      // The CFG and all source failure outcomes remain unchanged.
      auto *leftPhi = llvm::dyn_cast<llvm::PHINode>(result->getOperand(0));
      auto *rightPhi = llvm::dyn_cast<llvm::PHINode>(result->getOperand(1));
      auto *block = result->getParent();
      if ((!leftPhi || leftPhi->getParent() != block) &&
          (!rightPhi || rightPhi->getParent() != block))
        continue;
      llvm::SmallVector<std::pair<llvm::BasicBlock *, Recovery>, 4> incoming;
      bool complete = true;
      for (auto *predecessor : llvm::predecessors(block)) {
        const auto onEdge = [&](llvm::Value *value) {
          auto *phi = llvm::dyn_cast<llvm::PHINode>(value);
          return phi && phi->getParent() == block
                     ? phi->getIncomingValueForBlock(predecessor)
                     : value;
        };
        auto recovery = findRecovery(group, onEdge(result->getOperand(0)),
                                     onEdge(result->getOperand(1)),
                                     predecessor->getTerminator(), result);
        if (!recovery) {
          complete = false;
          break;
        }
        incoming.emplace_back(predecessor, *recovery);
      }
      if (!complete || incoming.empty())
        continue;
      // Materialize only after every edge has a valid plan. An incomplete
      // merge must not introduce checks or rewrite any existing guard.
      auto *merged = llvm::PHINode::Create(result->getType(), incoming.size(),
                                           "checked.merge", block->begin());
      for (const auto &[predecessor, recovery] : incoming)
        merged->addIncoming(laneFor(materialize(recovery)), predecessor);
      result->replaceAllUsesWith(merged);
      result->eraseFromParent();
    }
  }
}

std::string emitMachineObject(llvm::Module &module,
                              llvm::TargetMachine &machine) {
  llvm::SmallVector<char, 0> bytes;
  llvm::raw_svector_ostream stream(bytes);
  llvm::legacy::PassManager passes;
  if (machine.addPassesToEmitFile(passes, stream, nullptr,
                                  llvm::CodeGenFileType::ObjectFile))
    throw std::runtime_error("LLVM target cannot emit object files");
  passes.run(module);
  return {bytes.begin(), bytes.end()};
}
void consumeCodegenUnitDefinitions(const llvm::Module &unit,
                                   CodegenDefinitionInventory &remaining) {
  for (const auto &value : unit.global_values()) {
    if (value.isDeclaration())
      continue;
    const auto expected = remaining.find(value.getName());
    if (expected == remaining.end() || expected->second != value.getLinkage())
      throw std::logic_error("LLVM partition changed definition '" +
                             value.getName().str() + "'");
    remaining.erase(expected);
  }
}

void requireCompleteCodegenDefinitions(
    const CodegenDefinitionInventory &remaining) {
  if (!remaining.empty())
    throw std::logic_error("LLVM partition lost one or more definitions");
}

static bool fullyOptimizes(const LlvmBackendOptions &options) {
  return options.optimization == LlvmCodegenOptimization::Default ||
         options.optimization == LlvmCodegenOptimization::Aggressive;
}

// The LLVM pipeline normally runs before splitting. An incremental build can
// defer it to dirty units: at O0 when there are no mandatory cross-unit
// inlines, and otherwise where each unit has the code it may inline.
// Inspect the module once, before SplitModule changes linkage.
static bool canOptimizeIncrementalUnits(const llvm::Module &module,
                                        const LlvmBackendOptions &options) {
  const bool unoptimized =
      options.optimization == LlvmCodegenOptimization::None;
  return options.codegen.incremental && options.codegen.units > 1 &&
         (unoptimized || fullyOptimizes(options)) && !options.debugInfo &&
         !options.textualIr &&
         options.instrumentation == LlvmInstrumentationMode::None &&
         module.getModuleInlineAsm().empty() && module.alias_empty() &&
         module.ifunc_empty() &&
         llvm::none_of(module.global_values(),
                       [](const llvm::GlobalValue &v) {
                         return v.hasComdat() || v.hasAppendingLinkage() ||
                                v.hasAvailableExternallyLinkage() ||
                                v.hasPartition();
                       }) &&
         llvm::none_of(module, [&](const llvm::Function &function) {
           return (unoptimized &&
                   function.hasFnAttribute(llvm::Attribute::AlwaysInline)) ||
                  llvm::any_of(function, [&](const llvm::BasicBlock &block) {
                    return block.hasAddressTaken() ||
                           llvm::any_of(
                               block,
                               [&](const llvm::Instruction &instruction) {
                                 const auto *call =
                                     llvm::dyn_cast<llvm::CallBase>(
                                         &instruction);
                                 return call &&
                                        (call->isInlineAsm() ||
                                         (unoptimized &&
                                          call->hasFnAttr(
                                              llvm::Attribute::AlwaysInline)));
                               });
                  });
         });
}

static void optimizeIncrementalUnit(llvm::Module &unit,
                                    llvm::TargetMachine &machine) {
  llvm::LoopAnalysisManager loops;
  llvm::FunctionAnalysisManager functions;
  llvm::CGSCCAnalysisManager cgscc;
  llvm::ModuleAnalysisManager modules;
  llvm::PassBuilder builder(&machine);
  builder.registerModuleAnalyses(modules);
  builder.registerCGSCCAnalyses(cgscc);
  builder.registerFunctionAnalyses(functions);
  builder.registerLoopAnalyses(loops);
  builder.crossRegisterProxies(loops, functions, cgscc, modules);
  auto pipeline = builder.buildO0DefaultPipeline(llvm::OptimizationLevel::O0);
  pipeline.run(unit, modules);
  reuseCheckedArithmeticResults(unit);
  if (loweredProgramSealValidation()) {
    std::string error;
    llvm::raw_string_ostream stream(error);
    if (llvm::verifyModule(unit, &stream))
      throw std::logic_error("invalid optimized incremental unit: " + error);
  }
}

struct ModuleAnalyses {
  llvm::PassInstrumentationCallbacks passCallbacks;
  std::optional<llvm::TimeProfilingPassesHandler> passTiming;
  llvm::LoopAnalysisManager loops;
  llvm::FunctionAnalysisManager functions;
  llvm::CGSCCAnalysisManager cgscc;
  llvm::ModuleAnalysisManager modules;
};

// The LLVM pipeline of a whole program, or of one unit of it.
static void optimizeModule(llvm::Module &module, llvm::TargetMachine &machine,
                           const LlvmBackendOptions &options,
                           ModuleAnalyses &analyses,
                           llvm::function_ref<void()> simplified = {}) {
  auto &[passCallbacks, passTiming, loops, functions, cgscc, modules] =
      analyses;
  const auto level = pipelineLevel(options.optimization);
  llvm::PipelineTuningOptions tuning;
  // LLVM's library defaults enable the loop vectorizer but leave SLP off.
  // Independent adjacent scalar operations need the latter even without a
  // loop. Keep its ordinary target cost model and all checked/strict semantics.
  tuning.SLPVectorization = level == llvm::OptimizationLevel::O2 ||
                            level == llvm::OptimizationLevel::O3;
  if (options.optimization == LlvmCodegenOptimization::Aggressive)
    tuning.InlinerThreshold = 400;
  if (llvm::timeTraceProfilerEnabled()) {
    passTiming.emplace();
    passTiming->registerCallbacks(passCallbacks);
  }
  // Marks functions that the rounds after the first leave alone.
  static constexpr llvm::StringLiteral finished = "gti-optimized";
  // Functions imported from other units can be inlined in every round.
  const auto moreRounds = std::make_shared<bool>(fullyOptimizes(options));
  passCallbacks.registerShouldRunOptionalPassCallback(
      [moreRounds](llvm::StringRef pass, llvm::Any ir) {
        if (*moreRounds && pass == "EliminateAvailableExternallyPass")
          return false;
        // The unit that defines an imported function has simplified it.
        const auto skipped = [](const llvm::Function &function) {
          return function.hasAvailableExternallyLinkage() ||
                 function.hasFnAttribute(finished);
        };
        if (const auto *function = llvm::any_cast<const llvm::Function *>(&ir))
          return !skipped(**function);
        if (const auto *component =
                llvm::any_cast<const llvm::LazyCallGraph::SCC *>(&ir))
          return !llvm::all_of(**component, [&](const auto &node) {
            return skipped(node.getFunction());
          });
        return true;
      });
  llvm::PassBuilder builder(&machine, tuning, std::nullopt, &passCallbacks);
  registerPrivateAtomicPass(builder);
  registerCheckedOffsetPass(builder);
  registerCheckedReductionPass(builder);
  registerCheckedRangePass(builder);
  registerFloatIntegerRangePass(builder);
  registerCheckedInvariantAddPass(builder);
  struct Simplified : llvm::PassInfoMixin<Simplified> {
    llvm::function_ref<void()> report;
    explicit Simplified(llvm::function_ref<void()> report) : report(report) {}
    llvm::PreservedAnalyses run(llvm::Module &, llvm::ModuleAnalysisManager &) {
      report();
      return llvm::PreservedAnalyses::none();
    }
  };
  if (simplified)
    builder.registerOptimizerEarlyEPCallback(
        [&](llvm::ModulePassManager &passes, llvm::OptimizationLevel,
            llvm::ThinOrFullLTOPhase) {
          if (const auto report = std::exchange(simplified, {})) {
            passes.addPass(Simplified(report));
            passes.addPass(llvm::GlobalDCEPass());
          }
        });
  builder.registerModuleAnalyses(modules);
  builder.registerCGSCCAnalyses(cgscc);
  builder.registerFunctionAnalyses(functions);
  builder.registerLoopAnalyses(loops);
  builder.crossRegisterProxies(loops, functions, cgscc, modules);
  {
    const PhaseTimeScope timing("llvm-optimize");
    auto pipeline = level == llvm::OptimizationLevel::O0
                        ? builder.buildO0DefaultPipeline(level)
                        : builder.buildPerModuleDefaultPipeline(level);
    pipeline.run(module, modules);
    if (level == llvm::OptimizationLevel::O2 ||
        level == llvm::OptimizationLevel::O3) {
      const bool specialized = [&] {
        const PhaseTimeScope timing("llvm-module-transforms",
                                    "bounded recursion");
        return specializeBoundedRecursion(module);
      }();
      if (specialized)
        modules.invalidate(module, llvm::PreservedAnalyses::none());
      // Inlining exposes complete checked-failure/cleanup regions only after
      // the ordinary pipeline has simplified their ownership state. Outline
      // LLVM's profitable cold regions, then give the now-smaller hot helpers
      // one ordinary simplification/optimization round. No failure edge is
      // erased or assigned invented likelihood, and there is no retry loop.
      // A function that is too large to inline, and has no loop, gains nothing.
      std::vector<llvm::Function *> inlinable;
      for (auto &function : module) {
        constexpr unsigned large = 500;
        if (function.isDeclaration() ||
            function.getInstructionCount() < large ||
            !functions.getResult<llvm::LoopAnalysis>(function).empty())
          continue;
        function.addFnAttr(finished);
        if (!function.hasFnAttribute(llvm::Attribute::NoInline)) {
          function.addFnAttr(llvm::Attribute::NoInline);
          inlinable.push_back(&function);
        }
      }
      const auto outlined = llvm::HotColdSplittingPass().run(module, modules);
      for (auto *function : inlinable)
        function->removeFnAttr(llvm::Attribute::NoInline);
      modules.invalidate(module, outlined);
      const auto optimizeExposed = [&] {
        auto exposed = builder.buildModuleSimplificationPipeline(
            level, llvm::ThinOrFullLTOPhase::None);
        exposed.addPass(builder.buildModuleOptimizationPipeline(
            level, llvm::ThinOrFullLTOPhase::None));
        exposed.run(module, modules);
      };
      if (specialized || !outlined.areAllPreserved())
        optimizeExposed();
      // The smaller helpers above can now inline and create pointer PHIs that
      // did not exist after the first pipeline. Prove those late loop
      // invariants before one final ordinary cleanup round; do not retry to a
      // fixed point.
      const bool folded = [&] {
        const PhaseTimeScope timing("llvm-module-transforms",
                                    "pointer loops and checked floors");
        const bool floors = simplifyCheckedFloors(module);
        return foldInductivePointerLoops(module) || floors;
      }();
      if (folded) {
        modules.invalidate(module, llvm::PreservedAnalyses::none());
        optimizeExposed();
      }
      *moreRounds = false;
      for (auto &function : module)
        function.removeFnAttr(finished);
      modules.invalidate(module, llvm::EliminateAvailableExternallyPass().run(
                                     module, modules));
      modules.invalidate(module, llvm::GlobalDCEPass().run(module, modules));
    }
  }
}

// Unit zero holds data and unit one holds application definitions. With
// room for at least two package buckets, isolate generated functions and
// dependency support code too. They otherwise dominate a small app edit.
static unsigned firstPackageUnit(unsigned count) {
  // With room for dedicated dependency units, divide the space after data,
  // application code and helpers between support code and the package.
  if (count < 6)
    return 2;
  return 3 + (count - 3) / 2;
}

void prunePartitionDeclarations(llvm::Module &unit) {
  llvm::SmallVector<llvm::GlobalValue *, 64> unused;
  for (auto &value : unit.global_values()) {
    if (!value.isDeclaration() || !value.use_empty() ||
        value.isUsedByMetadata())
      continue;
    if (auto *object = llvm::dyn_cast<llvm::GlobalObject>(&value);
        object && object->hasMetadata())
      continue;
    unused.push_back(&value);
  }
  for (auto *value : unused)
    value->eraseFromParent();
}

// Receipt creation is confined to the owning lowering factories. Ordinary
// codegen has no tracker allocation, hashing, or new validation failure.
void Session::observeFailureChannelAllocation(llvm::AllocaInst &allocation,
                                              llvm::Function &owner) {
  if (!options_.materialization)
    return;
  const auto *count =
      llvm::dyn_cast<llvm::ConstantInt>(allocation.getArraySize());
  if (allocation.getFunction() != &owner ||
      allocation.getAllocatedType() != abi().failureChannel() || !count ||
      !count->isOne())
    return;
  if (!generatedAbi_)
    generatedAbi_.emplace();
  generatedAbi_->channel(allocation, owner);
}
void Session::observeFailureAbiArgument(llvm::Function &function,
                                        const FunctionAbi &plan,
                                        std::size_t index) {
  if (!options_.materialization || function.getFunctionType() != plan.type ||
      !plan.nativeMemory.empty() || index >= plan.parameters.size() ||
      index >= function.arg_size())
    return;
  const auto role = plan.parameters[index].channel;
  if (role != AbiChannel::FailureDestination &&
      role != AbiChannel::CallerArtifact)
    return;
  if (!generatedAbi_)
    generatedAbi_.emplace();
  if (role == AbiChannel::FailureDestination)
    generatedAbi_->channel(*function.getArg(index), function);
  else
    generatedAbi_->artifact(*function.getArg(index), &function);
}
void Session::observeFailureArtifact(llvm::GlobalVariable &artifact) {
  if (!options_.materialization || artifact.getParent() != &module_ ||
      !artifact.isConstant() ||
      artifact.getValueType() != abi().failureArtifact() ||
      !artifact.hasInitializer())
    return;
  if (!generatedAbi_)
    generatedAbi_.emplace();
  generatedAbi_->artifact(artifact);
}
void Session::observeFailureOriginator(llvm::Function &function) {
  if (!options_.materialization)
    return;
  if (!generatedAbi_)
    generatedAbi_.emplace();
  generatedAbi_->originator(function);
}
void Session::observeFailureOriginatorCall(llvm::CallInst &call) {
  if (options_.materialization && generatedAbi_)
    generatedAbi_->invocation(call);
}

namespace {
using MaterializationOwnerHandles =
    std::vector<std::pair<MirBodyAddress, llvm::WeakVH>>;
using MaterializationOwnerIndex =
    llvm::DenseMap<const llvm::Value *, std::optional<MirBodyAddress>>;
using MaterializedOwner =
    llvm::function_ref<std::optional<MirBodyAddress>(const llvm::Function &)>;
using GeneratedOwner =
    llvm::function_ref<std::optional<LlvmGeneratedAbiOperation>(
        const llvm::Function &)>;

MaterializationOwnerIndex
indexMaterializationOwners(const MaterializationOwnerHandles &handles) {
  MaterializationOwnerIndex owners;
  owners.reserve(handles.size());
  for (const auto &[address, handle] : handles) {
    const llvm::Value *value = handle;
    if (!value)
      continue;
    const auto [found, inserted] = owners.try_emplace(value, address);
    if (!inserted)
      found->second.reset();
  }
  return owners;
}

std::optional<MirBodyAddress>
materializationOwner(const MaterializationOwnerIndex &owners,
                     const llvm::Function &function) {
  const auto found = owners.find(&function);
  return found == owners.end() ? std::nullopt : found->second;
}

LlvmMaterialization
observeMaterialization(const llvm::Module &module,
                       const MaterializationOwnerHandles &handles,
                       const GeneratedAbiTracker::Handles &generated = {}) {
  const auto owners = indexMaterializationOwners(handles);
  llvm::DenseMap<const llvm::Value *, std::optional<LlvmGeneratedAbiOperation>>
      generatedOwners;
  for (const auto &[operation, handle] : generated) {
    const llvm::Value *value = handle;
    if (!value)
      continue;
    const auto [at, inserted] = generatedOwners.try_emplace(value, operation);
    if (!inserted)
      at->second.reset();
  }
  LlvmMaterialization result;
  for (const auto &function : module)
    if (!function.isDeclarationForLinker())
      result.definitions.push_back({function.getName().str(),
                                    materializationOwner(owners, function), 0,
                                    generatedOwners.lookup(&function)});
  for (const auto &alias : module.aliases())
    result.definitions.push_back({alias.getName().str(), std::nullopt});
  for (const auto &indirect : module.ifuncs())
    result.definitions.push_back({indirect.getName().str(), std::nullopt});
  if (!module.getModuleInlineAsm().empty())
    result.definitions.push_back({"<module assembly>", std::nullopt});
  std::ranges::sort(result.definitions, {},
                    &LlvmMaterializedDefinition::symbol);
  return result;
}

std::string materializationDigest(llvm::StringRef bitcode) {
  return llvm::toHex(llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
                         reinterpret_cast<const std::uint8_t *>(bitcode.data()),
                         bitcode.size())),
                     true);
}

// Invocation-local provenance, never reconstructed from object-cache hits.
// The coordinator snapshots names and exact owners together with these bytes.
// Worker-local weak handles are seeded before local renaming or optimization.
struct MaterializationManifest {
  std::string bitcodeIdentity;
  llvm::StringMap<std::optional<MirBodyAddress>> owners;
  llvm::StringMap<std::optional<LlvmGeneratedAbiOperation>> generated;
};
MaterializationManifest materializationManifest(const llvm::Module &module,
                                                llvm::StringRef bitcode,
                                                MaterializedOwner owner,
                                                GeneratedOwner generatedOwner) {
  MaterializationManifest result;
  result.bitcodeIdentity = materializationDigest(bitcode);
  for (const auto &function : module)
    if (!function.isDeclarationForLinker()) {
      const auto [found, inserted] = result.owners.try_emplace(
          function.getName(), owner ? owner(function) : std::nullopt);
      if (!inserted)
        found->second.reset();
      const auto [generated, unique] = result.generated.try_emplace(
          function.getName(),
          generatedOwner ? generatedOwner(function) : std::nullopt);
      if (!unique)
        generated->second.reset();
    }
  return result;
}
struct BoundMaterializationOwners {
  MaterializationOwnerHandles source;
  GeneratedAbiTracker::Handles generated;
};
std::optional<BoundMaterializationOwners>
bindMaterializationManifest(llvm::Module &module, std::string_view digest,
                            const MaterializationManifest &manifest) {
  if (manifest.bitcodeIdentity.empty() || manifest.bitcodeIdentity != digest)
    return std::nullopt;
  BoundMaterializationOwners result;
  for (auto &function : module)
    if (!function.isDeclarationForLinker()) {
      const auto found = manifest.owners.find(function.getName());
      if (found != manifest.owners.end() && found->second)
        result.source.emplace_back(*found->second, &function);
      const auto generated = manifest.generated.find(function.getName());
      if (generated != manifest.generated.end() && generated->second)
        result.generated.emplace_back(*generated->second, &function);
    }
  return result;
}

struct CodegenUnit {
  llvm::SmallVector<char, 0> bitcode;
  std::string object;
  std::exception_ptr failure;
  std::vector<std::string> diagnostics;
  bool diagnosticError = false;
  bool packageDefinitions = false;
  bool cacheHit = false;
  MaterializationManifest ownerManifest;
  LlvmMaterialization materialization;
};

void mergeMaterialization(
    std::vector<CodegenUnit> &units, const BackendArtifact &artifact,
    LlvmMaterialization *destination,
    std::span<const LlvmNativeRequirementKind> nativeRequirements) {
  if (!destination)
    return;
  LlvmMaterialization merged;
  merged.complete = units.size() == artifact.objects.size();
  for (const auto &object : artifact.objects)
    merged.objectDigests.push_back(materializationDigest(object));
  // Only the coordinator writes the outer sink, after every worker joined.
  for (std::size_t index = 0; index < units.size(); ++index) {
    auto &unit = units[index];
    for (const auto requirement : nativeRequirements)
      merged.pendingNativeRequirements.push_back({requirement, index});
    merged.complete &= unit.materialization.complete && !unit.cacheHit;
    for (auto &definition : unit.materialization.definitions) {
      definition.objectIndex = index;
      merged.definitions.push_back(std::move(definition));
    }
  }
  *destination = std::move(merged);
}
} // namespace

// Compile each unit on a bounded set of workers, then report in unit order.
static BackendArtifact
emitUnits(std::vector<CodegenUnit> &units, const LlvmBackendOptions &options,
          llvm::function_ref<void(unsigned)> emit,
          llvm::function_ref<std::size_t(unsigned)> size) {
  const auto unitCount = static_cast<unsigned>(units.size());
  // Start the largest first, so that no worker is left with it at the end.
  std::vector<unsigned> order(unitCount);
  std::iota(order.begin(), order.end(), 0u);
  std::ranges::stable_sort(order, std::ranges::greater{}, size);
  const unsigned workers = std::min(
      unitCount, options.codegen.threads != 0
                     ? options.codegen.threads
                     : std::max(1u, llvm::thread::hardware_concurrency()));
  if (workers == 1) {
    for (const auto i : order)
      emit(i);
  } else {
    std::atomic<unsigned> next{0};
    const bool tracing = llvm::timeTraceProfilerEnabled();
    std::vector<llvm::thread> threads;
    threads.reserve(workers);
    const auto join = [&] {
      for (auto &thread : threads)
        thread.join();
    };
    try {
      for (unsigned worker = 0; worker < workers; ++worker) {
        threads.emplace_back(std::optional<unsigned>{8U * 1024 * 1024}, [&] {
          if (tracing)
            llvm::timeTraceProfilerInitialize(0, "gti-codegen");
          for (;;) {
            const unsigned i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= unitCount)
              break;
            emit(order[i]);
          }
          if (tracing)
            llvm::timeTraceProfilerFinishThread();
        });
      }
    } catch (...) {
      join();
      throw;
    }
    join();
  }

  BackendArtifact artifact{.kind = BackendArtifactKind::Object,
                           .extension = ".o"};
  artifact.objects.reserve(unitCount);
  std::string errors;
  for (unsigned i = 0; i < unitCount; ++i) {
    auto &unit = units[i];
    if (unit.failure || unit.diagnosticError) {
      errors += "LLVM object unit " + std::to_string(i) + ":";
      for (const auto &diagnostic : unit.diagnostics)
        errors += "\n" + diagnostic;
      if (unit.failure) {
        try {
          std::rethrow_exception(unit.failure);
        } catch (const std::exception &error) {
          errors += "\n" + std::string(error.what());
        }
      }
      errors += "\n";
    }
    if (unit.packageDefinitions) {
      ++options.packageCode->objectUnits;
      if (unit.cacheHit)
        ++options.packageCode->reusedObjectUnits;
    }
    artifact.objects.push_back(std::move(unit.object));
  }
  if (!errors.empty())
    throw std::runtime_error(errors);
  return artifact;
}

// Whatever a body uses that has no name in other objects goes with it.
BackendArtifact emitReplacedBodies(llvm::Module &module,
                                   const TargetInfo &target,
                                   const LlvmBackendOptions &options,
                                   std::span<llvm::GlobalValue *const> bodies) {
  const PhaseTimeScope codegenTiming("llvm-codegen");
  llvm::DenseSet<const llvm::GlobalValue *> shared(bodies.begin(),
                                                   bodies.end());
  llvm::SmallVector<const llvm::GlobalValue *> tables;
  for (const auto &value : module.globals())
    if (!value.isDeclaration() &&
        (value.getName().starts_with(baseFailureArtifact) ||
         value.hasAppendingLinkage())) {
      shared.insert(&value);
      tables.push_back(&value);
    }
  const auto closure = [&](llvm::ArrayRef<const llvm::GlobalValue *> roots) {
    llvm::DenseSet<const llvm::GlobalValue *> result(roots.begin(),
                                                     roots.end());
    llvm::SmallPtrSet<const llvm::Constant *, 32> seen;
    llvm::SmallVector<const llvm::Value *> pending;
    const auto open = [&](const llvm::GlobalValue *value) {
      if (const auto *function = llvm::dyn_cast<llvm::Function>(value)) {
        for (const auto &operand : function->operands())
          pending.push_back(operand);
        for (const auto &block : *function)
          for (const auto &instruction : block)
            for (const auto &operand : instruction.operands())
              pending.push_back(operand);
      } else {
        for (const auto &operand : value->operands())
          pending.push_back(operand);
      }
    };
    for (const auto *root : roots)
      open(root);
    while (!pending.empty()) {
      const auto *value = pending.pop_back_val();
      if (const auto *global = llvm::dyn_cast<llvm::GlobalValue>(value)) {
        if (!global->isDeclaration() && !shared.contains(global) &&
            result.insert(global).second)
          open(global);
      } else if (const auto *constant = llvm::dyn_cast<llvm::Constant>(value);
                 constant && seen.insert(constant).second) {
        for (const auto &operand : constant->operands())
          pending.push_back(operand);
      }
    }
    return result;
  };
  std::vector<CodegenUnit> units(bodies.size() + 1);
  for (std::size_t i = 0; i < units.size(); ++i) {
    const auto own =
        i == 0 ? closure(tables)
               : closure(llvm::ArrayRef<const llvm::GlobalValue *>(
                     static_cast<const llvm::GlobalValue *>(bodies[i - 1])));
    llvm::ValueToValueMapTy map;
    auto part =
        llvm::CloneModule(module, map, [&](const llvm::GlobalValue *value) {
          return own.contains(value);
        });
    prunePartitionDeclarations(*part);
    llvm::raw_svector_ostream buffer(units[i].bitcode);
    llvm::WriteBitcodeToFile(*part, buffer);
  }
  const auto emit = [&](unsigned i) {
    auto &unit = units[i];
    try {
      const PhaseTimeScope timing("llvm-codegen-unit", std::to_string(i));
      llvm::LLVMContext context;
      context.setDiagnosticHandler(std::make_unique<Diagnostics>(
          unit.diagnostics, unit.diagnosticError));
      auto part = llvm::parseBitcodeFile(
          llvm::MemoryBufferRef(
              llvm::StringRef(unit.bitcode.data(), unit.bitcode.size()),
              "body"),
          context);
      if (!part)
        throw std::runtime_error(llvm::toString(part.takeError()));
      if (loweredProgramSealValidation()) {
        std::string error;
        llvm::raw_string_ostream stream(error);
        if (llvm::verifyModule(**part, &stream))
          throw std::logic_error("invalid edited body: " + error);
      }
      unit.object = emitMachineObject(**part, *makeMachine(target, options));
    } catch (...) {
      unit.failure = std::current_exception();
    }
  };
  return emitUnits(units, options, emit,
                   [&](unsigned i) { return units[i].bitcode.size(); });
}

// Partitioning and bitcode serialization take place on the owning thread.
BackendArtifact emitObjectUnits(
    llvm::Module &module, const TargetInfo &target, LlvmBackendOptions options,
    llvm::function_ref<void(unsigned, llvm::LLVMContext &)> testProbe,
    llvm::function_ref<unsigned(const llvm::Function &)> sourcePartition,
    MaterializedOwner materializedOwner, GeneratedOwner generatedOwner,
    std::span<const LlvmNativeRequirementKind> nativeRequirements) {
  auto *materialization = std::exchange(options.materialization, nullptr);
  const bool observe = materialization != nullptr;
  // Workers own separate observations. Their options never carry the outer
  // sink, and the coordinator merges in object order only after they join.
  const PhaseTimeScope codegenTiming("llvm-codegen");
  const auto unitCount = options.codegen.units;
  if (unitCount < 2 || unitCount > maxLlvmCodegenUnits)
    throw std::invalid_argument("LLVM splitting requires 2–256 units");
  struct OriginalSymbol {
    std::string name;
    llvm::GlobalValue::LinkageTypes linkage;
    llvm::GlobalValue::VisibilityTypes visibility;
    bool dsoLocal;
  };
  llvm::StringMap<OriginalSymbol> locals;
  CodegenDefinitionInventory definitions;
  const bool validate = loweredProgramSealValidation();
  unsigned symbolIndex = 0;
  for (auto &value : module.global_values()) {
    if (value.isDeclaration())
      continue;
    if (value.hasLocalLinkage()) {
      OriginalSymbol original{value.getName().str(), value.getLinkage(),
                              value.getVisibility(), value.isDSOLocal()};
      std::string name;
      // A new private definition must not renumber every subsequent symbol.
      // Keep unnamed definitions and collisions on the reserved ordinal path.
      if (options.codegen.incremental && value.hasName())
        name = "__gti_native_v1_local_" + original.name;
      if (name.empty() || module.getNamedValue(name)) {
        do {
          name = "__gti_native_v1_codegen_" + std::to_string(symbolIndex++);
        } while (module.getNamedValue(name));
      }
      value.setName(name);
      locals.try_emplace(name, std::move(original));
    }
    if (validate)
      definitions.try_emplace(value.getName(),
                              value.hasLocalLinkage()
                                  ? llvm::GlobalValue::ExternalLinkage
                                  : value.getLinkage());
  }
  std::vector<CodegenUnit> units(unitCount);
  llvm::StringSet<> crossesUnit;
  unsigned nextPartition = 0;
  // Hold one cloned LLVM module at a time. The remaining partitions live
  // only as bitcode until a bounded worker materializes them in its context.
  const auto consume = [&](std::unique_ptr<llvm::Module> part) {
    if (validate)
      consumeCodegenUnitDefinitions(*part, definitions);
    for (auto &value : part->global_values()) {
      if (!value.isDeclaration() || !locals.contains(value.getName()))
        continue;
      value.removeDeadConstantUsers();
      if (!value.use_empty())
        crossesUnit.insert(value.getName());
    }
    // CloneModule copies every declaration. Once cross-unit uses are known
    // for this clone, avoid serializing and parsing its unused prototypes.
    // Workers still handle dead constant users and restore original linkage.
    if (sourcePartition)
      prunePartitionDeclarations(*part);
    auto &unit = units.at(nextPartition);
    if (sourcePartition && options.packageCode &&
        !options.packageCode->producer &&
        !options.packageCode->partitionSources.empty() && unitCount >= 4 &&
        nextPartition >= firstPackageUnit(unitCount))
      unit.packageDefinitions = llvm::any_of(
          *part, [](const llvm::Function &fn) { return !fn.isDeclaration(); });
    ++nextPartition;
    llvm::raw_svector_ostream buffer(unit.bitcode);
    llvm::WriteBitcodeToFile(*part, buffer);
    if (observe) {
      // SplitModule/CloneModule preserve the original module's unique symbols
      // at this boundary; worker renaming has not happened. Bind to this exact
      // emitted bitcode, not a later module found under the same names.
      const auto owner = [&](const llvm::Function &function) {
        const auto *original = module.getFunction(function.getName());
        return original && materializedOwner ? materializedOwner(*original)
                                             : std::nullopt;
      };
      const auto generated = [&](const llvm::Function &function) {
        const auto *original = module.getFunction(function.getName());
        return original && generatedOwner ? generatedOwner(*original)
                                          : std::nullopt;
      };
      unit.ownerManifest = materializationManifest(
          *part, {unit.bitcode.data(), unit.bitcode.size()}, owner, generated);
    }
  };
  if (sourcePartition) {
    // Keep program-wide descriptor tables in one data unit. Their layout
    // changes whenever a failure site is inserted anywhere in the target.
    llvm::DenseMap<const llvm::GlobalValue *, unsigned> owners;
    for (auto &value : module.global_values()) {
      if (value.isDeclaration())
        continue;
      if (value.hasLocalLinkage())
        value.setLinkage(llvm::GlobalValue::ExternalLinkage);
      const auto *function = llvm::dyn_cast<llvm::Function>(&value);
      owners[&value] = function ? sourcePartition(*function) : 0;
    }
    for (unsigned i = 0; i < unitCount; ++i) {
      llvm::ValueToValueMapTy map;
      consume(llvm::CloneModule(module, map, [&](const llvm::GlobalValue *v) {
        return owners.lookup(v) == i;
      }));
    }
  } else {
    llvm::SplitModule(module, unitCount, consume);
  }
  if (nextPartition != unitCount)
    throw std::logic_error("LLVM partition count differs from the request");
  if (validate)
    requireCompleteCodegenDefinitions(definitions);

  const auto emit = [&](unsigned i) {
    auto &unit = units[i];
    try {
      const PhaseTimeScope timing("llvm-codegen-unit", std::to_string(i));
      llvm::LLVMContext context;
      context.setDiagnosticHandler(std::make_unique<Diagnostics>(
          unit.diagnostics, unit.diagnosticError));
      auto part = llvm::parseBitcodeFile(
          llvm::MemoryBufferRef(
              llvm::StringRef(unit.bitcode.data(), unit.bitcode.size()),
              "unit"),
          context);
      if (!part)
        throw std::runtime_error(llvm::toString(part.takeError()));
      std::optional<BoundMaterializationOwners> ownerHandles;
      if (observe)
        ownerHandles = bindMaterializationManifest(
            **part,
            materializationDigest({unit.bitcode.data(), unit.bitcode.size()}),
            unit.ownerManifest);
      // SplitModule externalizes every local. Only definitions referenced
      // by another partition need to retain external linkage and a reserved
      // name. Restore the rest in the worker's own context.
      llvm::SmallVector<llvm::GlobalValue *> unused;
      for (auto &value : (*part)->global_values()) {
        const auto original = std::as_const(locals).find(value.getName());
        if (original == std::as_const(locals).end()) {
          if (sourcePartition && value.isDeclaration() &&
              !value.isUsedByMetadata()) {
            value.removeDeadConstantUsers();
            if (value.use_empty())
              unused.push_back(&value);
          }
          continue;
        }
        if (value.isDeclaration() && value.use_empty()) {
          unused.push_back(&value);
        } else if (std::as_const(crossesUnit).contains(value.getName())) {
          value.setVisibility(llvm::GlobalValue::HiddenVisibility);
          value.setDSOLocal(true);
        } else {
          value.setVisibility(original->second.visibility);
          value.setLinkage(original->second.linkage);
          value.setDSOLocal(original->second.dsoLocal);
          if (!original->second.name.empty())
            value.setName(original->second.name);
        }
      }
      for (auto *value : unused)
        value->eraseFromParent();
      if (options.codegen.incremental) {
        llvm::ModuleAnalysisManager analyses;
        llvm::StripDeadPrototypesPass().run(**part, analyses);
      }
      if (validate) {
        std::string error;
        llvm::raw_string_ostream stream(error);
        if (llvm::verifyModule(**part, &stream))
          throw std::logic_error("invalid LLVM code generation unit: " + error);
      }
      if (testProbe)
        testProbe(i, context);
      if (unit.diagnosticError)
        return;
      std::string key;
      if (options.unitCache) {
        llvm::SmallVector<char, 0> codegenInput;
        if (options.codegen.incremental) {
          codegenInput.push_back(sourcePartition ? 'U' : 'M');
          codegenInput.push_back(static_cast<char>(i));
        }
        llvm::raw_svector_ostream buffer(codegenInput);
        llvm::WriteBitcodeToFile(**part, buffer);
        if (auto hit = options.unitCache->lookup(
                {codegenInput.data(), codegenInput.size()}, key)) {
          unit.object = std::move(*hit);
          unit.cacheHit = true;
          return;
        }
      }
      auto machine = makeMachine(target, options);
      if (sourcePartition)
        optimizeIncrementalUnit(**part, *machine);
      if (observe)
        unit.materialization =
            ownerHandles ? observeMaterialization(**part, ownerHandles->source,
                                                  ownerHandles->generated)
                         : observeMaterialization(**part, {});
      unit.object = emitMachineObject(**part, *machine);
      unit.materialization.complete =
          observe && ownerHandles.has_value() && !unit.diagnosticError;
      // Informational machine-pass remarks are private on successful emission.
      if (options.unitCache && !unit.diagnosticError)
        options.unitCache->store(key, unit.object);
    } catch (...) {
      unit.failure = std::current_exception();
    }
  };
  auto artifact = emitUnits(units, options, emit, [&](unsigned i) {
    return units[i].bitcode.size();
  });
  mergeMaterialization(units, artifact, materialization, nativeRequirements);
  return artifact;
}

// A library unit's cache entry: what it found out, then its object.
static std::string packUnit(const std::string &facts,
                            const std::string &object) {
  std::string result(8, '\0');
  llvm::support::endian::write64le(result.data(), facts.size());
  return result + facts + object;
}
static bool unpackUnit(std::string_view bytes, std::string &facts,
                       std::string &object) {
  if (bytes.size() < 8)
    return false;
  const auto size = llvm::support::endian::read64le(bytes.data());
  bytes.remove_prefix(8);
  if (size > bytes.size())
    return false;
  facts = bytes.substr(0, size);
  object = bytes.substr(size);
  return true;
}

// Optimize each unit as if it were a program of its own. Its bitcode is all
// that a worker reads, so an unchanged unit keeps its object.
BackendArtifact emitOptimizedUnits(
    llvm::Module &module, const TargetInfo &target,
    const LlvmBackendOptions &requestedOptions, UnitHomes home,
    MaterializedOwner materializedOwner, GeneratedOwner generatedOwner,
    std::span<const LlvmNativeRequirementKind> nativeRequirements) {
  auto options = requestedOptions;
  auto *materialization = std::exchange(options.materialization, nullptr);
  const bool observe = materialization != nullptr;
  const PhaseTimeScope codegenTiming("llvm-codegen");
  std::vector<CodegenUnit> units(options.codegen.units);
  llvm::SmallVector<char, 0> program;
  MaterializationManifest programOwners;
  const OptimizedUnits plan = [&] {
    const PhaseTimeScope timing("llvm-partition");
    OptimizedUnits plan(module, options.codegen.units, home);
    llvm::raw_svector_ostream buffer(program);
    llvm::WriteBitcodeToFile(module, buffer);
    if (observe)
      programOwners =
          materializationManifest(module, {program.data(), program.size()},
                                  materializedOwner, generatedOwner);
    return plan;
  }();
  // All workers read this one immutable snapshot. Validate its identity once.
  const llvm::StringRef snapshot(program.data(), program.size());
  const auto digest = observe ? materializationDigest(snapshot) : std::string{};
  // An application unit waits for what the library units find out.
  std::vector<std::string> facts(units.size());
  std::ptrdiff_t libraries = 0;
  for (unsigned i = 0; i < units.size(); ++i)
    libraries += !plan.imports(i);
  std::latch known(libraries);
  const auto emit = [&](unsigned i) {
    auto &unit = units[i];
    const bool library = !plan.imports(i);
    llvm::scope_exit done([&] {
      if (library)
        known.count_down();
    });
    if (!library)
      known.wait();
    try {
      const PhaseTimeScope timing("llvm-codegen-unit", std::to_string(i));
      llvm::LLVMContext context;
      context.setDiagnosticHandler(std::make_unique<Diagnostics>(
          unit.diagnostics, unit.diagnosticError));
      std::optional<BoundMaterializationOwners> ownerHandles;
      const auto loaded = [&](llvm::Module &part) {
        if (observe)
          ownerHandles =
              bindMaterializationManifest(part, digest, programOwners);
      };
      auto part = [&] {
        const PhaseTimeScope timing("llvm-unit-load");
        return plan.load(snapshot, context, i, loaded);
      }();
      if (!library)
        OptimizedUnits::import(
            *part, std::vector<llvm::StringRef>(facts.begin(), facts.end()));
      std::string key;
      if (options.unitCache) {
        llvm::SmallVector<char, 0> input;
        input.push_back('O');
        llvm::raw_svector_ostream buffer(input);
        llvm::WriteBitcodeToFile(*part, buffer);
        if (library)
          buffer << plan.sharedNames(i);
        if (auto hit =
                options.unitCache->lookup({input.data(), input.size()}, key)) {
          if (!library)
            unit.object = std::move(*hit);
          if (!library || unpackUnit(*hit, facts[i], unit.object)) {
            unit.cacheHit = true;
            return;
          }
        }
      }
      auto machine = makeMachine(target, options);
      promotePrivateScalarResults(*part);
      {
        ModuleAnalyses analyses;
        const auto simplified = [&] {
          facts[i] = plan.shared(*part, i);
          // The snapshot owns its bitcode. Once all such snapshots are
          // published, importers can run alongside the remaining library
          // passes and machine code generation. A cache hit or an early
          // failure still arrives through the scope guard.
          done.release();
          known.count_down();
          if (auto *used = part->getNamedGlobal("llvm.compiler.used"))
            used->eraseFromParent();
        };
        if (library && plan.applications())
          optimizeModule(*part, *machine, options, analyses, simplified);
        else
          optimizeModule(*part, *machine, options, analyses);
      }
      reuseCheckedArithmeticResults(*part);
      if (loweredProgramSealValidation()) {
        std::string error;
        llvm::raw_string_ostream stream(error);
        if (llvm::verifyModule(*part, &stream))
          throw std::logic_error("invalid optimized unit: " + error);
      }
      if (unit.diagnosticError)
        return;
      if (observe)
        unit.materialization =
            ownerHandles ? observeMaterialization(*part, ownerHandles->source,
                                                  ownerHandles->generated)
                         : observeMaterialization(*part, {});
      unit.object = emitMachineObject(*part, *machine);
      unit.materialization.complete =
          observe && ownerHandles.has_value() && !unit.diagnosticError;
      if (options.unitCache && !unit.diagnosticError)
        options.unitCache->store(key, library ? packUnit(facts[i], unit.object)
                                              : unit.object);
    } catch (...) {
      unit.failure = std::current_exception();
    }
  };
  // The library units come first, as each application unit waits for them.
  auto artifact = emitUnits(units, options, emit, [&](unsigned i) {
    return plan.imports(i) ? 0 : plan.size(i) + 1;
  });
  mergeMaterialization(units, artifact, materialization, nativeRequirements);
  return artifact;
}

// This is a placement and naming hint, never a cache key or ABI. Describe
// types with source names instead of the dense IDs of reachable declarations.
// Unusual shapes (e.g. anonymous callables) can share a hint. The module
// collision check below keeps their symbols distinct, and the complete
// current IR still keys each object.
static void appendInstanceType(llvm::raw_ostream &out,
                               const LoweredProgram &program,
                               const SemanticType &type) {
  out << '(' << unsigned(type.kind) << ',' << unsigned(type.nativeCScalar)
      << ',' << unsigned(type.referenceAccess) << ','
      << unsigned(type.pointerAccess) << ',' << type.arrayLength;
  if (type.classId)
    if (auto *decl = program.findClassDeclaration(type.classId))
      out << ':' << decl->qualifiedName;
  if (type.enumId)
    if (auto *decl = program.findEnumDeclaration(type.enumId))
      out << ':' << decl->qualifiedName;
  for (const auto &argument : type.arguments)
    appendInstanceType(out, program, argument);
  for (const auto &argument : type.valueArguments)
    out << '#' << argument.value;
  out << ')';
}

static std::string instanceName(const LoweredProgram &program,
                                const MirFunctionInstance &source,
                                llvm::StringRef declaration) {
  llvm::SmallString<256> identity;
  llvm::raw_svector_ostream out(identity);
  out << declaration << ':' << unsigned(source.receiverMutability);
  const auto arguments = [&](const auto &instance) {
    out << '<';
    for (const auto &type : instance.typeArguments)
      appendInstanceType(out, program, type);
    for (const auto &value : instance.valueArguments)
      out << '#' << value.value;
    out << '>';
  };
  if (source.owner)
    if (auto *owner = program.findClassInstance(*source.owner))
      arguments(*owner);
  arguments(source);
  for (const auto &type : source.parameterTypes)
    appendInstanceType(out, program, type);
  out << '=';
  appendInstanceType(out, program, source.returnType);
  return "gti.f." + llvm::utohexstr(llvm::xxh3_64bits(
                        llvm::arrayRefFromStringRef(out.str())));
}

// A newly demanded overload or specialization can precede an existing one in
// the consumer. Keep references to the existing definition stable across that
// edit. Only compiler-owned names in closed executables are eligible.
static void stabilizeExecutableFunctionNames(
    llvm::Module &module, const LoweredProgram &program,
    std::span<const std::pair<HirFunctionInstanceId, llvm::Function *>>
        definitions) {
  const auto &mir = program.mir();
  const auto &startup = mir.hostedStartupPlan();
  if (!startup || program.embeddingPlan() || program.compiledNativeProducer())
    return;
  llvm::DenseMap<FunctionId, std::string> declarationNames;
  for (const auto &row : program.declarations()) {
    const auto *decl = std::get_if<LoweredFunctionDeclaration>(&row.payload);
    if (!decl)
      continue;
    const auto *unit = mir.failureMetadata().findSource(decl->sourceUnit);
    std::string identity =
        unit ? unit->logicalName : std::to_string(decl->sourceUnit);
    identity.push_back('\0');
    identity += decl->qualifiedName;
    declarationNames[decl->id] = std::move(identity);
  }
  for (const auto &[id, function] : definitions) {
    const auto *source = mir.findFunctionInstance(id);
    if (!source || source->linkage != LanguageLinkage::Gti ||
        !source->externalSymbol.empty() || id == startup->entry ||
        source->entryKind != ProgramEntryKind::None ||
        program.compiledModuleBinding(id) ||
        program.compiledScalarBinding(id) ||
        function->hasDLLExportStorageClass() || function->hasComdat())
      continue;
    const auto declaration = declarationNames.find(source->declaration);
    if (declaration == declarationNames.end())
      continue;
    const auto base = instanceName(program, *source, declaration->second);
    std::string name = base;
    for (unsigned conflict = 0; module.getNamedValue(name); ++conflict)
      name = base + "." + std::to_string(conflict);
    function->setName(name);
  }
}

// A later edit overrides one of these bodies with a strong definition, and
// shares this build's mutable storage.
void Session::publishBaseDefinitions() {
  auto &base = *options_.baseDefinitions;
  for (const auto &[address, function] : bodies_) {
    if (function->isDeclaration())
      continue;
    base.bodies.emplace(std::pair(address.kind, address.owner),
                        function->getName().str());
    function->setLinkage(llvm::GlobalValue::WeakAnyLinkage);
    // The system calls this one.
    if (address.kind == MirBodyKind::HostedStartup)
      continue;
    function->setVisibility(llvm::GlobalValue::HiddenVisibility);
    function->setDSOLocal(true);
  }
  for (auto &global : module_.globals()) {
    // An edit's copy of a literal keeps this one's address.
    if (global.getName().starts_with(sharedText)) {
      global.setLinkage(llvm::GlobalValue::WeakODRLinkage);
      global.setVisibility(llvm::GlobalValue::HiddenVisibility);
      global.setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::None);
      continue;
    }
    if (global.isDeclaration() || global.isConstant() || !global.hasName() ||
        global.getName().starts_with("llvm."))
      continue;
    if (global.hasLocalLinkage()) {
      // An edit can give a function's own storage other contents.
      global.setLinkage(global.getName().starts_with("__gti_native_v1_g")
                            ? llvm::GlobalValue::WeakAnyLinkage
                            : llvm::GlobalValue::ExternalLinkage);
      global.setVisibility(llvm::GlobalValue::HiddenVisibility);
      global.setDSOLocal(true);
    }
    base.state.insert(global.getName().str());
  }
  base.shared = program().compiledModuleStorage();
}

void Session::linkReplacement() {
  const auto &edit = *options_.replacement;
  llvm::SmallPtrSet<const llvm::GlobalValue *, 8> replaced;
  // The names of bodies that the base does not have.
  std::vector<std::string> added;
  std::size_t expected = 0;
  for (const auto &key : edit.bodies)
    expected += edit.base->bodies.contains(key);
  for (const auto &[address, function] : bodies_) {
    const std::pair key(address.kind, address.owner);
    if (function->isDeclaration()) {
      function->setLinkage(llvm::GlobalValue::ExternalLinkage);
    } else if (edit.base->bodies.contains(key)) {
      function->setLinkage(llvm::GlobalValue::ExternalLinkage);
      if (address.kind != MirBodyKind::HostedStartup) {
        function->setVisibility(llvm::GlobalValue::HiddenVisibility);
        function->setDSOLocal(true);
      }
      replaced.insert(function);
      expected -= edit.bodies.contains(key);
    } else if (const auto name = edit.names.find(key);
               name != edit.names.end()) {
      function->setName(name->second);
      added.push_back(function->getName().str());
    }
  }
  if (expected != 0)
    throw BackendUnsupportedError("edited body was not compiled");
  for (auto &value : module_.global_values())
    if (value.getName().starts_with(sharedText)) {
      value.setLinkage(llvm::GlobalValue::LinkOnceODRLinkage);
      value.setVisibility(llvm::GlobalValue::HiddenVisibility);
      value.setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::None);
    } else if (!value.isDeclaration() && !replaced.contains(&value) &&
               !value.hasAppendingLinkage() &&
               !value.getName().starts_with(baseFailureArtifact)) {
      value.setVisibility(llvm::GlobalValue::DefaultVisibility);
      value.setLinkage(llvm::GlobalValue::InternalLinkage);
    }
  llvm::ModuleAnalysisManager analyses;
  llvm::PassBuilder builder(machine_.get());
  llvm::LoopAnalysisManager loops;
  llvm::FunctionAnalysisManager functions;
  llvm::CGSCCAnalysisManager cgscc;
  builder.registerModuleAnalyses(analyses);
  builder.registerCGSCCAnalyses(cgscc);
  builder.registerFunctionAnalyses(functions);
  builder.registerLoopAnalyses(loops);
  builder.crossRegisterProxies(loops, functions, cgscc, analyses);
  llvm::GlobalDCEPass().run(module_, analyses);
  bool missing = false;
  for (const auto &function : module_)
    if (function.isDeclaration() &&
        function.getName().starts_with(LlvmReplacement::uncompiled)) {
      missing = true;
      if (edit.missing)
        edit.missing->push_back(function.getName().str());
    }
  if (missing)
    throw BackendUnsupportedError("edited body needs code that the last build "
                                  "did not compile");
  auto &symbols = *edit.symbols;
  symbols.clear();
  for (const auto *function : replaced)
    symbols.push_back(function->getName().str());
  for (const auto &name : added)
    if (auto *function = module_.getFunction(name);
        function && !function->isDeclaration()) {
      function->setLinkage(llvm::GlobalValue::ExternalLinkage);
      function->setVisibility(llvm::GlobalValue::HiddenVisibility);
      function->setDSOLocal(true);
      symbols.push_back(name);
    }
  std::vector<std::pair<llvm::GlobalVariable *, std::string>> storage;
  llvm::SmallPtrSet<const llvm::GlobalVariable *, 4> defined;
  for (auto &global : module_.globals())
    for (const llvm::StringRef prefix :
         {"__gti_native_v1_g", "__gti_native_tls_"}) {
      auto rest = global.getName();
      SymbolId id = 0;
      if (global.isDeclaration() || !rest.consume_front(prefix) ||
          rest.consumeInteger(10, id))
        continue;
      const auto found = edit.storage.find(id);
      if (found == edit.storage.end()) {
        if (global.isConstant())
          continue;
        throw BackendUnsupportedError("edited body needs new program storage");
      }
      // Only the last build may have known that a package's object has it too.
      if (edit.defined.contains(id))
        defined.insert(&global);
      const auto shared = edit.base->shared.find(found->second);
      if (shared == edit.base->shared.end())
        storage.emplace_back(
            &global, (prefix + llvm::Twine(found->second) + rest).str());
      else if (rest.consume_front("_"))
        storage.emplace_back(&global,
                             sharedThreadLocalSymbol(shared->second, rest));
      else
        storage.emplace_back(&global, shared->second);
    }
  for (const auto &row : storage)
    row.first->setName("");
  for (const auto &[global, name] : storage)
    global->setName(name);
  for (auto &global : module_.globals()) {
    if (global.isDeclaration() || global.isConstant() ||
        global.getName().starts_with("llvm."))
      continue;
    // Each copy of a callback has its own.
    if (global.getName().ends_with(".owner"))
      continue;
    if (defined.contains(&global)) {
      global.setLinkage(llvm::GlobalValue::ExternalLinkage);
      global.setVisibility(llvm::GlobalValue::HiddenVisibility);
      global.setDSOLocal(true);
      symbols.push_back(global.getName().str());
      if (edit.data)
        edit.data->insert(symbols.back());
      continue;
    }
    if (edit.base->state.contains(global.getName().str())) {
      global.setInitializer(nullptr);
      global.setLinkage(llvm::GlobalValue::ExternalLinkage);
      continue;
    }
    throw BackendUnsupportedError("edited body needs new program storage");
  }
  std::ranges::sort(symbols);
}

// Optimize the program in units. An application's own functions have units
// that no other code shares, and a generic instance goes with the application
// or package whose types it was instantiated for.
BackendArtifact Session::emitOptimizedProgram() {
  const auto &mir = program().mir();
  const auto units = options_.codegen.units;
  struct Source {
    // The standard library, a package, then the application.
    unsigned rank = 0;
    std::uint64_t name = 0;
  };
  llvm::DenseMap<unsigned, Source> sources;
  for (const auto &row : mir.failureMetadata().sourceUnits()) {
    const llvm::StringRef name = row.logicalName;
    Source source{name.starts_with("<external>") ? 1u
                  : name.starts_with("<")        ? 0u
                                                 : 2u,
                  llvm::xxh3_64bits(llvm::arrayRefFromStringRef(name))};
    sources[static_cast<unsigned>(row.sourceUnit)] = source;
  }
  const auto higher = [&](SourceUnitId a, SourceUnitId b) {
    return sources.lookup(static_cast<unsigned>(b)).rank >
                   sources.lookup(static_cast<unsigned>(a)).rank
               ? b
               : a;
  };
  llvm::DenseMap<std::size_t, SourceUnitId> lambdas, functions;
  for (const auto &[address, function] : bodies_)
    if (address.kind == MirBodyKind::Function)
      if (const auto *written = program().findFunctionInstance(address.owner))
        functions.try_emplace(written->declaration, written->sourceUnit);
  const auto typeSource = [&](const auto &self, SourceUnitId best,
                              const SemanticType &type) -> SourceUnitId {
    if (type.kind == SemanticType::Class) {
      if (const auto *decl = program().findClassDeclaration(type.classId))
        best = higher(best, decl->sourceUnit);
    } else if (type.kind == SemanticType::Enum) {
      if (const auto *decl = program().findEnumDeclaration(type))
        best = higher(best, decl->sourceUnit);
    } else if (type.kind == SemanticType::Lambda) {
      if (const auto found = lambdas.find(type.lambdaId);
          found != lambdas.end())
        best = higher(best, found->second);
    } else if (type.kind == SemanticType::FunctionItem) {
      if (const auto found = functions.find(type.functionId);
          found != functions.end())
        best = higher(best, found->second);
    }
    for (const auto &argument : type.arguments)
      best = self(self, best, argument);
    return best;
  };
  const auto classSource = [&](std::size_t id) -> std::optional<SourceUnitId> {
    const auto *type = mir.findClassInstance(id);
    if (!type)
      return std::nullopt;
    return typeSource(typeSource, type->sourceUnit, type->type);
  };
  const auto sourceOf =
      [&](MirBodyAddress address) -> std::optional<SourceUnitId> {
    const auto arguments = [&](std::optional<SourceUnitId> best,
                               const std::vector<SemanticType> &types) {
      for (const auto &type : types)
        best = typeSource(typeSource, *best, type);
      return best;
    };
    switch (address.kind) {
    case MirBodyKind::Function: {
      const auto *function = mir.findFunctionInstance(address.owner);
      if (!function)
        return std::nullopt;
      const auto *written = program().findFunctionInstance(address.owner);
      std::optional<SourceUnitId> best = written ? written->sourceUnit : 0;
      if (function->owner)
        if (const auto type = classSource(*function->owner))
          best = higher(*best, *type);
      return arguments(best, function->typeArguments);
    }
    case MirBodyKind::Constructor: {
      const auto *instance = mir.findConstructorInstance(address.owner);
      const auto best = instance ? classSource(instance->owner) : std::nullopt;
      return best ? arguments(best, instance->typeArguments) : best;
    }
    case MirBodyKind::Destructor: {
      const auto *instance = mir.findDestructorInstance(address.owner);
      return instance ? classSource(instance->owner) : std::nullopt;
    }
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      return classSource(address.owner);
    case MirBodyKind::Lambda: {
      const auto *lambda = mir.findLambda(address.owner);
      const auto found =
          lambda ? lambdas.find(lambda->declaration) : lambdas.end();
      if (found == lambdas.end())
        return std::nullopt;
      return found->second;
    }
    case MirBodyKind::ThreadLocalInitializer: {
      const auto *storage = mir.findThreadLocalStorage(address.owner);
      return storage ? std::optional(storage->sourceUnit) : std::nullopt;
    }
    case MirBodyKind::Module:
    case MirBodyKind::HostedStartup:
      break;
    }
    const auto *entry =
        program().findFunctionInstance(mir.hostedStartupPlan()->entry);
    return entry ? std::optional(entry->sourceUnit) : std::nullopt;
  };
  // A closure belongs to the function that writes it, which has the highest
  // rank of the functions that name its type. That may be another closure.
  for (bool changed = true; std::exchange(changed, false);)
    for (const auto &[address, function] : bodies_) {
      const auto *body = findMirBody(mir, address);
      const auto source = sourceOf(address);
      if (!body || !source)
        continue;
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions)
          if (instruction.info.type.kind == SemanticType::Lambda) {
            const auto [home, added] =
                lambdas.try_emplace(instruction.info.type.lambdaId, *source);
            const auto best = higher(home->second, *source);
            changed |= added || best != home->second;
            home->second = best;
          }
    }
  const auto generic = [&](MirBodyAddress address) {
    const auto instance = [&](std::size_t owner) {
      const auto *type = mir.findClassInstance(owner);
      return type && !type->type.arguments.empty();
    };
    switch (address.kind) {
    case MirBodyKind::Function: {
      const auto *function = mir.findFunctionInstance(address.owner);
      return function && (!function->typeArguments.empty() ||
                          (function->owner && instance(*function->owner)));
    }
    case MirBodyKind::Constructor: {
      const auto *function = mir.findConstructorInstance(address.owner);
      return function &&
             (!function->typeArguments.empty() || instance(function->owner));
    }
    case MirBodyKind::Destructor: {
      const auto *function = mir.findDestructorInstance(address.owner);
      return function && instance(function->owner);
    }
    case MirBodyKind::Lambda:
      return true;
    default:
      return false;
    }
  };
  // Unit zero has the program's data. Half of the others can be for the
  // application. LLVM sees all of a small program at once.
  constexpr std::size_t unitSize = 2500;
  std::size_t applicationSize = 0, librarySize = 0;
  for (const auto &[address, function] : bodies_)
    if (!function->isDeclaration())
      if (const auto source = sourceOf(address))
        (sources.lookup(static_cast<unsigned>(*source)).rank == 2
             ? applicationSize
             : librarySize) += function->getInstructionCount();
  const bool atMost = options_.codegen.atMost;
  const auto count = [&](std::size_t size, unsigned most) {
    if (!atMost)
      return most;
    return std::clamp(static_cast<unsigned>(std::bit_ceil(size / unitSize + 1)),
                      1u, most);
  };
  const unsigned code = units - 1;
  const unsigned half = (code + 1) / 2;
  const unsigned applications = count(applicationSize, half);
  const unsigned libraries =
      code == half || (atMost && applicationSize + librarySize < 5 * unitSize)
          ? 0
          : count(librarySize, code - half);
  const auto unitOf = [&](SourceUnitId id, llvm::StringRef shared = {}) {
    const auto source = sources.lookup(static_cast<unsigned>(id));
    const auto key =
        shared.empty() ? source.name
                       : llvm::xxh3_64bits(llvm::arrayRefFromStringRef(shared));
    if (source.rank == 2 || !libraries)
      return 1 + static_cast<unsigned>(key % applications);
    return 1 + half + static_cast<unsigned>(key % libraries);
  };
  llvm::DenseMap<const llvm::GlobalValue *, UnitHome> homes;
  for (const auto &[address, function] : bodies_)
    if (!function->isDeclaration())
      if (const auto source = sourceOf(address)) {
        const auto rank = sources.lookup(static_cast<unsigned>(*source)).rank;
        const bool shared = rank == 0 || generic(address);
        // Only a package's own code stays together, by source.
        homes[function] = {unitOf(*source, shared || rank == 2
                                               ? function->getName()
                                               : llvm::StringRef()),
                           false, shared, rank == 2};
      }
  // Program storage is numbered as a whole, so name it for its declaration.
  const auto rename = [&](llvm::GlobalValue &value, const auto &symbol,
                          llvm::StringRef suffix) {
    const auto *unit = mir.failureMetadata().findSource(symbol.sourceUnit);
    std::string identity = unit ? unit->logicalName : std::string();
    identity.push_back('\0');
    identity += symbol.qualifiedName;
    const auto base = ("gti.g." +
                       llvm::utohexstr(llvm::xxh3_64bits(
                           llvm::arrayRefFromStringRef(identity))) +
                       suffix)
                          .str();
    auto name = base;
    for (unsigned conflict = 0; module_.getNamedValue(name); ++conflict)
      name = base + "." + std::to_string(conflict);
    value.setName(name);
  };
  for (const auto &step : mir.programInitializationPlan().steps) {
    auto *global = module_.getGlobalVariable(
        "__gti_native_v1_g" + std::to_string(step.symbol), true);
    const auto *symbol = program().findSymbol(step.symbol);
    if (!global || !symbol)
      continue;
    homes[global] = {unitOf(symbol->sourceUnit)};
    rename(*global, *symbol, "");
    // An immutable number has its initial value in every unit.
    if (step.dataConstant && !symbol->mutableBinding &&
        !global->isThreadLocal() && global->getValueType()->isSingleValueType())
      global->setConstant(true);
  }
  for (auto &global : module_.globals()) {
    auto rest = global.getName();
    SymbolId id = 0;
    if (!rest.consume_front("__gti_native_tls_") || rest.consumeInteger(10, id))
      continue;
    if (const auto *symbol = program().findSymbol(id)) {
      homes[&global] = {unitOf(symbol->sourceUnit)};
      rename(global, *symbol, rest.str());
    }
  }
  for (const auto &[address, function] : bodies_)
    if (address.kind == MirBodyKind::ThreadLocalInitializer)
      if (const auto *symbol = program().findSymbol(address.owner))
        rename(*function, *symbol, "_initializer");
  const auto home = [&](const llvm::GlobalValue &value) -> UnitHome {
    const auto name = value.getName();
    if (name.starts_with("__gti_dispatch_adjust_") ||
        name.contains("_function_pointer_") ||
        name.starts_with("__gti_native_c_callback_"))
      return {.identity = true, .shared = true};
    if (const auto found = homes.find(&value); found != homes.end())
      return found->second;
    if (llvm::isa<llvm::Function>(value) ||
        name.starts_with("__gti_dispatch_table_") ||
        name.starts_with("__gti_inline_model_"))
      return {.shared = true};
    return {0};
  };
  // Every unit must agree on how a function returns its result.
  promotePrivateScalarResults(
      module_, [&](llvm::Function &from, llvm::Function &to) {
        if (const auto found = homes.find(&from); found != homes.end()) {
          const auto place = found->second;
          homes.erase(found);
          homes[&to] = place;
        }
      });
  {
    const PhaseTimeScope timing("llvm-module-transforms", "guarded dispatch");
    (void)promoteGuardedDispatchCalls(module_,
                                      [&](const llvm::Function &function) {
                                        return home(function).unit.value_or(0);
                                      });
  }
  const auto sourceOwners =
      options_.materialization
          ? indexMaterializationOwners(materializationOwners_)
          : MaterializationOwnerIndex{};
  const auto sourceOwner = [&](const llvm::Function &function) {
    return materializationOwner(sourceOwners, function);
  };
  return emitOptimizedUnits(
      module_, program().target(), options_, home, sourceOwner,
      [&](const llvm::Function &function) {
        return generatedAbi_ ? generatedAbi_->owner(function) : std::nullopt;
      },
      generatedAbi_ ? generatedAbi_->requirements()
                    : std::vector<LlvmNativeRequirementKind>{});
}

BackendArtifact Session::emitObject(std::string *inspection) {
  if (emissionStarted_)
    throw std::logic_error("LLVM emission sessions are single-use");
  // Apply the same scope before choosing any emission path. Other producers
  // need their own evidence, even if they also split the module into units.
  if (options_.materialization) {
    *options_.materialization = {};
    if (procedural() || options_.replacement || options_.packageCode ||
        options_.storageOnly)
      options_.materialization = nullptr;
  }
  if (options_.replacement) {
    linkReplacement();
    requiredDefinitions_.clear();
    sourceDefinitions_.clear();
  }
  for (const auto *function : requiredDefinitions_) {
    if (function->isDeclaration())
      throw BackendUnsupportedError(
          "LLVM object emission requires every planned GTI body to be defined");
  }
  if (debugInfo_)
    debugInfo_->finalize();
  verify();
  if (options_.materialization && generatedAbi_) {
    const auto owners = indexMaterializationOwners(materializationOwners_);
    generatedAbi_->seal([&](const llvm::Function &function) {
      return materializationOwner(owners, function).has_value();
    });
  }
  emissionStarted_ = true;
  if (procedural())
    return emitModule(inspection);
  if (auto *package = options_.packageCode) {
    std::vector<std::pair<MirBodyAddress, llvm::Function *>> definitions;
    for (const auto &[id, function] : sourceDefinitions_)
      definitions.emplace_back(MirBodyAddress{MirBodyKind::Function, id},
                               function);
    const auto lifecycle = [&](MirBodyKind kind, const auto &rows) {
      for (const auto &[id, name] : rows)
        if (auto *function = module_.getFunction(privateSymbol({kind, id})))
          definitions.emplace_back(MirBodyAddress{kind, id}, function);
    };
    lifecycle(MirBodyKind::Constructor, package->checkedConstructors);
    lifecycle(MirBodyKind::Destructor, package->checkedDestructors);
    auto compiled =
        preparePackageCode(module_, program(), definitions, *package, abi(),
                           options_.replacement != nullptr);
    if (compiled) {
      std::string error;
      llvm::raw_string_ostream output(error);
      if (llvm::verifyModule(*compiled, &output))
        throw std::logic_error("invalid isolated package code: " + error);
      if (options_.optimization != LlvmCodegenOptimization::None) {
        llvm::LoopAnalysisManager loops;
        llvm::FunctionAnalysisManager functions;
        llvm::CGSCCAnalysisManager cgscc;
        llvm::ModuleAnalysisManager modules;
        llvm::PassBuilder builder(machine_.get());
        builder.registerModuleAnalyses(modules);
        builder.registerCGSCCAnalyses(cgscc);
        builder.registerFunctionAnalyses(functions);
        builder.registerLoopAnalyses(loops);
        builder.crossRegisterProxies(loops, functions, cgscc, modules);
        builder
            .buildPerModuleDefaultPipeline(pipelineLevel(options_.optimization))
            .run(*compiled, modules);
      }
      return {.kind = BackendArtifactKind::Object,
              .extension = ".o",
              .objects = {emitMachineObject(*compiled, *machine_)}};
    }
    verify();
  }
  const auto mode = diagnosticMode(options_.instrumentation);
  const bool closedExecutable =
      program().mir().hostedStartupPlan() && !program().embeddingPlan();
  const bool incrementalUnits =
      canOptimizeIncrementalUnits(module_, options_) &&
      (!fullyOptimizes(options_) || closedExecutable);
  const bool optimizedUnits = incrementalUnits && fullyOptimizes(options_);
  {
    const PhaseTimeScope timing("llvm-module-transforms",
                                "before optimization");
    // A sealed hosted entry and no embedding plan delimit the existing private
    // whole-program executable ABI. Library/embedding compilation stays open.
    // Taking an address is conservatively a root, including
    // callbacks/llvm.used; no escape summary, external linkage promise or
    // function attribute is invented.
    const auto &mir = program().mir();
    if ((mir.hostedStartupPlan() || program().compiledNativeProducer()) &&
        !program().embeddingPlan()) {
      std::set<HirFunctionInstanceId> retained;
      for (const auto &callback : mir.nativeCallbackAdapters())
        retained.insert(callback.target);
      for (const auto &task : mir.threadTaskAdapters())
        if (task.functionTarget)
          retained.insert(*task.functionTarget);
      for (const auto &row : program().bodies()) {
        const auto *body = findMirBody(mir, row.identity.address);
        if (!body)
          continue;
        for (const auto &block : body->blocks)
          for (const auto &instruction : block.instructions)
            if (instruction.functionPointerFunctionTarget)
              retained.insert(*instruction.functionPointerFunctionTarget);
      }
      for (const auto &[id, function] : sourceDefinitions_) {
        const auto &source = *mir.findFunctionInstance(id);
        if (program().compiledModuleBinding(id) ||
            source.linkage != LanguageLinkage::Gti ||
            !source.externalSymbol.empty() ||
            (!optimizedUnits &&
             (source.virtualMethod || retained.contains(id) ||
              function->hasAddressTaken(nullptr, false, false, false, false,
                                        false))) ||
            source.entryKind != ProgramEntryKind::None ||
            (mir.hostedStartupPlan() && id == mir.hostedStartupPlan()->entry) ||
            function->hasDLLExportStorageClass() ||
            !function->hasExternalLinkage() || function->hasComdat())
          continue;
        function->setLinkage(llvm::GlobalValue::InternalLinkage);
        // Its adapters keep the result's address.
        if (optimizedUnits && source.virtualMethod && function->arg_size() > 0)
          function->removeParamAttr(0, "gti.scalar-result");
      }
    }
    if (options_.optimization != LlvmCodegenOptimization::None &&
        !optimizedUnits)
      promotePrivateScalarResults(module_);
    if (instrumentsUndefinedMemory(mode)) {
      instrumentUndefinedMemory(module_);
      verify();
    }
    // Tuning changes only cost-model and scheduling choices. Features, and so
    // the instructions a program may execute, stay at the machine baseline:
    // Apple M1's LSE atomics measured slower than the baseline sequences for
    // GTI's uncontended scalar atomics.
    if (const auto tune = tuneCpu(program().target()); !tune.empty())
      for (auto &function : module_)
        if (!function.isDeclaration() && !function.hasFnAttribute("tune-cpu"))
          function.addFnAttr("tune-cpu", tune);
  }
  if (options_.packageCode && !options_.packageCode->producer)
    reportSourceCompiledPackageBodies();
  if (optimizedUnits)
    return emitOptimizedProgram();
  if (incrementalUnits) {
    verify();
    stabilizeExecutableFunctionNames(module_, program(), sourceDefinitions_);
    if (options_.baseDefinitions)
      publishBaseDefinitions();
    // Keep the executable's entry source out of the buckets holding reusable
    // dependencies. Placement depends on source identity, never on which
    // expressions happen to qualify for a body query in this revision.
    const auto &startup = program().mir().hostedStartupPlan();
    const auto *entry = startup && options_.codegen.units >= 4
                            ? program().findFunctionInstance(startup->entry)
                            : nullptr;
    const auto firstBucket = entry ? 2u : 1u;
    const auto buckets = options_.codegen.units - firstBucket;
    llvm::DenseMap<const llvm::Function *, unsigned> owners;
    for (const auto &[id, function] : sourceDefinitions_) {
      const auto *instance = program().findFunctionInstance(id);
      if (!instance)
        continue;
      owners[function] = entry && instance->sourceUnit == entry->sourceUnit
                             ? 1u
                             : firstBucket + instance->sourceUnit % buckets;
      if (options_.packageCode &&
          !options_.packageCode->partitionSources.empty() &&
          options_.codegen.units >= 4) {
        const auto &sources = options_.packageCode->partitionSources;
        const auto source = sources.find(instance->sourceUnit);
        const auto first = firstPackageUnit(options_.codegen.units);
        if (source != sources.end()) {
          owners[function] =
              first + static_cast<unsigned>(
                          llvm::xxh3_64bits(
                              llvm::arrayRefFromStringRef(source->second)) %
                          (options_.codegen.units - first));
        } else if (first > 3 &&
                   options_.packageCode->dependencySources.contains(
                       instance->sourceUnit)) {
          // A newly demanded overload should only disturb one support unit.
          const auto name = llvm::arrayRefFromStringRef(function->getName());
          owners[function] = 3 + llvm::xxh3_64bits(name) % (first - 3);
        } else
          owners[function] = 1;
      }
    }
    discardDispatchCandidateInventory(module_);
    const auto sourceOwners =
        options_.materialization
            ? indexMaterializationOwners(materializationOwners_)
            : MaterializationOwnerIndex{};
    const auto sourceOwner = [&](const llvm::Function &function) {
      return materializationOwner(sourceOwners, function);
    };
    return emitObjectUnits(
        module_, program().target(), options_, {},
        [&](const llvm::Function &function) {
          if (const unsigned owner = owners.lookup(&function))
            return owner;
          if (options_.packageCode &&
              !options_.packageCode->partitionSources.empty() &&
              options_.codegen.units >= 4)
            return firstPackageUnit(options_.codegen.units) > 3 ? 2u : 1u;
          const auto name = function.getName();
          return firstBucket +
                 static_cast<unsigned>(
                     llvm::xxh3_64bits(
                         reinterpret_cast<const uint8_t *>(name.data()),
                         name.size()) %
                     buckets);
        },
        sourceOwner,
        [&](const llvm::Function &function) {
          return generatedAbi_ ? generatedAbi_->owner(function) : std::nullopt;
        },
        generatedAbi_ ? generatedAbi_->requirements()
                      : std::vector<LlvmNativeRequirementKind>{});
  }
  return emitModule(inspection);
}

BackendArtifact Session::emitModule(std::string *inspection) {
  const auto mode = diagnosticMode(options_.instrumentation);
  ModuleAnalyses analyses;
  auto &modules = analyses.modules;
  if (fullyOptimizes(options_)) {
    const PhaseTimeScope timing("llvm-module-transforms", "guarded dispatch");
    (void)promoteGuardedDispatchCalls(module_);
  }
  optimizeModule(module_, *machine_, options_, analyses);
  if (procedural()) {
    // The native macro host finds the registered local holding an address
    // by its byte range, and a dead local keeps its range until its frame
    // leaves. Without lifetime markers code generation gives every local
    // its own stack slot, so a dead local never covers a live one.
    for (auto &function : module_)
      for (auto &block : function)
        for (auto &instruction : llvm::make_early_inc_range(block))
          if (auto *marker = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
              marker && marker->isLifetimeStartOrEnd())
            marker->eraseFromParent();
  }
  {
    const PhaseTimeScope timing("llvm-module-transforms", "after optimization");
    reuseCheckedArithmeticResults(module_);
    modules.invalidate(module_, llvm::PreservedAnalyses::none());
    if (instrumentsAddress(mode))
      instrumentAddress(module_, modules);
    if (instrumentsThread(mode))
      instrumentThread(module_, modules);
    if (debugInfo_)
      debugInfo_->prepareCodegen();
    verify();
  }
  if (inspection || options_.textualIr) {
    // The same module, stopped where target code generation would begin.
    std::string text;
    llvm::raw_string_ostream stream(text);
    module_.print(stream, nullptr);
    stream.flush();
    if (inspection)
      *inspection = text;
    if (options_.textualIr)
      return {BackendArtifactKind::Source, std::move(text), ".ll"};
  }
  if (options_.replacement) {
    if (diagnosticError_)
      throw std::runtime_error("LLVM module preparation diagnostic: " +
                               diagnostics_.back());
    std::vector<llvm::GlobalValue *> bodies;
    for (const auto &name : *options_.replacement->symbols)
      bodies.push_back(module_.getNamedValue(name));
    return emitReplacedBodies(module_, program().target(), options_, bodies);
  }
  if (options_.codegen.units > 1) {
    if (diagnosticError_)
      throw std::runtime_error("LLVM module preparation diagnostic: " +
                               diagnostics_.back());
    const auto sourceOwners =
        options_.materialization
            ? indexMaterializationOwners(materializationOwners_)
            : MaterializationOwnerIndex{};
    const auto sourceOwner = [&](const llvm::Function &function) {
      return materializationOwner(sourceOwners, function);
    };
    return emitObjectUnits(
        module_, program().target(), options_, {}, {}, sourceOwner,
        [&](const llvm::Function &function) {
          return generatedAbi_ ? generatedAbi_->owner(function) : std::nullopt;
        },
        generatedAbi_ ? generatedAbi_->requirements()
                      : std::vector<LlvmNativeRequirementKind>{});
  }
  // Observe every final definition, including hidden generated entry points.
  // Index live exact identities only after optimization. Weak handles do not
  // follow RAUW: a replacement needs its own proof, even under the old name.
  // Other emission paths deliberately remain incomplete.
  auto *materialization = options_.materialization;
  if (materialization)
    *materialization =
        observeMaterialization(module_, materializationOwners_,
                               generatedAbi_ ? generatedAbi_->handles()
                                             : GeneratedAbiTracker::Handles{});
  if (materialization && generatedAbi_)
    for (const auto requirement : generatedAbi_->requirements())
      materialization->pendingNativeRequirements.push_back({requirement, 0});
  const PhaseTimeScope codegenTiming("llvm-codegen");
  const PhaseTimeScope unitTiming("llvm-codegen-unit", "0");
  auto bytes = emitMachineObject(module_, *machine_);
  if (diagnosticError_)
    throw std::runtime_error("LLVM object emission diagnostic: " +
                             diagnostics_.back());
  BackendArtifact artifact{.kind = BackendArtifactKind::Object,
                           .extension = ".o"};
  artifact.objects.push_back(std::move(bytes));
  if (materialization) {
    materialization->objectDigests = {
        materializationDigest(artifact.objects.front())};
    materialization->complete = true;
  }
  return artifact;
}

} // namespace lang::native_llvm
