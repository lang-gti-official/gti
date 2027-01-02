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

namespace gti_test {
// Whether the compiler accepted the program. An analysis with an observer
// never gets the proof that code generation needs.
[[nodiscard]] inline bool accepted(const lang::FrontendResult &result) {
  return result.sourceValid && result.syntaxValid && result.semanticValid &&
         result.hirValid && result.failureMetadataValid && result.mirValid;
}
} // namespace gti_test
