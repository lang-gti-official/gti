// A fresh native judgment, not the provisional context, authorizes execution.
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/native_region_proof.h"
#include "gti/optimizer.h"
#include "unit_test.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

GTI_UNIT_TEST(native_caller_store_admission) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  const auto root =
      std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
  const auto library = root / "stdlib";
  const auto source = [&](const std::string &path) {
    std::ifstream file(root / path);
    return std::string(std::istreambuf_iterator<char>(file), {});
  };
  FrontendOptions options;
  options.nativeBorrowCheck = true;
  options.retainApplicationBodies = true;
  for (const auto path :
       {"scripts/debug/borrow_reports/gaps/i1202_kept_bare_name_ok.gti",
        "tests/project/native_borrow_text/live.gti"}) {
    auto caseOptions = options;
    const bool textCase = std::string_view(path).starts_with("tests/project/");
    // Match executable reachability for text; full unfiltered graph coverage is
    // separately required to fail closed below while its gaps remain.
    caseOptions.retainApplicationBodies = !textCase;
    caseOptions.lowerReachableOnly = textCase;
    caseOptions.lowerLibraryReachableOnly = textCase;
    auto code = source(path);
    require(!code.empty(), "missing native caller-store source fixture");
    auto legacy = Frontend().analyze("kept.gti", code,
                                     {library / "prelude.gti"}, {}, {library});
    require(!legacy.canGenerateCode(),
            "positive no longer exercises legacy refusal");
    auto native = Frontend(caseOptions)
                      .analyze("kept.gti", code, {library / "prelude.gti"}, {},
                               {library});
    for (const auto &diagnostic : native.diagnostics)
      std::cerr << diagnostic.code << ": " << diagnostic.message << '\n';
    if (textCase) {
      auto unfiltered = Frontend(options).analyze(
          "unfiltered.gti", code, {library / "prelude.gti"}, {}, {library});
      require(
          !unfiltered.canGenerateCode() && !unfiltered.nativeRegionProof() &&
              std::any_of(unfiltered.diagnostics.begin(),
                          unfiltered.diagnostics.end(),
                          [](const auto &d) { return d.code == "GTI-S2145"; }),
          "unproven unfiltered bodies gained native authority");
    }
    auto proof = native.nativeRegionProof();
    require(
        native.canGenerateCode() && proof &&
            native.mir.requiresNativeBorrowProof(),
        "complete native proof did not admit the safe caller-store program");
    if (!proof)
      return failures;
    require(!verifyMirProgram(native.mir).valid(),
            "native acceptance became an ordinary legacy proof");
    require(!OptimizationPipeline()
                 .run({.hir = native.hir,
                       .mir = native.mir,
                       .options = {.verifyMir = false}})
                 .valid(),
            "native source was admitted without its retained proof");

    const char *validation = std::getenv("GTI_COMPILER_VALIDATION");
    const bool hadValidation = validation;
    const std::string savedValidation = validation ? validation : "";
    setenv("GTI_COMPILER_VALIDATION", "0", 1);
    for (const auto level : {OptimizationLevel::O0, OptimizationLevel::O3}) {
      auto optimized =
          OptimizationPipeline().run({.hir = native.hir,
                                      .mir = native.mir,
                                      .level = level,
                                      .options = {.verifyMir = false},
                                      .nativeProof = proof});
      for (const auto &e : optimized.report.inputVerification.errors)
        std::cerr << "input: " << e.message << '\n';
      for (const auto &e : optimized.report.outputVerification.errors)
        std::cerr << "output: " << e.message << '\n';
      require(optimized.valid(), "native optimization failed");
      if (!optimized.valid())
        continue;
      auto lowered = LoweredProgramBuilder().build(
          native.program, native.semantics, native.hir, optimized.sourceMir(),
          optimized.mir, optimized.report.transformations, TargetInfo::host(),
          {true, true, true}, proof);
      for (const auto &issue : lowered.issues)
        std::cerr << "lowered: " << issue.detail << '\n';
      require(lowered.valid(), "native source did not reach lowered admission");
      if (lowered.program) {
        std::vector<LoweredProgramIssue> issues;
        require(
            bool(verifiedLoweredProgram(std::move(*lowered.program), issues)),
            "immutable native admission failed");
      }
      auto forged = optimized.report.transformations;
      forged.push_back({});
      require(!proof->verifyOptimized(optimized.mir, forged).valid(),
              "native proof accepted forged rewrite provenance");
    }
    if (hadValidation)
      setenv("GTI_COMPILER_VALIDATION", savedValidation.c_str(), 1);
    else
      unsetenv("GTI_COMPILER_VALIDATION");
  }
  for (const auto path :
       {"scripts/debug/borrow_reports/gaps/"
        "i1202_kept_in_nested_list_owner_dies.gti",
        "tests/ui/borrow/reports/i1202_kept_two_lifetimes.gti"}) {
    auto bad = Frontend(options).analyze(
        "bad.gti", source(path), {library / "prelude.gti"}, {}, {library});
    require(!bad.canGenerateCode() && !bad.nativeRegionProof(),
            "native admission accepted an expired or incompatible owner");
  }
  options.retainApplicationBodies = false;
  auto hidden =
      Frontend(options).analyze("hidden.gti", R"gti(
import std.vector;
class View<lifetime a>{public:int&<a> at;View(int&<a>x):at(x){}};
void unused(mut std::vector<View<_>>&out) {
  int localOwner=7;
  out.push_back(View<_>(localOwner));
}
int main(){return 0;}
)gti",
                                {library / "prelude.gti"}, {}, {library});
  require(!hidden.canGenerateCode() && !hidden.nativeRegionProof() &&
              hidden.mirBorrowRejected,
          "trimming an uncalled unsafe helper erased its native rejection");
  for (bool mirObserver : {false, true}) {
    if (mirObserver)
      options.inspectMir = [](RegionSchemeProvider &, const HirProgram &,
                              const MirProgram &) {};
    else
      options.inspectSemantics = [](SemanticVisitor &, const FrontendResult &) {
      };
    auto observed =
        Frontend(options).analyze("observed.gti", "int main(){return 0;}");
    require(!observed.canGenerateCode() && !observed.nativeRegionProof(),
            "mutable observer transaction gained native authority");
    options.inspectMir = {};
    options.inspectSemantics = {};
  }
  return failures;
}
