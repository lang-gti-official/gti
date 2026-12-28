// Provisional native verification cannot mint ordinary execution receipts.
#include "../../src/compiler/mir_carrier_flow.h"
#include "../../src/compiler/mir_native_verification.h"
#include "../../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/optimizer.h"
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
  const auto analyze = [&](std::string globals, std::string tail) {
    return Frontend(options).analyze(
        "context.gti",
        prefix + globals +
            "void keep(mut std::vector<View<_>>&a,mut "
            "std::vector<View<_>>&b,int&x,int&y){a.push_back(View<_>(x));" +
            tail + "}" + main,
        {library / "prelude.gti"}, {}, {library});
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

  auto expired = analyze("", R"gti(
mut std::vector<View<_>> local{};
{int shortOwner=3;local.push_back(View<_>(shortOwner));}
int used=local[0u64].value;
)gti");
  auto expiredCandidate = MirNativeVerificationTestAccess::lower(expired);
  require(!expiredCandidate.valid() &&
              std::ranges::any_of(
                  expiredCandidate.errors,
                  [](const auto &e) {
                    return e.borrow.kind ==
                           MirBorrowRejectionKind::ExpiredDependency;
                  }),
          "exact caller-store deferral hid a later expired local");

  auto staticStore = analyze("mut std::vector<View<_>> saved{};",
                             "saved.push_back(View<_>(y));");
  auto staticCandidate = MirNativeVerificationTestAccess::lower(staticStore);
  require(
      !staticCandidate.valid() &&
          std::ranges::any_of(staticCandidate.errors,
                              [](const auto &e) {
                                return e.borrow.kind ==
                                       MirBorrowRejectionKind::StaticRetention;
                              }),
      "exact caller-store deferral hid a later static store");

  auto legacy = Frontend().analyze("ordinary.gti", "int main(){return 0;}");
  require(legacy.canGenerateCode() && verifyMirProgram(legacy.mir).valid(),
          "ordinary verified control failed");
  require(!MirNativeVerificationTestAccess::check(legacy.mir).valid(),
          "context accepted a graph missing its policy obligation");
  return failures;
}
