// The real hosted failure emitter owns its aggregate ABI operation; exact
// provenance and per-unit unresolved memory requirements survive optimization.
#include "../../src/compiler/llvm/abi.h"
#include "../../src/compiler/llvm/body.h"
#include "../../src/compiler/llvm/placement.h"
#include "../lowered_program_test_support.h"
#include "unit_test.h"
#include <algorithm>
#include <filesystem>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

GTI_UNIT_TEST(application_generated_abi_ownership) {
  using namespace lang;
  const auto frontend = Frontend().analyze(
      "generated-abi.gti",
      "int add(int n) { return n + 1; } int main() { return add(4); }");
  if (!frontend.canGenerateCode())
    return 1;
  std::vector<LoweredProgramIssue> issues;
  auto lowered = gti_test::lowerOptimizedProgram(frontend);
  const auto verified = verifiedLoweredProgram(std::move(lowered), issues);
  if (!verified)
    return 2;
  const native_llvm::HierarchyStorageScope hierarchy(verified->program().mir());
  enum class Mutation {
    None,
    Rename,
    Replace,
    Delete,
    Channel,
    Artifact,
    Owner,
    Escape,
    OpenAbi,
    ExposedHelper
  };
  const auto emit = [&](Mutation mutation, unsigned units = 1,
                        unsigned threads = 1, bool optimized = false,
                        bool incremental = false) {
    LlvmMaterialization seen;
    LlvmBackendOptions options;
    options.materialization = &seen;
    options.codegen.units = units;
    options.codegen.threads = threads;
    options.codegen.incremental = (optimized || incremental) && units > 1;
    if (optimized)
      options.optimization = LlvmCodegenOptimization::Aggressive;
    const auto admission = planLlvmAdmission(*verified, options);
    if (!admission.admitted())
      throw std::runtime_error("fixture not admitted");
    native_llvm::Session session(*verified, options);
    native_llvm::lowerScalarProgram(session, admission);
    // Names locate the real emitter output for mutation only; the ownership
    // producer receives no spelling-based fact from this test.
    auto *helper = session.module().getFunction("__gti_failure_originate_v1");
    if (!helper)
      throw std::runtime_error("real failure emitter was not exercised");
    bool aggregate = false;
    for (const auto &block : *helper)
      for (const auto &instruction : block)
        if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction))
          aggregate |= store->getValueOperand()->getType()->isStructTy();
    if (!aggregate)
      throw std::runtime_error("ordinary aggregate emitter was not exercised");
    helper->setName("audited.target");
    if (helper->use_empty())
      throw std::runtime_error("originator has no calls");
    auto *call = llvm::dyn_cast<llvm::CallInst>(*helper->user_begin());
    if (!call)
      throw std::runtime_error("originator has no direct real call");
    if (mutation == Mutation::Rename) {
      auto *impostor = llvm::Function::Create(
          helper->getFunctionType(), llvm::GlobalValue::InternalLinkage,
          "__gti_failure_originate_v1", session.module());
      llvm::IRBuilder<> ir(
          llvm::BasicBlock::Create(session.context(), "entry", impostor));
      ir.CreateRetVoid();
      llvm::appendToCompilerUsed(session.module(), {impostor});
    } else if (mutation == Mutation::Replace) {
      auto *replacement = llvm::Function::Create(
          helper->getFunctionType(), llvm::GlobalValue::InternalLinkage,
          "replacement", session.module());
      llvm::IRBuilder<> ir(
          llvm::BasicBlock::Create(session.context(), "entry", replacement));
      ir.CreateRetVoid();
      replacement->takeName(helper);
      helper->replaceAllUsesWith(replacement);
      helper->eraseFromParent();
    } else if (mutation == Mutation::Delete) {
      std::vector<llvm::Function *> helpers;
      for (auto &function : session.module())
        if (&function == helper ||
            function.getName().starts_with("__gti_failure_originate_v1"))
          helpers.push_back(&function);
      for (auto *function : helpers) {
        while (!function->use_empty()) {
          auto *use = llvm::dyn_cast<llvm::CallInst>(*function->user_begin());
          if (!use)
            throw std::runtime_error("unexpected generated helper use");
          use->eraseFromParent();
        }
        function->eraseFromParent();
      }
    } else if (mutation == Mutation::Channel) {
      llvm::IRBuilder<> ir(call);
      call->setArgOperand(0, ir.CreateAlloca(session.abi().failureChannel()));
    } else if (mutation == Mutation::Artifact) {
      auto *type = session.abi().failureArtifact();
      auto *unregistered = new llvm::GlobalVariable(
          session.module(), type, true, llvm::GlobalValue::PrivateLinkage,
          llvm::Constant::getNullValue(type), "same.abi.type");
      call->setArgOperand(4, unregistered);
    } else if (mutation == Mutation::Owner) {
      session.recordBody({MirBodyKind::Function, 900}, *call->getFunction());
    } else if (mutation == Mutation::ExposedHelper) {
      helper->setLinkage(llvm::GlobalValue::ExternalLinkage);
    } else if (mutation == Mutation::OpenAbi) {
      call->getFunction()->setLinkage(llvm::GlobalValue::ExternalLinkage);
    } else if (mutation == Mutation::Escape) {
      llvm::appendToCompilerUsed(session.module(), {helper});
    }
    const auto artifact = session.emitObject();
    if (!seen.complete ||
        seen.objectDigests.size() != artifact.objects.size() ||
        seen.pendingNativeRequirements.size() != artifact.objects.size())
      throw std::runtime_error("lost per-unit pending native requirement");
    for (std::size_t i = 0; i < seen.pendingNativeRequirements.size(); ++i)
      if (seen.pendingNativeRequirements[i].objectIndex != i ||
          seen.pendingNativeRequirements[i].kind !=
              LlvmNativeRequirementKind::GeneratedAbiMemoryServices)
        throw std::runtime_error("nondeterministic native requirement merge");
    return std::pair{std::move(seen), artifact.objects};
  };
  const auto hasOwner = [](const LlvmMaterialization &seen,
                           std::string_view symbol) {
    for (const auto &definition : seen.definitions)
      if (definition.symbol == symbol)
        return definition.generatedAbi ==
               LlvmGeneratedAbiOperation::FailureOriginatorV1;
    return false;
  };
  if (!hasOwner(emit(Mutation::None).first, "audited.target"))
    return 3;
  if (!hasOwner(emit(Mutation::OpenAbi).first, "audited.target"))
    return 10;
  (void)emit(Mutation::None, 1, 1, true);
  const auto renamed = emit(Mutation::Rename).first;
  if (!hasOwner(renamed, "audited.target") ||
      hasOwner(renamed, "__gti_failure_originate_v1"))
    return 4;
  for (const auto mutation :
       {Mutation::Replace, Mutation::Channel, Mutation::Artifact,
        Mutation::Owner, Mutation::Escape, Mutation::ExposedHelper})
    if (hasOwner(emit(mutation).first, "audited.target"))
      return 5;
  for (const int profile : {0, 1, 2}) {
    const bool optimized = profile == 2;
    const bool incremental = profile == 1;
    const auto serial = emit(Mutation::None, 2, 1, optimized, incremental);
    const auto parallel = emit(Mutation::None, 2, 2, optimized, incremental);
    if (serial != parallel)
      return 6;
    if (!optimized &&
        !std::ranges::any_of(serial.first.definitions, [](const auto &d) {
          return d.generatedAbi.has_value();
        }))
      return 7;
    const auto deleted =
        emit(Mutation::Delete, 2, 2, optimized, incremental).first;
    if (std::ranges::any_of(deleted.definitions, [](const auto &d) {
          return d.generatedAbi.has_value();
        }))
      return 8;
  }
  const auto deleted = emit(Mutation::Delete).first;
  if (std::ranges::any_of(deleted.definitions, [](const auto &d) {
        return d.generatedAbi.has_value();
      }))
    return 9;
  return 0;
}

// Artifact tables alone do not create an originator or a memory-service
// receipt.
GTI_UNIT_TEST(application_generated_abi_no_originator) {
  using namespace lang;
  const auto frontend =
      Frontend().analyze("no-originator.gti", "int main() { return 0; }");
  if (!frontend.canGenerateCode())
    return 1;
  std::vector<LoweredProgramIssue> issues;
  auto lowered = gti_test::lowerOptimizedProgram(frontend);
  const auto verified = verifiedLoweredProgram(std::move(lowered), issues);
  if (!verified)
    return 2;
  const native_llvm::HierarchyStorageScope hierarchy(verified->program().mir());
  for (const int profile : {0, 1, 2, 3}) {
    LlvmMaterialization seen;
    LlvmBackendOptions options;
    options.materialization = &seen;
    options.codegen.units = profile == 0 ? 1 : 2;
    options.codegen.threads = 2;
    options.codegen.incremental = profile >= 2;
    if (profile == 3)
      options.optimization = LlvmCodegenOptimization::Aggressive;
    const auto admission = planLlvmAdmission(*verified, options);
    if (!admission.admitted())
      return 3;
    native_llvm::Session session(*verified, options);
    native_llvm::lowerScalarProgram(session, admission);
    const auto artifact = session.emitObject();
    if (!seen.complete ||
        seen.objectDigests.size() != artifact.objects.size() ||
        !seen.pendingNativeRequirements.empty() ||
        std::ranges::any_of(seen.definitions, [](const auto &definition) {
          return definition.generatedAbi.has_value();
        }))
      return 4;
  }
  return 0;
}

// Real track_caller lowering forwards its hidden artifact into the originator.
// This must be recognized through the ABI role factory, never a forged pointer.
GTI_UNIT_TEST(application_generated_abi_forwarded_artifact) {
  using namespace lang;
  const auto root = std::filesystem::path(__FILE__)
                        .parent_path()
                        .parent_path()
                        .parent_path() /
                    "stdlib";
  FrontendOptions frontendOptions;
  frontendOptions.lowerReachableOnly = true;
  frontendOptions.lowerLibraryReachableOnly = true;
  frontendOptions.requireEntryPoint = true;
  const auto frontend = Frontend(frontendOptions)
                            .analyze("forwarded-artifact.gti",
                                     "int read_value(expected<int, int>& "
                                     "result) { return result.value(); } "
                                     "int main() { expected<int, int> result = "
                                     "17; return read_value(result); }",
                                     {root / "prelude.gti"}, {}, {root});
  if (!frontend.canGenerateCode())
    return 1;
  std::vector<LoweredProgramIssue> issues;
  auto lowered = gti_test::lowerOptimizedProgram(frontend);
  const auto verified = verifiedLoweredProgram(std::move(lowered), issues);
  if (!verified)
    return 2;
  const native_llvm::HierarchyStorageScope hierarchy(verified->program().mir());
  LlvmMaterialization seen;
  LlvmBackendOptions options;
  options.materialization = &seen;
  const auto admission = planLlvmAdmission(*verified, options);
  if (!admission.admitted())
    return 3;
  native_llvm::Session session(*verified, options);
  native_llvm::lowerScalarProgram(session, admission);
  llvm::Function *forwardedOriginator = nullptr;
  for (auto &function : session.module()) {
    // Locate actual emission for the assertion only, not to establish a
    // receipt.
    if (!function.getName().starts_with("__gti_failure_originate_v1"))
      continue;
    for (const auto &use : function.uses()) {
      const auto *call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
      if (!call || call->arg_size() != 5 ||
          call->getCalledFunction() != &function)
        continue;
      const auto *argument =
          llvm::dyn_cast<llvm::Argument>(call->getArgOperand(4));
      if (argument && argument->getParent() == call->getFunction()) {
        forwardedOriginator = &function;
        break;
      }
    }
    if (forwardedOriginator)
      break;
  }
  if (!forwardedOriginator)
    return 4;
  forwardedOriginator->setName("real.forwarded.artifact.originator");
  const auto artifact = session.emitObject();
  if (!seen.complete || seen.objectDigests.size() != artifact.objects.size() ||
      seen.pendingNativeRequirements.size() != artifact.objects.size())
    return 5;
  for (const auto &definition : seen.definitions)
    if (definition.symbol == "real.forwarded.artifact.originator")
      return definition.generatedAbi ==
                     LlvmGeneratedAbiOperation::FailureOriginatorV1
                 ? 0
                 : 6;
  return 7;
}
