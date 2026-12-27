// Passive native observation sees private/startup owners and an unowned
// generated target while producing identical object bytes with capture off.
#include "../../src/compiler/llvm/body.h"
#include "../../src/compiler/llvm/placement.h"
#include "../lowered_program_test_support.h"
#include "unit_test.h"

#include <algorithm>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

GTI_UNIT_TEST(application_native_materialization) {
  using namespace lang;
  const auto frontend = Frontend().analyze(
      "native-materialization.gti",
      "int hidden(int n) { return n + 1; } int main() { return hidden(4); }");
  if (!frontend.canGenerateCode() || !frontend.mir.hostedStartupPlan())
    return 1;
  auto lowered = gti_test::lowerOptimizedProgram(frontend);
  std::vector<LoweredProgramIssue> issues;
  const auto verified = verifiedLoweredProgram(std::move(lowered), issues);
  if (!verified)
    return 2;
  const native_llvm::HierarchyStorageScope hierarchy(verified->program().mir());
  const auto emit = [&](LlvmMaterialization *capture, bool partitioned = false,
                        bool optimized = false) {
    LlvmBackendOptions options;
    options.materialization = capture;
    options.codegen.units = partitioned ? 2 : 1;
    options.codegen.threads = partitioned ? 2 : 1;
    options.codegen.incremental = partitioned && optimized;
    if (optimized)
      options.optimization = LlvmCodegenOptimization::Aggressive;
    const auto admission = planLlvmAdmission(*verified, options);
    if (!admission.admitted())
      throw std::runtime_error("materialization test was not admitted");
    native_llvm::Session session(*verified, options);
    native_llvm::lowerScalarProgram(session, admission);
    // Model a generated callback/adapter that has no source MIR identity.
    // A capture which enumerates only source bodies would silently miss it.
    auto *generated = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(session.context()),
                                false),
        llvm::GlobalValue::InternalLinkage, "generated.unowned",
        session.module());
    llvm::IRBuilder<> ir(
        llvm::BasicBlock::Create(session.context(), "entry", generated));
    ir.CreateRetVoid();
    llvm::appendToCompilerUsed(session.module(), {generated});
    const auto extra = [&](const char *name) {
      auto *function = llvm::Function::Create(
          generated->getFunctionType(), llvm::GlobalValue::InternalLinkage,
          name, session.module());
      llvm::IRBuilder<> body(
          llvm::BasicBlock::Create(session.context(), "entry", function));
      body.CreateRetVoid();
      llvm::appendToCompilerUsed(session.module(), {function});
      return function;
    };
    // Replacement/name reuse is not proof that a generated target has the
    // original body. A tracking handle which follows RAUW fails this case.
    auto *tracked = extra("tracked.owner");
    if (!partitioned)
      session.recordBody({MirBodyKind::Function, 900}, *tracked);
    auto *replacement = extra("unrelated.replacement");
    replacement->takeName(tracked);
    tracked->replaceAllUsesWith(replacement);
    tracked->eraseFromParent();
    auto *ambiguous = extra("ambiguous.owner");
    if (!partitioned) {
      session.recordBody({MirBodyKind::Function, 901}, *ambiguous);
      session.recordBody({MirBodyKind::Function, 902}, *ambiguous);
    }
    // LLVM makes the symbol unique. Neither equal requested spelling nor its
    // renamed spelling can transfer another definition's owner evidence.
    extra("generated.unowned");
    return session.emitObject();
  };
  LlvmMaterialization capture;
  const auto observed = emit(&capture);
  const auto ordinary = emit(nullptr);
  if (!capture.complete || observed.kind != BackendArtifactKind::Object ||
      observed.objects != ordinary.objects)
    return 3;
  const auto generated =
      std::ranges::find(capture.definitions, "generated.unowned",
                        &LlvmMaterializedDefinition::symbol);
  if (generated == capture.definitions.end() || generated->body)
    return 4;
  for (const auto name : {"tracked.owner", "ambiguous.owner"}) {
    const auto definition = std::ranges::find(
        capture.definitions, name, &LlvmMaterializedDefinition::symbol);
    if (definition == capture.definitions.end() || definition->body)
      return 6;
  }
  std::size_t collisions = 0;
  for (const auto &definition : capture.definitions)
    if (definition.symbol.starts_with("generated.unowned")) {
      if (definition.body)
        return 8;
      ++collisions;
    }
  if (collisions != 2)
    return 8;
  // Both ordinary and optimized partition entry points run concurrent workers
  // without publishing coverage through the outer invocation's sink.
  for (const bool optimized : {false, true}) {
    LlvmMaterialization partitioned;
    const auto artifact = emit(&partitioned, true, optimized);
    if (artifact.kind != BackendArtifactKind::Object || partitioned.complete ||
        !partitioned.definitions.empty())
      return 7;
  }
  bool startup = false;
  std::size_t functions = 0;
  for (const auto &definition : capture.definitions) {
    if (!definition.body)
      continue;
    startup |= definition.body->kind == MirBodyKind::HostedStartup;
    functions += definition.body->kind == MirBodyKind::Function;
  }
  return startup && functions >= 2 ? 0 : 5;
}
