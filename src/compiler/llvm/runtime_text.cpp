#include "abi.h"
#include "gti/llvm_runtime_text.h"
#include "gti/runtime_text_literals.h"
#include "layout.h"
#include "session.h"

#include <llvm/ADT/StringExtras.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>

#include <map>
#include <stdexcept>
#include <string_view>

namespace lang {
namespace {

std::string siteSymbol(std::size_t ordinal) {
  return "gti.runtime.text.v1.site." + std::to_string(ordinal);
}

std::string fixedSymbol(std::string_view bytes) {
  return "gti.runtime.text.v1.fixed." +
         llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(bytes)));
}

void requireRuntimeTextOptions(const LlvmBackendOptions &options) {
  if (options.optimization != LlvmCodegenOptimization::None ||
      options.debugInfo || options.distributedLibrary || options.textualIr ||
      options.instrumentation != LlvmInstrumentationMode::None)
    throw BackendUnsupportedError(
        "separate runtime text requires uninstrumented O0 object emission "
        "without debug information");
}

// Dotted private-ABI names do not collide with GTI/C source identifiers.
// Strong hidden symbols let the native linker validate every declaration.
llvm::GlobalVariable *textGlobal(llvm::Module &module, const std::string &name,
                                 llvm::Type *type, llvm::Constant *initial) {
  if (module.getNamedValue(name))
    throw std::logic_error("duplicate LLVM runtime text symbol: " + name);
  auto *global = new llvm::GlobalVariable(
      module, type, true, llvm::GlobalValue::ExternalLinkage, initial, name);
  global->setVisibility(llvm::GlobalValue::HiddenVisibility);
  global->setDSOLocal(true);
  return global;
}

} // namespace

void native_llvm::Session::prepareRuntimeText() {
  auto *plan = options_.runtimeText;
  if (!plan)
    return;
  requireRuntimeTextOptions(options_);
  if (program().programKind() != ProgramKind::Executable ||
      program().compiledNativeProducer() || program().embeddingPlan())
    throw BackendUnsupportedError(
        "separate runtime text requires a hosted executable");
  plan->fixedText.clear();
  plan->emittedSites.assign(plan->sites.size(), false);
  for (std::size_t i = 0; i < plan->bodies.inputs.size(); ++i) {
    if (plan->bodies.inputs[i].function)
      continue;
    const auto &use = plan->bodies.inputs[i].use;
    const auto key = std::tuple(use.body.kind, use.body.owner, use.value);
    if (!use.value || !bodyQueryUses_.emplace(key, i).second) {
      bodyQueryUses_.clear();
      plan->bodies = {};
      break;
    }
  }
  if (plan->sites.empty() && plan->bodies.inputs.empty()) {
    options_.runtimeText = nullptr;
    return;
  }
  for (std::size_t site = 0; site < plan->sites.size(); ++site) {
    std::size_t expectedUses = 0;
    for (const auto &use : plan->sites[site].uses) {
      const auto key = std::tuple(use.body.kind, use.body.owner, use.value);
      const auto [entry, inserted] =
          runtimeTextUses_.emplace(key, RuntimeTextUseState{site});
      if (!use.value || entry->second.site != site) {
        // An ambiguous source correspondence may never authorize an edit.
        // Emit the ordinary verified program if the inventory cannot map it.
        options_.runtimeText = nullptr;
        runtimeTextUses_.clear();
        return;
      }
      if (inserted)
        ++expectedUses;
    }
    pendingTextUses_.push_back(expectedUses);
  }
}

std::optional<std::size_t>
native_llvm::Session::bodyQueryInput(MirBodyAddress body,
                                     const MirInstruction &instruction) const {
  if (bodyQueryUses_.empty() || !options_.runtimeText || !instruction.literal ||
      instruction.programConstantSubstitution ||
      instruction.literalProvenance.kind != MirLiteralProvenanceKind::Source)
    return std::nullopt;
  const auto it =
      bodyQueryUses_.find({body.kind, body.owner, instruction.hirValue});
  if (it == bodyQueryUses_.end())
    return std::nullopt;
  const auto &input = options_.runtimeText->bodies.inputs[it->second];
  if (instruction.info.type != input.type)
    return std::nullopt;
  const auto expected = checkedBodyInputValue(input.type, input.spelling);
  const auto *integer = std::get_if<std::uint64_t>(&*instruction.literal);
  const auto *boolean = std::get_if<bool>(&*instruction.literal);
  if ((integer && expected == *integer) || (boolean && expected == *boolean))
    return it->second;
  return std::nullopt;
}

llvm::GlobalVariable *
native_llvm::Session::declareFixedText(std::string_view text,
                                       llvm::Type *type) {
  options_.runtimeText->fixedText.emplace_back(text);
  return textGlobal(module_, fixedSymbol(text), type, nullptr);
}

llvm::GlobalVariable *
native_llvm::Session::runtimeTextDescriptor(MirBodyAddress body,
                                            const MirInstruction &instruction) {
  if (!instruction.literal || instruction.programConstantSubstitution ||
      instruction.literalProvenance.kind != MirLiteralProvenanceKind::Source)
    return nullptr;
  const auto *text = std::get_if<std::string>(&*instruction.literal);
  if (!text)
    return nullptr;
  const auto found =
      runtimeTextUses_.find({body.kind, body.owner, instruction.hirValue});
  if (found == runtimeTextUses_.end())
    return nullptr;
  auto &use = found->second;
  auto &plan = *options_.runtimeText;
  auto &remaining = pendingTextUses_[use.site];
  if (*text != plan.sites[use.site].bytes) {
    remaining.reset();
    plan.emittedSites[use.site] = false;
    return nullptr;
  }
  if (!use.emitted) {
    use.emitted = true;
    if (remaining && --*remaining == 0)
      plan.emittedSites[use.site] = true;
  }
  const auto name = siteSymbol(use.site);
  if (auto *existing = module_.getGlobalVariable(name))
    return existing;
  return textGlobal(module_, name, abi().textView(), nullptr);
}

std::string emitLlvmRuntimeTextObject(const TargetInfo &target,
                                      const LlvmBackendOptions &options,
                                      const LlvmRuntimeTextPlan &plan) {
  requireRuntimeTextOptions(options);
  auto machine = native_llvm::makeMachine(target, options);
  llvm::LLVMContext context;
  llvm::Module module("gti.runtime.text.v1", context);
  module.setDataLayout(machine->createDataLayout());
#if LLVM_VERSION_MAJOR >= 21
  module.setTargetTriple(machine->getTargetTriple());
#else
  module.setTargetTriple(machine->getTargetTriple().str());
#endif
  native_llvm::verifyTargetLayout(target, module.getDataLayout(), context);
  auto *view = native_llvm::textViewType(context);
  // Keep one canonical backing address per byte string, including when two
  // sites diverge or a replacement becomes equal to an immutable literal.
  std::map<std::string_view, llvm::GlobalVariable *> storage;
  for (const auto &text : plan.fixedText) {
    auto *bytes = llvm::ConstantDataArray::getString(context, text, true);
    storage.emplace(
        text, textGlobal(module, fixedSymbol(text), bytes->getType(), bytes));
  }
  for (std::size_t site = 0; site < plan.sites.size(); ++site) {
    const auto &text = plan.sites[site].bytes;
    auto [entry, inserted] = storage.try_emplace(text);
    if (inserted) {
      auto *bytes = llvm::ConstantDataArray::getString(context, text, true);
      entry->second = new llvm::GlobalVariable(
          module, bytes->getType(), true, llvm::GlobalValue::PrivateLinkage,
          bytes, "gti.runtime.text.bytes");
    }
    auto *length = llvm::ConstantInt::get(view->getElementType(1), text.size());
    auto *value = llvm::ConstantStruct::get(view, {entry->second, length});
    textGlobal(module, siteSymbol(site), view, value);
  }
  std::string error;
  llvm::raw_string_ostream errors(error);
  if (llvm::verifyModule(module, &errors))
    throw std::logic_error("invalid LLVM runtime text object: " + error);
  return native_llvm::emitMachineObject(module, *machine);
}

} // namespace lang
