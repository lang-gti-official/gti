// Provisional native verification cannot mint ordinary execution receipts.
#include "../../src/compiler/mir_carrier_flow.h"
#include "../../src/compiler/mir_native_verification.h"
#include "../../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/optimizer.h"
#include "gti/region_check.h"
#include "unit_test.h"

#include <algorithm>
#include <filesystem>
#include <future>
#include <iostream>
#include <type_traits>

namespace lang {
struct MirNativeVerificationTestAccess {
  static MirLoweringResult lower(const FrontendResult &source) {
    const mir_detail::NativeBorrowVerification native;
    MirLowerer lowerer;
    lowerer.nativeVerification = &native;
    lowerer.functionJobs = 4;
    return lowerer.lower(source.hir, source.failureMetadata);
  }
  static MirVerificationResult mismatchedAnalysis(const MirProgram &program,
                                                  const MirProgram &other) {
    const mir_detail::NativeBorrowVerification native;
    MirCarrierAnalysis analysis(other);
    for (const auto address : enumerateMirBodyAddresses(program))
      if (const auto *body = findMirBody(program, address))
        return mir_detail::verifyMirBodyWithContext(
            *body, address.owner, &program, &analysis, nullptr, &native);
    return {};
  }
  static MirVerificationResult check(const MirProgram &program) {
    const mir_detail::NativeBorrowVerification native;
    return mir_detail::verifyMirProgramWithVerifiedBodies(program, nullptr,
                                                          nullptr, &native);
  }
};
} // namespace lang
static_assert(!std::is_default_constructible_v<
              lang::mir_detail::NativeBorrowVerification>);

GTI_UNIT_TEST(native_verification_context) {
  using namespace lang;
  int failures = 0;
  const auto require = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << '\n';
      ++failures;
    }
  };
  FrontendOptions options;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  options.retainApplicationBodies = true;
  const std::string prefix = R"gti(import std.vector;
class View<lifetime a>{public:int&<a> value;View(int&<a>x):value(x){}};
)gti";
  const std::string main = R"gti(
int main(){int x=1;int y=2;mut std::vector<View<_>> a{};mut std::vector<View<_>> b{};keep(a,b,x,y);return 0;}
)gti";
  const auto analyzeWith = [&](const FrontendOptions &chosen,
                               std::string globals, std::string tail) {
    return Frontend(chosen).analyze(
        "context.gti",
        prefix + globals +
            "void keep(mut std::vector<View<_>>&a,mut "
            "std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));" +
            tail + "}" + main,
        {library / "prelude.gti"}, {}, {library});
  };
  const auto analyze = [&](std::string globals, std::string tail) {
    return analyzeWith(options, std::move(globals), std::move(tail));
  };
  // The older rules leave lifetimes to the complete judgment, which has to
  // find what they would have.
  const auto nativelyRejected = [&](std::string_view name, std::string globals,
                                    std::string tail) {
    FrontendOptions native = options;
    native.nativeBorrowCheck = true;
    native.regionObservation.enabled = true;
    const auto judged =
        analyzeWith(native, std::move(globals), std::move(tail));
    return !judged.canGenerateCode() && !judged.nativeRegionProof() &&
           judged.regionObservation && judged.regionObservation->report &&
           std::ranges::any_of(judged.regionObservation->report->bodies,
                               [&](const auto &body) {
                                 return body.name == name &&
                                        body.verdict == RegionVerdict::Rejected;
                               });
  };
  auto source = analyze("", "b.push_back(View<_>(y));");
  require(source.hirValid && !source.canGenerateCode(),
          "ordinary caller-store control must reject with valid HIR");
  auto candidate = MirNativeVerificationTestAccess::lower(source);
  for (const auto &error : candidate.errors)
    std::cerr << error.message << '\n';
  require(candidate.valid() && candidate.errors.empty(),
          "private context did not reach every lowering check");
  require(candidate.program.requiresNativeBorrowProof(),
          "contextual MIR lost its admission obligation");
  require(!verifyMirProgram(candidate.program).valid(),
          "public verifier accepted the provisional graph");
  require(!OptimizationPipeline()
               .run({.hir = source.hir,
                     .mir = candidate.program,
                     .options = {.verifyMir = false}})
               .valid(),
          "candidate was executable without a complete native proof");

  // Concurrent/interleaved ordinary calls must not inherit contextual policy.
  auto contextual = std::async(std::launch::async, [&] {
    return MirNativeVerificationTestAccess::check(candidate.program).valid();
  });
  auto ordinary = std::async(std::launch::async, [&] {
    return verifyMirProgram(candidate.program).valid();
  });
  require(contextual.get() && !ordinary.get() &&
              !verifyMirProgram(candidate.program).valid(),
          "context leaked into an ordinary thread or cached receipt");
  auto malformed = candidate.program;
  bool damaged = false;
  for (const auto address : enumerateMirBodyAddresses(malformed)) {
    const auto *body = findMirBody(malformed, address);
    if (body && !body->blocks.empty()) {
      const_cast<MirBody *>(body)->blocks.clear();
      damaged = true;
      break;
    }
  }
  require(damaged && !MirNativeVerificationTestAccess::check(malformed).valid(),
          "private context bypassed mandatory body structure");
  require(!MirNativeVerificationTestAccess::mismatchedAnalysis(
               candidate.program, malformed)
               .valid(),
          "private context accepted analysis of a different graph");
  auto freshOrdinary = MirLowerer().lower(source.hir, source.failureMetadata);
  require(!freshOrdinary.valid() &&
              !freshOrdinary.program.requiresNativeBorrowProof(),
          "contextual lowering contaminated subsequent ordinary lowering");

  require(nativelyRejected("keep", "", R"gti(
mut std::vector<View<_>> local{};
{int shortOwner=3;local.push_back(View<_>(shortOwner));}
int used=local[0u64].value;
)gti"),
          "exact caller-store deferral hid a later expired local");
  // What `keep` stores for good, its caller has to provide.
  require(nativelyRejected("main", "mut std::vector<View<_>> saved{};",
                           "saved.push_back(View<_>(y));"),
          "exact caller-store deferral hid a later static store");

  const std::string localConflict =
      "int main(){mut int owner=7;int& view=owner;owner=8;return view-7;}";
  auto localSource = Frontend().analyze("local.gti", localConflict);
  require(localSource.hirValid && !localSource.canGenerateCode(),
          "ordinary direct-local conflict control must reject");
  auto localCandidate = MirNativeVerificationTestAccess::lower(localSource);
  require(localCandidate.valid() &&
              localCandidate.program.requiresNativeBorrowProof() &&
              !verifyMirProgram(localCandidate.program).valid() &&
              !OptimizationPipeline()
                   .run({.hir = localSource.hir,
                         .mir = localCandidate.program,
                         .options = {.verifyMir = false}})
                   .valid(),
          "provisional direct-local conflict escaped mandatory authority");
  FrontendOptions localOptions;
  localOptions.nativeBorrowCheck = true;
  localOptions.regionObservation.enabled = true;
  auto nativeLocal = Frontend(localOptions).analyze("local.gti", localConflict);
  require(!nativeLocal.canGenerateCode() && !nativeLocal.nativeRegionProof() &&
              nativeLocal.regionObservation &&
              nativeLocal.regionObservation->report &&
              std::ranges::any_of(nativeLocal.regionObservation->report->bodies,
                                  [](const auto &body) {
                                    return body.verdict ==
                                           RegionVerdict::Rejected;
                                  }),
          "complete native judgment did not reject the deferred conflict");
  auto damagedLocal = localCandidate.program;
  bool localDamaged = false;
  for (const auto &function : damagedLocal.functionInstances()) {
    if (function.entryKind == ProgramEntryKind::None ||
        function.body.blocks.empty())
      continue;
    auto &body = const_cast<MirBody &>(function.body);
    body.blocks.back().terminator.target = body.blocks.size() + 1;
    body.blocks.back().terminator.kind = MirTerminatorKind::Goto;
    localDamaged = true;
    break;
  }
  require(localDamaged &&
              !MirNativeVerificationTestAccess::check(damagedLocal).valid(),
          "direct-local deferral hid later structural corruption");

  require(nativelyRejected("keep", "mut std::vector<View<_>> saved{};",
                           "mut int local=1;int& held=local;local=2;"
                           "int used=held;saved.push_back(View<_>(y));"),
          "local conflict deferral hid a later static store");

  auto legacy = Frontend().analyze("ordinary.gti", "int main(){return 0;}");
  require(legacy.canGenerateCode() && verifyMirProgram(legacy.mir).valid(),
          "ordinary verified control failed");
  require(!MirNativeVerificationTestAccess::check(legacy.mir).valid(),
          "context accepted a graph missing its policy obligation");
  return failures;
}

// The lifetime judgment replaces the loan records, not the checks of what an
// instruction runs. Both modes must refuse MIR that was changed there.
GTI_UNIT_TEST(native_verification_keeps_execution_checks) {
  using namespace lang;
  int failures = 0;
  const auto library = std::filesystem::path(__FILE__)
                           .parent_path()
                           .parent_path()
                           .parent_path() /
                       "stdlib";
  const std::string text = R"gti(
class Noisy {
  mut int n = 0;
public:
  Noisy(int x) : n(x) {}
  Noisy(Noisy& other) = delete;
  Noisy(Noisy&& other) = default;
  ~Noisy() { std::println(this.n); }
  int read() { return this.n; }
};
unsafe int danger(int x) { return x; }
int divide(int x, int y) { return x / y; }
int main() {
  mut int n = 1;
  auto add = [n](int k) { return n + k; };
  unsafe { n = danger(2); }
  mut Noisy noisy{3};
  noisy = Noisy(divide(8, 2));
  return add(1) + noisy.read() + n - 8;
}
)gti";
  using Change = bool (*)(MirInstruction &);
  const std::pair<const char *, Change> changes[] = {
      {"an unsafe call without its marker",
       [](MirInstruction &i) {
         if (i.unsafeOperation != UnsafeOperationKind::DeclaredUnsafeCall)
           return false;
         i.unsafeOperation = UnsafeOperationKind::None;
         return true;
       }},
      {"a capture in another mode",
       [](MirInstruction &i) {
         if (i.operation != MirOperation::Closure ||
             i.closureCaptureModes.empty())
           return false;
         i.closureCaptureModes.front() = LambdaCaptureMode::Move;
         return true;
       }},
      {"a call that hides its callee's failure",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::Call ||
             i.definedFailure.propagation != FailurePropagationKind::DirectCall)
           return false;
         i.definedFailure.propagation = FailurePropagationKind::None;
         return true;
       }},
      {"a call without its target",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::Call || !i.functionTarget ||
             i.unsafeOperation != UnsafeOperationKind::None)
           return false;
         i.functionTarget.reset();
         return true;
       }},
      {"a replacement without its cleanup",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::CleanupBeforeAssign ||
             !i.replacementCleanup)
           return false;
         i.replacementCleanup.reset();
         return true;
       }},
      {"a returning call marked as one that never returns",
       [](MirInstruction &i) {
         if (i.kind != MirInstructionKind::Call || !i.functionTarget ||
             i.unsafeOperation != UnsafeOperationKind::None)
           return false;
         i.neverReturns = true;
         i.noNormalBorrowResult = true;
         return true;
       }},
  };
  for (const bool enforcing : {false, true}) {
    FrontendOptions options;
    options.nativeBorrowCheck = enforcing;
    const auto source = Frontend(options).analyze(
        "execution.gti", text, {library / "prelude.gti"}, {}, {library});
    for (const auto &d : source.diagnostics)
      std::cerr << d.code << ": " << d.message << '\n';
    const auto check = [&](const MirProgram &program) {
      return enforcing ? MirNativeVerificationTestAccess::check(program)
                       : verifyMirProgram(program);
    };
    if (source.mir.requiresNativeBorrowProof() != enforcing ||
        !check(source.mir).valid()) {
      std::cerr << "the unchanged program is not valid, enforcing " << enforcing
                << '\n';
      ++failures;
      continue;
    }
    for (const auto &[name, change] : changes) {
      auto program = source.mir;
      bool changed = false;
      for (const auto address : enumerateMirBodyAddresses(program))
        if (auto *body = const_cast<MirBody *>(findMirBody(program, address)))
          for (auto &block : body->blocks)
            for (auto &instruction : block.instructions)
              changed = changed || change(instruction);
      const auto found = check(program);
      if (!changed || found.valid()) {
        std::cerr << name << (changed ? " was accepted" : " was not made")
                  << ", enforcing " << enforcing << '\n';
        ++failures;
      } else {
        std::cerr << name << ": " << found.errors.front().message << '\n';
      }
    }
  }
  return failures;
}
