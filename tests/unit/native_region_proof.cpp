// Native proof issuance is private, exact, and independent of compatibility
// MIR.
#include "gti/native_region_proof.h"
#include "gti/frontend.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <iostream>
#include <memory>
#include <type_traits>

static_assert(!std::is_default_constructible_v<lang::NativeRegionProof>);
static_assert(
    !std::is_constructible_v<
        lang::NativeRegionProof, lang::MirSource,
        std::vector<std::pair<lang::MirBodyAddress, lang::RegionRelations>>>);

GTI_UNIT_TEST(native_region_proof) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool value, const char *why) {
    if (!value) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  const std::string source =
      "int&<a> pick<lifetime a>(int&<a> x) { return x; } "
      "T unused<T>(T x) { return x; } "
      "int main() { int x=1; return pick(x)-1; }";
  FrontendOptions options;
  options.requireRegions = true;
  options.retainNativeProof = true;
  auto frontend = Frontend(options).analyze("native.gti", source);
  for (const auto &d : frontend.diagnostics)
    std::cerr << d.code << ": " << d.message << '\n';
  auto proof = frontend.nativeRegionProof();
  require(frontend.canGenerateCode() && bool(proof),
          "safe concrete instance with an unused generic has no proof");
  if (!proof)
    return failures;
  require(proof->sourceMir() == frontend.mir &&
              proof->sourceMir().functionInstances().data() !=
                  frontend.mir.functionInstances().data(),
          "certified source is not an independent exact snapshot");
  require(!proof->relations().empty(), "final native relations were lost");

  const auto *workingAllocation = frontend.mir.functionInstances().data();
  const auto *sourceAllocation = proof->sourceMir().functionInstances().data();
  auto optimized = OptimizationPipeline().run({.hir = frontend.hir,
                                               .mir = std::move(frontend.mir),
                                               .nativeProof = proof});
  require(optimized.valid() && optimized.nativeRegionProof() == proof,
          "optimizer did not retain the private proof");
  require(optimized.sourceMir().functionInstances().data() ==
                  sourceAllocation &&
              optimized.mir.functionInstances().data() == workingAllocation,
          "adoption copied either source or working MIR");

  auto changed = proof->sourceMir();
  const auto address = MirBodyAddress{MirBodyKind::Function,
                                      changed.functionInstances().front().id};
  findMirBody(changed, address)->blocks.clear();
  auto refused = OptimizationPipeline().run({.hir = frontend.hir,
                                             .mir = std::move(changed),
                                             .options = {.verifyMir = false},
                                             .nativeProof = proof});
  require(!refused.valid() && !refused.nativeRegionProof() &&
              !refused.report.inputVerification.errors.empty(),
          "mismatched source adopted proof with validation disabled");

  options.retainNativeProof = false;
  auto diagnostic = Frontend(options).analyze("native.gti", source);
  require(diagnostic.canGenerateCode() && !diagnostic.nativeRegionProof(),
          "diagnostic-only checking published source authority");
  options.retainNativeProof = true;
  options.requireRegions = false;
  auto legacy = Frontend(options).analyze("native.gti", source);
  require(legacy.canGenerateCode() && !legacy.nativeRegionProof(),
          "retention alone minted a proof without required native checking");
  options.requireRegions = true;
  auto unsafe = Frontend(options).analyze(
      "unsafe.gti",
      "int& bad() { int x=1; return x; } int main(){ return bad(); }");
  require(!unsafe.canGenerateCode() && !unsafe.nativeRegionProof(),
          "a rejected program published a native proof");
  for (bool mirObserver : {false, true}) {
    bool called = false;
    if (mirObserver)
      options.inspectMir = [&](RegionSchemeProvider &, const HirProgram &,
                               const MirProgram &) { called = true; };
    else
      options.inspectSemantics = [&](SemanticVisitor &,
                                     const FrontendResult &) { called = true; };
    auto observed = Frontend(options).analyze("native.gti", source);
    require(observed.canGenerateCode() && called &&
                !observed.nativeRegionProof(),
            "observer transaction minted proof or skipped requested callback");
    options.inspectMir = {};
    options.inspectSemantics = {};
  }
  const std::string unsupportedSource =
      "import std.async; async int main() { return 0; }";
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  auto supportedByLegacy = Frontend().analyze(
      "async.gti", unsupportedSource, {library / "prelude.gti"}, {}, {library});
  require(supportedByLegacy.canGenerateCode(),
          "native-only refusal control does not pass legacy checking");
  auto unsupported = Frontend(options).analyze(
      "async.gti", unsupportedSource, {library / "prelude.gti"}, {}, {library});
  require(!unsupported.canGenerateCode() && !unsupported.nativeRegionProof() &&
              std::ranges::any_of(
                  unsupported.diagnostics,
                  [](const auto &d) { return d.code == "GTI-S2145"; }),
          "unsupported native body acquired a proof or lost its diagnostic");
  std::atomic<bool> cancelled{true};
  options.cancellation = &cancelled;
  auto stopped = Frontend(options).analyze("native.gti", source);
  require(!stopped.nativeRegionProof(), "cancelled analysis published a proof");

  frontend = {};
  optimized = {};
  require(proof->sourceMir().functionInstances().data() == sourceAllocation &&
              !proof->relations().empty(),
          "proof did not retain source after frontend and optimizer release");
  return failures;
}
