// Every host compatibility fact participates, independent of installation path.
#include "../../src/driver/procedural_identity.h"
#include "../../src/compiler/mir_staged_program_codec.h"
#include "gti/frontend.h"
#include "gti/mir_verification_cache.h"
#include "unit_test.h"
#include <unistd.h>

GTI_UNIT_TEST_OWN_ENGINE(procedural_identity) {
  gti_unit::useEarlierBorrowCheck(
      "the evaluation of constants, which comes before the native proof");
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
  // Request parser fingerprints without installing a global native driver.
  struct EmptyStore final : StagedMacroStore {
    std::optional<std::string> read(std::string_view) const override {
      return std::nullopt;
    }
    void write(std::string_view, std::string_view) const override {}
  };
  options.mirVerificationCache = std::make_shared<MirVerificationCache>();
  options.mirVerificationCache->setStagedMacroStore(
      std::make_shared<EmptyStore>());
  auto parsed = Frontend(options).analyze(
      root / "tests/project/verified_macro_unit/main.gti", std::nullopt,
      {stdlib / "prelude.gti"}, {}, {stdlib});
  require(parsed.semanticValid);
  graph = parsed.sourceGraph;
  const auto fresh = inputs(target);
  // The lifetime checker judges every body again and drops the cache. Without
  // fingerprints there are no inputs, so no kept producer can match.
  const bool judgedAgain =
      options.borrowCheck.require || options.borrowCheck.enforce;
  require(fresh.empty() == judgedAgain);
  const auto dependency = graph.sourceUnitForPath(
      (root / "tests/project/verified_macro_unit/library.gti").string());
  require(dependency != 0);
  // Main 65bfcf66a removed SourceUnit::verifiedProjectBodies, the runtime
  // scheduling flag this step used to set; producer inputs never read it.
  if (inputs(target) != fresh)
    throw std::runtime_error("producer inputs are not stable");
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
  changed([](auto &e) { e.linker += "x"; });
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
  // Another file at the compiler's path is not the compiler running here.
  std::string error;
  const std::filesystem::path self = env->backend.compilerExecutable;
  const auto other = std::filesystem::temp_directory_path() /
                     ("gti-identity-" + std::to_string(::getpid()));
  std::filesystem::copy_file(self, other);
  const auto same = lang::driver::digestFile(other, error);
  const auto refused = lang::driver::digestRunningImage(other, error);
  std::filesystem::remove(other);
  require(same == env->image && !refused);
  return 0;
}

// Either kind of developer directory a macOS link may be pointed at. Only the
// layout is made up here: nothing is linked.
GTI_UNIT_TEST(procedural_linker_paths) {
  namespace fs = std::filesystem;
  using lang::driver::MacLinkerPaths;
  const auto root =
      fs::temp_directory_path() / ("gti-tools-" + std::to_string(::getpid()));
  const auto check = [](const fs::path &developer, const fs::path &tools,
                        const fs::path &sdk) {
    const auto paths = MacLinkerPaths::in(developer);
    if (paths.linker != tools / "bin/ld" ||
        paths.tapi != tools / "lib/libtapi.dylib" ||
        paths.codeDirectory != tools / "lib/libcodedirectory.dylib" ||
        paths.sdk != sdk || paths.system != sdk / "usr/lib/libSystem.tbd")
      std::abort();
  };
  const auto commandLine = root / "CommandLineTools";
  fs::create_directories(commandLine / "usr/bin");
  fs::create_directories(commandLine / "SDKs/MacOSX.sdk");
  check(commandLine, commandLine / "usr", commandLine / "SDKs/MacOSX.sdk");
  // A full Xcode has a usr directory of its own, without the linker.
  const auto xcode = root / "Xcode.app/Contents/Developer";
  const auto toolchain = xcode / "Toolchains/XcodeDefault.xctoolchain/usr";
  fs::create_directories(xcode / "usr/bin");
  fs::create_directories(toolchain / "bin");
  check(xcode, toolchain,
        xcode / "Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk");
  fs::remove_all(root);
  return 0;
}
