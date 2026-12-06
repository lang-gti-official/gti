// Parallel function lowering preserves loan checks, call effects and error
// order.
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
    State make(mut int& x) { return State(x); }
  )";
  text += fallible ? "int leaf(int n) { return 18 / n; }\n"
                   : "int leaf(int n) { return n; }\n";
  text += "struct Owner { int part; Owner(int n) : part(leaf(n)) {} "
          "~Owner() { int seen = leaf(this.part); } };\n";
  for (int i = 0; i < 80; ++i) {
    text += "int read" + std::to_string(i) +
            "(int n) {\n"
            "  Owner o{n}; mut int v = o.part; mut State view = make(v);\n";
    if (invalid && (i == 2 || i == 71))
      text += "  v = 2;\n";
    text += "  view.owner() = 6; if (n == 0) { return 0; } "
            "return leaf(v); }\n";
  }
  return text + "int main() { return read2(2) + read71(3); }";
}
} // namespace

GTI_UNIT_TEST(parallel_mir_lowering) {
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
    if (!small.mirValid || work.mirLoweringWorkers != 1) {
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
          work.mirLoweringWorkers != std::min(4u, jobs) ||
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
        work.mirLoweringWorkers != std::min(4u, jobs)) {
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
