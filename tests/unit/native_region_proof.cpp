// Native proof issuance is private, exact, and independent of compatibility
// MIR.
#include "gti/native_region_proof.h"
#include "gti/frontend.h"
#include "gti/lowered_program_builder.h"
#include "gti/optimizer.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <type_traits>

static_assert(!std::is_default_constructible_v<lang::NativeRegionProof>);
static_assert(
    !std::is_constructible_v<
        lang::NativeRegionProof, lang::MirSource,
        std::vector<std::pair<lang::MirBodyAddress, lang::RegionRelations>>>);

namespace {
// A change of the optimizer's own output is an error of the compiler. It is
// looked for where the compiler checks itself, with either borrow checker.
struct Validated {
  bool previous = lang::loweredProgramSealValidation();
  Validated() { lang::setLoweredProgramSealValidation(true); }
  ~Validated() { lang::setLoweredProgramSealValidation(previous); }
};
} // namespace

GTI_UNIT_TEST(native_region_proof) {
  gti_unit::useEarlierBorrowCheck("both checks, chosen by its own options");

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
      "int grouped() { return (((0))); } "
      "int main() { int x=1; return pick(x)-1+grouped(); }";
  FrontendOptions options;
  options.borrowCheck.require = true;
  options.retainNativeProof = true;
  options.retainApplicationBodies = true;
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

  for (const auto &[body, row] : proof->relations())
    if (body.kind == MirBodyKind::Function ||
        body.kind == MirBodyKind::Constructor ||
        body.kind == MirBodyKind::Destructor) {
      const auto *stored = frontend.mir.regionRelations(body);
      require(stored && *stored == row,
              "frozen MIR omitted a final native relation");
    }
  require(bool(frontend.qualifiedRegions),
          "missing observation-report control");
  if (frontend.qualifiedRegions) {
    auto observation = *frontend.qualifiedRegions;
    for (auto &body : observation.bodies)
      body.row.lends = !body.row.lends;
    (void)recordRegionRows(frontend, observation, false,
                           RegionRecordMode::Store, false);
    require(frontend.mir == proof->sourceMir(),
            "an observation report overwrote certified compatibility rows");
  }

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

  const char *validation = std::getenv("GTI_COMPILER_VALIDATION");
  const std::string savedValidation = validation ? validation : "";
  const bool hadValidation = validation != nullptr;
  setenv("GTI_COMPILER_VALIDATION", "0", 1);
  const LoweredProgramVerifiedInputs claimedChecks{true, true, true};
  auto lowered = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, optimized.sourceMir(),
      optimized.mir, optimized.report.transformations, TargetInfo::host(),
      claimedChecks, proof);
  require(lowered.valid(), "valid native lineage did not reach lowering");
  if (lowered.program) {
    require(verifyLoweredProgram(*lowered.program).empty(),
            "valid native lowered contents failed validation");
    auto &mir = const_cast<MirProgram &>(lowered.program->mir());
    findMirBody(mir, address)->blocks.clear();
    const Validated validated;
    const auto errors = verifyLoweredProgram(*lowered.program);
    require(std::ranges::any_of(errors,
                                [](const auto &e) {
                                  return e.detail.find(
                                             "native proof lineage failed") !=
                                         std::string::npos;
                                }),
            "mutated native output escaped mandatory lineage verification");
  }
  auto wrongSource = proof->sourceMir();
  findMirBody(wrongSource, address)->blocks.clear();
  auto wrongPair = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir, wrongSource,
      optimized.mir, optimized.report.transformations, TargetInfo::host(),
      claimedChecks, proof);
  require(!wrongPair.valid() &&
              std::ranges::any_of(wrongPair.issues,
                                  [](const auto &e) {
                                    return e.detail.find(
                                               "native proof does not match") !=
                                           std::string::npos;
                                  }),
          "caller verification flags admitted a different source");
  auto optimizedO3 =
      OptimizationPipeline().run({.hir = frontend.hir,
                                  .mir = proof->sourceMir(),
                                  .level = OptimizationLevel::O3,
                                  .options = {.verifyMir = false},
                                  .nativeProof = proof});
  require(optimizedO3.valid(), "valid O3 native optimization failed");
  auto loweredO3 = LoweredProgramBuilder().build(
      frontend.program, frontend.semantics, frontend.hir,
      optimizedO3.sourceMir(), optimizedO3.mir,
      optimizedO3.report.transformations, TargetInfo::host(), claimedChecks,
      proof);
  require(loweredO3.valid(), "canonical O3 native rewrites did not replay");
  require(!optimizedO3.report.transformations.empty(),
          "O3 control exercised no actual canonical rewrites");
  auto changedRow = optimized.mir;
  require(!proof->relations().empty(), "no relation to mutate");
  if (!proof->relations().empty()) {
    auto [body, row] = proof->relations().front();
    row.lends = !row.lends;
    changedRow.recordRegionRelations(body, row);
    require(verifyMirProgram(changedRow).valid(),
            "row mutation did not remain structurally valid");
    const Validated validated;
    auto changed = LoweredProgramBuilder().build(
        frontend.program, frontend.semantics, frontend.hir,
        optimized.sourceMir(), changedRow, optimized.report.transformations,
        TargetInfo::host(), claimedChecks, proof);
    require(!changed.valid() &&
                std::ranges::any_of(
                    changed.issues,
                    [](const auto &e) {
                      return e.detail.find("native proof lineage failed") !=
                             std::string::npos;
                    }),
            "valid but unrecorded native row edit escaped replay");
  }
  std::vector<LoweredProgramIssue> admissionIssues;
  auto admitted = loweredO3.program
                      ? verifiedLoweredProgram(std::move(*loweredO3.program),
                                               admissionIssues)
                      : std::optional<VerifiedLoweredProgram>{};
  require(admitted.has_value() && admissionIssues.empty(),
          "valid native output did not receive immutable admission");
  auto forgedRecords = optimized.report.transformations;
  forgedRecords.push_back({});
  {
    const Validated validated;
    auto forged = LoweredProgramBuilder().build(
        frontend.program, frontend.semantics, frontend.hir,
        optimized.sourceMir(), optimized.mir, forgedRecords, TargetInfo::host(),
        claimedChecks, proof);
    require(!forged.valid(),
            "caller flags admitted forged native rewrite records");
  }
  if (hadValidation)
    setenv("GTI_COMPILER_VALIDATION", savedValidation.c_str(), 1);
  else
    unsetenv("GTI_COMPILER_VALIDATION");

  options.retainNativeProof = false;
  auto diagnostic = Frontend(options).analyze("native.gti", source);
  require(diagnostic.canGenerateCode() && !diagnostic.nativeRegionProof(),
          "diagnostic-only checking published source authority");
  options.retainNativeProof = true;
  options.borrowCheck.require = false;
  auto legacy = Frontend(options).analyze("native.gti", source);
  require(legacy.canGenerateCode() && !legacy.nativeRegionProof(),
          "retention alone minted a proof without required native checking");
  options.borrowCheck.require = true;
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
  // Under the native judgment, an analysis for an observer alone runs, and
  // nothing can be built from it. One that is also compiled is refused.
  for (bool observerOnly : {true, false}) {
    FrontendOptions inspecting = options;
    inspecting.borrowCheck.enforce = true;
    inspecting.inspectionOnly = observerOnly;
    bool called = false;
    inspecting.inspectMir = [&](RegionSchemeProvider &, const HirProgram &,
                                const MirProgram &) { called = true; };
    const auto observed = Frontend(inspecting).analyze("native.gti", source);
    require(called == observerOnly && !observed.nativeRegionProof() &&
                !observed.canGenerateCode(),
            "an observed native analysis has the wrong authority");
    require(observed.mirValid == observerOnly,
            "an observer of a compiled native analysis was not refused");
  }
  const std::string unsupportedSource =
      "import std.memory;\n"
      "struct Writer { mut int& value; Writer(mut int& to) : value(to) {} };\n"
      "unsafe mut Writer& relay(mut std::erased_object& object) {\n"
      "  unsafe {\n"
      "    mut Writer& found = std::restore_mut<Writer>(object);\n"
      "    return found;\n"
      "  }\n"
      "}\n"
      "int main() { return 0; }";
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  auto supportedByLegacy =
      Frontend().analyze("unjudged.gti", unsupportedSource,
                         {library / "prelude.gti"}, {}, {library});
  require(supportedByLegacy.canGenerateCode(),
          "native-only refusal control does not pass legacy checking");
  auto unsupported =
      Frontend(options).analyze("unjudged.gti", unsupportedSource,
                                {library / "prelude.gti"}, {}, {library});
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
  optimizedO3 = {};
  lowered = {};
  loweredO3 = {};
  proof.reset();
  if (admitted) {
    setenv("GTI_COMPILER_VALIDATION", "0", 1);
    require(verifyLoweredProgram(admitted->program()).empty(),
            "detached native admission lost its proof owner or records");
    if (hadValidation)
      setenv("GTI_COMPILER_VALIDATION", savedValidation.c_str(), 1);
    else
      unsetenv("GTI_COMPILER_VALIDATION");
  }
  return failures;
}

// Which locals a debugger can read is asked of the program that the proof
// covers. The same question without the proof stays refused.
GTI_UNIT_TEST(native_debug_availability_needs_the_proof) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool value, const char *why) {
    if (!value) {
      std::cerr << why << '\n';
      ++failures;
    }
  };
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  auto frontend = Frontend(options).analyze(
      "native_debug.gti", "int main() { int x = 1; int y = x; return y - 1; }");
  for (const auto &d : frontend.diagnostics)
    std::cerr << d.code << ": " << d.message << '\n';
  const auto proof = frontend.nativeRegionProof();
  require(bool(proof), "the program has no proof");
  if (!proof)
    return failures;
  const MirProgram &mir = proof->sourceMir();
  require(mir.requiresNativeBorrowProof(), "the program needs no proof");
  std::size_t asked = 0;
  for (const auto &function : mir.functionInstances()) {
    const MirBodyAddress address{MirBodyKind::Function, function.id};
    const auto *body = findMirBody(mir, address);
    if (!body || !body->sourceDebug.tables ||
        body->sourceDebug.tables->locals.empty() || body->blocks.empty())
      continue;
    ++asked;
    const std::vector<MirDebugAvailabilityRequest> requests{
        {body->sourceDebug.tables->locals.front().declaration.id,
         {body->blocks.front().id, 0, false}}};
    require(proof->queryDebugAvailability(mir, address, requests)
                .verification.valid(),
            "the proof does not answer the question");
    require(
        proof->queryDebugAvailability(mir, address, {}).verification.valid(),
        "the proof does not answer an empty question");
    require(
        !queryMirDebugAvailability(mir, address, requests).verification.valid(),
        "the question was answered without the proof");
    require(!queryMirDebugAvailability(mir, address, {}).verification.valid(),
            "an empty question was answered without the proof");
  }
  require(asked != 0, "no body has a local to ask about");
  return failures;
}

// The loans that lowering notes for the earlier walk may not fit together where
// the types accept a body. A debugger still reads its locals, except the ones
// that are lent at the time.
GTI_UNIT_TEST(native_debug_availability_without_fitting_loans) {
  using namespace lang;
  FrontendOptions options;
  options.borrowCheck.enforce = true;
  options.sourceDebugProfile = SourceDebugProfile::LexicalV1;
  auto frontend = Frontend(options).analyze("native_debug_loans.gti", R"(
enum class Slot { none, held(int& value) };
int read(Slot& slot) {
  switch (slot) {
    case Slot::none: return 100;
    case Slot::held(auto& value): return value;
  }
}
void add(mut int& n) { n = n + 1; }
int main() {
  int number = 7;
  mut int lent = 3;
  mut int& alias = lent;
  add(alias);
  Slot slot = Slot::held(number);
  auto call = [&slot]() -> int { return read(slot); };
  return call() + lent - 11;
}
)");
  for (const auto &d : frontend.diagnostics)
    std::cerr << d.code << ": " << d.message << '\n';
  const auto proof = frontend.nativeRegionProof();
  if (!proof) {
    std::cerr << "the program has no proof\n";
    return 1;
  }
  const MirProgram &mir = proof->sourceMir();
  std::size_t readable = 0;
  std::size_t unavailable = 0;
  std::size_t shared = 0;
  for (const auto &function : mir.functionInstances()) {
    const MirBodyAddress address{MirBodyKind::Function, function.id};
    const auto *body = findMirBody(mir, address);
    if (!body || !body->sourceDebug.tables)
      continue;
    for (const auto &local : body->sourceDebug.tables->locals) {
      const auto &name = local.declaration.name;
      if (name != "lent" && name != "number")
        continue;
      std::vector<MirDebugAvailabilityRequest> requests;
      for (const auto &block : body->blocks)
        for (const auto &instruction : block.instructions)
          if (!instruction.tombstone)
            requests.push_back(
                {local.declaration.id, {block.id, instruction.id, true}});
      const auto answer = proof->queryDebugAvailability(mir, address, requests);
      if (!answer.verification.valid()) {
        std::cerr << "the proof does not answer for '" << name << "'\n";
        return 1;
      }
      bool started = false;
      for (const auto &fact : answer.requested) {
        const bool reads =
            fact.readability == MirDebugReadability::DefinitelyReadable;
        started = started || reads;
        if (name == "number")
          shared += reads;
        else if (reads)
          ++readable;
        else if (started && fact.reason == MirDebugAvailabilityReason::Inactive)
          ++unavailable;
      }
    }
  }
  if (readable != 0 && unavailable != 0 && shared != 0)
    return 0;
  std::cerr << "readable " << readable << ", unavailable " << unavailable
            << ", shared " << shared << '\n';
  return 1;
}
