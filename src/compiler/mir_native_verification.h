#pragma once

#include "gti/mir_verifier.h"

namespace lang {
class Frontend;
class NativeRegionProof;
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
  friend struct ::lang::MirNativeVerificationTestAccess;

public:
  NativeBorrowVerification(const NativeBorrowVerification &) = delete;
  NativeBorrowVerification &
  operator=(const NativeBorrowVerification &) = delete;
};

// The complete native judgment decides every lifetime rule, so a typed borrow
// rejection of the earlier checker is not an error of a native verification.
// Untyped errors are inconsistencies of the MIR itself and always remain. So
// do conflicts with persistent storage that an invocation reaches: the region
// checker does not follow storage effects through calls.
void delegateBorrowRejections(MirVerificationResult &result,
                              const NativeBorrowVerification *native);

[[nodiscard]] MirVerificationResult verifyMirBodyWithContext(
    const MirBody &body, std::size_t owner, const MirProgram *program,
    MirCarrierAnalysis *analysis, VerificationSession *reuse,
    const NativeBorrowVerification *native);

} // namespace mir_detail
} // namespace lang
