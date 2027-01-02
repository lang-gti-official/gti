#pragma once

#include "gti/mir.h"

namespace lang {
// A program from the lowerer says that it needs the proof of the lifetime
// check. Only tests can change that mark, to show that the mark alone stops a
// program, or to bring changed MIR past it to a later check.
struct MirNativePolicyTestAccess {
  static void setProofRequired(MirProgram &program, bool required) {
    program.nativeBorrowProofRequired_ = required;
  }
};
} // namespace lang

namespace gti_test {
// The program as a caller without the lifetime check would give it. Changed
// MIR has no proof, and what this lets through is what the later check judges.
[[nodiscard]] inline lang::MirProgram needingNoProof(lang::MirProgram program) {
  lang::MirNativePolicyTestAccess::setProofRequired(program, false);
  return program;
}
} // namespace gti_test
