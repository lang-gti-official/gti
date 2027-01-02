#pragma once

#include "gti/mir_verifier.h"

namespace lang::mir_detail {

// The lifetime check (RFC 0021) decides every lifetime rule on the types of the
// complete program. So an error here that names a borrow rule is no error of
// the program, and is dropped. Untyped errors are inconsistencies of the MIR
// itself and always count. So do conflicts with persistent storage that an
// invocation reaches: the lifetime check does not follow storage effects
// through calls.
//
// Code generation takes some addresses from what a loan notes.
// verifyMirLoanRecords and, for the fields of a constructor, the lifetime check
// compare those with the instructions and the source. A record that only names
// an owner is not compared.
void dropBorrowRejections(MirVerificationResult &result);

[[nodiscard]] MirVerificationResult verifyMirBodyWithContext(
    const MirBody &body, std::size_t owner, const MirProgram *program,
    MirCarrierAnalysis *analysis, VerificationSession *reuse);

} // namespace lang::mir_detail
