// Every host compatibility fact participates, independent of installation path.
#include "../../src/driver/procedural_identity.h"
#include "../../src/compiler/mir_staged_program_codec.h"
#include "gti/frontend.h"
#include "unit_test.h"

GTI_UNIT_TEST(procedural_identity) {
  using namespace lang;
  using namespace lang::driver::worker;
  auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  auto stdlib = root / "stdlib";
  std::shared_ptr<const VerifiedMacroUnit> unit;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Semantics;
  options.onMacroUnit = [&](auto verified) { unit = std::move(verified); };
  auto result = Frontend(options).analyze(
      root / "tests/project/verified_macro_unit/main.gti", std::nullopt,
      {stdlib / "prelude.gti"}, {}, {stdlib});
  require(result.semanticValid && unit);
  // Isolate pre-staging inputs from the native library key. The ordinary
  // interpreter never fingerprints these source units for the AOT driver.
  SourceGraph graph;
  const auto inputs = [&](const TargetInfo &target,
                          std::vector<FunctionId> pending = {},
                          size_t depth = 1) {
    return mir_detail::StagedProgramCodec::producerInputs(
        graph, result.sources, target, nullptr, graph.entryUnit(),
        unit->syntaxTypes(), std::move(pending), depth);
  };
  auto target = TargetInfo::host();
  const auto baseline = inputs(target);
  require(!baseline.empty());
  require(inputs(target, {1, 2}) == inputs(target, {2, 1}));
  require(inputs(target, {1}) != inputs(target, {2}));
  require(inputs(target, {}, 2) != baseline);
  auto changedTarget = target;
  changedTarget.dataLayout = TargetDataLayout::unsupported();
  require(inputs(changedTarget) != baseline);
  changedTarget = target;
  changedTarget.arch += "x";
  require(inputs(changedTarget) != baseline);
  changedTarget = target;
  ++changedTarget.build.optimization;
  require(inputs(changedTarget) != baseline);
  graph = result.sourceGraph;
  require(inputs(target).empty());
  const auto plan = ProceduralLowering::macro(unit);
  const auto env = currentLibraryEnvironment();
  require(env.has_value());
  const auto original = libraryIdentity(plan, *env);
  require(original && original->size() == 64 &&
          original == libraryIdentity(plan));
  auto changed = [&](auto mutate) {
    auto copy = *env;
    mutate(copy);
    const auto other = libraryIdentity(plan, copy);
    require(other && other != original);
  };
  for (auto member :
       {&LlvmBackendIdentity::schema, &LlvmBackendIdentity::llvmVersion,
        &LlvmBackendIdentity::triple, &LlvmBackendIdentity::dataLayout,
        &LlvmBackendIdentity::cpu, &LlvmBackendIdentity::tuneCpu,
        &LlvmBackendIdentity::features, &LlvmBackendIdentity::partitioner,
        &LlvmBackendIdentity::instrumentation})
    changed([&](auto &e) { (e.backend.*member) += "x"; });
  for (auto member :
       {&LlvmBackendIdentity::privateAbi, &LlvmBackendIdentity::relocation,
        &LlvmBackendIdentity::codeModel,
        &LlvmBackendIdentity::codegenOptimization})
    changed([&](auto &e) { ++(e.backend.*member); });
  changed([](auto &e) { ++e.backend.codegenUnits; });
  changed([](auto &e) { e.backend.debugInfo = !e.backend.debugInfo; });
  changed([](auto &e) { ++e.wire; });
  changed([](auto &e) { ++e.entry; });
  changed([](auto &e) { ++e.image.size; });
  changed([](auto &e) {
    e.image.hash.front() = e.image.hash.front() == '0' ? '1' : '0';
  });
  auto copy = *env;
  copy.backend.compilerExecutable = "/elsewhere/gti";
  require(libraryIdentity(plan, copy) == original);
  copy.image.hash.front() = 'Z';
  require(!libraryIdentity(plan, copy));
  copy = *env;
  copy.backend.triple.clear();
  require(!libraryIdentity(plan, copy));
  return 0;
}
