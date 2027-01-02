// Helpers for tests that look at what the compiler made of a program.
#pragma once

#include "../src/compiler/mir_native_verification.h"
#include "../src/compiler/mir_verification_queries.h"
#include "../src/compiler/mir_verification_support.h"
#include "gti/frontend.h"
#include "gti/mir_editor.h"
#include "gti/mir_lowering.h"
#include "gti/optimization/pass.h"

#include <span>
#include <vector>

namespace lang {
struct MirNativeVerificationTestAccess {
  // As each build does for the lifetime check.
  static void recordScopeEnds(MirLowerer &lowerer) {
    lowerer.recordScopeEnds = true;
  }
  static void useWorkers(MirLowerer &lowerer, unsigned jobs,
                         std::size_t &peak) {
    lowerer.functionJobs = jobs;
    lowerer.peakFunctionWorkers = &peak;
  }
};
} // namespace lang

namespace gti_test {
// Whether the compiler accepted the program. An analysis with an observer
// never gets the proof that code generation needs.
[[nodiscard]] inline bool accepted(const lang::FrontendResult &result) {
  return result.sourceValid && result.syntaxValid && result.semanticValid &&
         result.hirValid && result.failureMetadataValid && result.mirValid;
}

// What a build makes of a program, lowered once more from its HIR. The
// relations of its bodies come from the lifetime check, which does not run
// here, so they are taken over.
[[nodiscard]] inline lang::MirLoweringResult
lowerAgain(const lang::FrontendResult &built,
           lang::MirLowerer lowerer = lang::MirLowerer()) {
  lang::MirNativeVerificationTestAccess::recordScopeEnds(lowerer);
  auto again = lowerer.lower(built.hir, built.failureMetadata);
  for (const auto address : lang::enumerateMirBodyAddresses(built.mir))
    if (const auto *row = built.mir.regionRelations(address))
      again.program.recordRegionRelations(address, *row);
  return again;
}
} // namespace gti_test
