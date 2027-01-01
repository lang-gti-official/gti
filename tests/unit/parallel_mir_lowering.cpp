// Parallel lowering and verification keep converged call effects, loan errors
// and whole-program diagnostics independent of the worker schedule.
#include "../../src/compiler/mir_verification_session.h"
#include "../../src/compiler/mir_verification_support.h"
#include "../verified_mir_test_access.h"
#include "gti/frontend.h"
#include "gti/mir_lowering.h"
#include "gti/mir_verification_cache.h"
#include "unit_test.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {
std::string source(bool fallible, bool invalid) {
  std::string text = R"(
    struct State {
      mut int& object;
      State(mut int& x) : object(x) {}
      mut int& owner() mut { return this.object; }
    };
    State make(mut int& x, int depth) {
      if (depth == 0) { return State(x); }
      return make(x, depth - 1);
    }
  )";
  text += fallible ? "int leaf(int n) { return 18 / n; }\n"
                   : "int leaf(int n) { return n; }\n";
  text += "struct Owner { int part; Owner(int n) : part(leaf(n)) {} "
          "~Owner() { int seen = leaf(this.part); } };\n";
  for (int i = 0; i < 80; ++i) {
    text += "int read" + std::to_string(i) +
            "(int n) {\n"
            "  Owner o{n}; mut int v = o.part; mut State view = make(v, n);\n";
    if (invalid && (i == 2 || i == 71))
      text += "  v = 2;\n";
    text += "  view.owner() = 6; if (n == 0) { return 0; } "
            "return leaf(v); }\n";
  }
  return text + "int main() { return read2(2) + read71(3); }";
}

// Force two body-local faults after successful verification. Both must be
// checked again even when the previous good receipts are still available.
bool orderedErrors(const lang::MirProgram &valid,
                   lang::MirVerificationCache &cache, unsigned jobs) {
  using namespace lang;
  MirProgram changed = valid;
  for (auto id : {10u, 70u}) {
    auto *body = findMirBody(changed, {MirBodyKind::Function, id});
    if (!body || !body->entry)
      return false;
    body->entry = 0;
  }
  const auto serial = gti_test::verifyMir(changed);
  for (auto id : {10u, 70u})
    if (!std::ranges::any_of(serial.errors, [id](const auto &error) {
          return error.bodyKind == MirBodyKind::Function && error.owner == id;
        }))
      return false;
  FrontendWorkMetrics metrics;
  mir_detail::VerificationSession session(&cache, &metrics);
  session.bodyJobs = jobs;
  const auto parallel = mir_detail::verifyMirProgramWithVerifiedBodies(
      changed, nullptr, &session);
  return metrics.mirVerificationWorkers == std::min(jobs, 8u) &&
         std::ranges::equal(
             serial.errors, parallel.errors, [](const auto &a, const auto &b) {
               return a.bodyKind == b.bodyKind && a.owner == b.owner &&
                      a.block == b.block && a.instruction == b.instruction &&
                      a.message == b.message && a.borrow == b.borrow &&
                      a.conflictingStorage == b.conflictingStorage;
             });
}
} // namespace

GTI_UNIT_TEST(parallel_mir_lowering) {
  gti_unit::useEarlierBorrowCheck(
      "how often bodies are lowered without a second set for the native check");

  using namespace lang;
  std::vector<Diagnostic> serialErrors;
  std::vector<std::string> serialReceipts;
  for (unsigned jobs : {1u, 2u, 1000u}) {
    FrontendWorkMetrics work;
    FrontendOptions options;
    options.workMetrics = &work;
    options.mirLoweringJobs = jobs;
    options.mirVerificationCache = std::make_shared<MirVerificationCache>();
    auto &cache = *options.mirVerificationCache;
    const auto small =
        Frontend(options).analyze("small.gti", "int main() { return 0; }");
    if (!small.mirValid || work.mirLoweringWorkers != 1 ||
        work.mirVerificationWorkers != 1) {
      std::cerr << "Small programs should keep the serial path\n";
      return 1;
    }
    std::string receipts;
    std::size_t revision = 0;
    for (bool fallible : {false, true, false}) {
      cache.restoreVerifiedFunctionSnapshot(receipts);
      const auto result =
          Frontend(options).analyze("parallel.gti", source(fallible, false));
      if (!result.mirValid || !result.diagnostics.empty() ||
          work.mirLoweringWorkers != std::min(8u, jobs) ||
          work.mirVerificationWorkers != std::min(8u, jobs) ||
          !work.mirRoundBodyLowerings || !work.mirEndpointBodyReuses) {
        for (const auto &error : result.diagnostics)
          std::cerr << error.message << '\n';
        std::cerr << "Missing checked function work at " << jobs << " jobs\n";
        return 1;
      }
      receipts = cache.verifiedFunctionSnapshot();
      if (receipts.empty() || (revision && !cache.restoredFunctionHits())) {
        std::cerr << "Missing checked function receipts or reuse\n";
        return 1;
      }
      if (jobs == 1)
        serialReceipts.push_back(receipts);
      else if (receipts != serialReceipts[revision]) {
        std::cerr << "Parallel lowering changed verified function receipts\n";
        return 1;
      }
      if (!orderedErrors(result.mir, cache, jobs)) {
        std::cerr << "Parallel verification changed ordered errors\n";
        return 1;
      }
      ++revision;
      auto serial = MirLowerer().lower(result.hir, result.failureMetadata);
      if (!serial.valid() || serial.program != result.mir) {
        std::cerr << "Parallel lowering changed the verified program\n";
        return 1;
      }
    }
    // Restore the successful revision, then invalidate two different bodies
    // whose owners are still borrowed through a call and a carrier.
    cache.restoreVerifiedFunctionSnapshot(receipts);
    const auto bad =
        Frontend(options).analyze("parallel.gti", source(false, true));
    if (bad.mirValid || bad.diagnostics.size() != 2 ||
        bad.diagnostics[0].code != "GTI-S2017" ||
        bad.diagnostics[1].code != "GTI-S2017" ||
        bad.diagnostics[0].primary.start >= bad.diagnostics[1].primary.start ||
        work.mirLoweringWorkers != std::min(8u, jobs)) {
      for (const auto &error : bad.diagnostics)
        std::cerr << error.code << ' ' << error.message << '\n';
      std::cerr << "Expected both borrow rejections in source order\n";
      return 1;
    }
    if (jobs == 1)
      serialErrors = bad.diagnostics;
    else if (bad.diagnostics != serialErrors)
      return 1;
  }
  return 0;
}
