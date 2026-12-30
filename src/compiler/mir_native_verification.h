#pragma once

#include "gti/mir_verifier.h"

namespace lang {
class Frontend;
class NativeRegionProof;
class StagedMirProgram;
struct MirNativeVerificationTestAccess;
namespace mir_detail {

// A provisional rule-selection capability, never an execution certificate.
// Only the owning frontend transaction or retained proof's replay can create
// one. It is passed explicitly; no global policy or ordinary cached receipt
// can stand in for it.
class NativeBorrowVerification final {
  NativeBorrowVerification() = default;
  friend class ::lang::Frontend;
  friend class ::lang::NativeRegionProof;
  friend class ::lang::StagedMirProgram;
  friend struct ::lang::MirNativeVerificationTestAccess;

public:
  NativeBorrowVerification(const NativeBorrowVerification &) = delete;
  NativeBorrowVerification &
  operator=(const NativeBorrowVerification &) = delete;
};

// The complete native judgment decides every lifetime rule, so a typed borrow
// rejection of the earlier checker is not an error of a native verification.
// Untyped errors that the remaining checks find are inconsistencies of the MIR
// itself and always count. So do conflicts with persistent storage that an
// invocation reaches: the region checker does not follow storage effects
// through calls.
//
// Three checks of the earlier checker do not run at all, with the untyped
// errors that only they can find: the walk that follows each loan through a
// body (unless something observes it), what a body declares to store in its
// callers' objects, and which instruction made a borrow, except for tasks. The
// types say all of this to the native judgment. It still reads some records:
// the place that a loan of a constructor's parameter names, for one.
//
// Code generation reads records too: it takes some addresses from what a loan
// notes. verifyMirLoanRecords and, for the fields of a constructor, the region
// checker compare those with the instructions and the source. A record that
// only names an owner is not compared.
void delegateBorrowRejections(MirVerificationResult &result,
                              const NativeBorrowVerification *native);

// Which locals a debugger can read, from a program with a native proof.
[[nodiscard]] MirDebugAvailabilityBatch
queryMirDebugAvailability(const MirProgram &program, MirBodyAddress address,
                          std::span<const MirDebugAvailabilityRequest> requests,
                          const NativeBorrowVerification *native);

[[nodiscard]] MirVerificationResult verifyMirBodyWithContext(
    const MirBody &body, std::size_t owner, const MirProgram *program,
    MirCarrierAnalysis *analysis, VerificationSession *reuse,
    const NativeBorrowVerification *native);

} // namespace mir_detail
} // namespace lang
