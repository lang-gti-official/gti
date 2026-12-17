#pragma once

#include "gti/mir_verifier.h"

namespace lang {
struct MirCarrierFlow;
struct MirCarrierRoot;
} // namespace lang

namespace lang::mir_detail {
[[nodiscard]] bool hasResolvedVirtualStore(const MirCarrierFlow &flow,
                                           MirInstructionId call,
                                           MirCarrierRoot source,
                                           MirCarrierRoot destination);

// RFC 0004 store contracts: each body stores an input only where its
// signature's lifetimes allow, and each call that may keep a borrow of a
// reference argument has that argument protected.
[[nodiscard]] MirVerificationResult
verifyMirDeclaredStores(const MirProgram &program);
} // namespace lang::mir_detail
