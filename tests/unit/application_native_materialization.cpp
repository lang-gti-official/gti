// Passive native observation sees private/startup owners and an unowned
// generated target while producing identical object bytes with capture off.
#include "../../src/compiler/llvm/body.h"
#include "../../src/compiler/llvm/placement.h"
#include "../../src/driver/compiled_module_archive.h"
#include "../lowered_program_test_support.h"
#include "unit_test.h"

#include <algorithm>
#include <llvm/IR/IRBuilder.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <map>
#include <mutex>

namespace {
class MaterializationCache final : public lang::LlvmCodegenUnitCache {
public:
  std::optional<std::string> lookup(std::string_view bitcode,
                                    std::string &key) override {
    key = bitcode;
    std::lock_guard lock(mutex);
    const auto found = objects.find(key);
    if (found == objects.end())
      return std::nullopt;
    ++hits;
    return found->second;
  }
  void store(const std::string &key, const std::string &object) override {
    std::lock_guard lock(mutex);
    objects[key] = object;
  }
  std::size_t hitCount() {
    std::lock_guard lock(mutex);
    return hits;
  }
  bool removeOne() {
    std::lock_guard lock(mutex);
    hits = 0;
    if (objects.size() < 2)
      return false;
    objects.erase(objects.begin());
    return true;
  }

private:
  std::mutex mutex;
  std::map<std::string, std::string> objects;
  std::size_t hits = 0;
};
} // namespace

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
                        bool optimized = false, unsigned threads = 2,
                        LlvmCodegenUnitCache *cache = nullptr,
                        bool incremental = false, bool package = false) {
    LlvmPackageCode consumer;
    LlvmBackendOptions options;
    options.materialization = capture;
    if (package)
      options.packageCode = &consumer;
    options.codegen.units = partitioned ? 2 : 1;
    options.codegen.threads = partitioned ? threads : 1;
    options.unitCache = cache;
    options.codegen.incremental = partitioned && (optimized || incremental);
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
  if (capture.pendingNativeRequirements.size() != observed.objects.size())
    return 30;
  auto excluded = capture;
  emit(&excluded, true, false, 2, nullptr, false, true);
  if (excluded.complete || !excluded.objectDigests.empty() ||
      !excluded.definitions.empty() ||
      !excluded.pendingNativeRequirements.empty())
    return 21;
  // Coordinator merge order follows returned object order, never worker
  // scheduling. Cached object bytes alone cannot restore an owner observation.
  for (const int profile : {0, 1, 2}) {
    const bool optimized = profile == 2;
    const bool incremental = profile == 1;
    MaterializationCache cache;
    LlvmMaterialization parallel, serial, restored, mixed;
    const auto parallelArtifact =
        emit(&parallel, true, optimized, 2, &cache, incremental);
    const auto serialArtifact =
        emit(&serial, true, optimized, 1, nullptr, incremental);
    if (!parallel.complete || !serial.complete || parallel != serial ||
        parallelArtifact.objects != serialArtifact.objects)
      return 7;
    if (parallel.pendingNativeRequirements.size() !=
        parallelArtifact.objects.size())
      return 31;
    for (const auto &definition : parallel.definitions)
      if (definition.objectIndex >= parallelArtifact.objects.size())
        return 9;
    if (parallelArtifact.objects.size() != 2 ||
        parallel.objectDigests.size() != 2 ||
        emit(nullptr, true, optimized, 2, nullptr, incremental).objects !=
            parallelArtifact.objects)
      return 22;
    for (size_t i = 0; i < 2; ++i)
      if (driver::compiled_module::hash(parallelArtifact.objects[i]) !=
          parallel.objectDigests[i])
        return 23;
    bool entrySeen = false, functionSeen = false, generatedSeen = false;
    for (const auto &definition : parallel.definitions) {
      if (definition.body) {
        entrySeen |= definition.body->kind == MirBodyKind::HostedStartup;
        functionSeen |= definition.body->kind == MirBodyKind::Function;
      }
      if (definition.symbol.starts_with("generated.unowned")) {
        if (definition.body)
          return 24;
        generatedSeen = true;
      }
    }
    if (!entrySeen || !functionSeen || !generatedSeen)
      return 25 + profile;
    const auto restoredArtifact =
        emit(&restored, true, optimized, 2, &cache, incremental);
    if (restored.pendingNativeRequirements !=
        parallel.pendingNativeRequirements)
      return 32;
    if (!cache.hitCount() || restored.complete ||
        !restored.definitions.empty() ||
        restoredArtifact.objects != parallelArtifact.objects)
      return 10;
    if (!cache.removeOne())
      return 11;
    const auto mixedArtifact =
        emit(&mixed, true, optimized, 2, &cache, incremental);
    if (mixed.pendingNativeRequirements != parallel.pendingNativeRequirements)
      return 33;
    if (!cache.hitCount() || mixed.complete ||
        mixedArtifact.objects != parallelArtifact.objects)
      return 12;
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

// Force two known homes independently of the worker scheduling order.
GTI_UNIT_TEST(application_native_materialization_homes) {
  using namespace lang;
  using namespace lang::native_llvm;
  llvm::LLVMContext context;
  llvm::Module module("known-homes", context);
  const auto target = TargetInfo::host();
  LlvmBackendOptions options{.codegen = {.units = 2, .threads = 2}};
  LlvmMaterialization capture;
  options.materialization = &capture;
  const auto machine = makeMachine(target, options);
  module.setDataLayout(machine->createDataLayout());
  module.setTargetTriple(machine->getTargetTriple());
  const auto make = [&](const char *name) {
    auto *fn = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false),
        llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::IRBuilder<> ir(llvm::BasicBlock::Create(context, "entry", fn));
    ir.CreateRetVoid();
    return fn;
  };
  const auto *second = make("first_written");
  const auto *first = make("last_written");
  const auto artifact = emitObjectUnits(
      module, target, options, {},
      [&](const llvm::Function &fn) { return &fn == second ? 1u : 0u; },
      [&](const llvm::Function &fn) -> std::optional<MirBodyAddress> {
        if (&fn != first && &fn != second)
          return std::nullopt;
        return MirBodyAddress{MirBodyKind::Function, &fn == first ? 77u : 88u};
      });
  if (!capture.complete || capture.definitions.size() != 2 ||
      artifact.objects.size() != 2)
    return 1;
  const auto &a = capture.definitions[0];
  const auto &b = capture.definitions[1];
  if (a.objectIndex != 0 || a.symbol != "last_written" || !a.body ||
      a.body->owner != 77 || b.objectIndex != 1 ||
      b.symbol != "first_written" || !b.body || b.body->owner != 88)
    return 2;
  return 0;
}
