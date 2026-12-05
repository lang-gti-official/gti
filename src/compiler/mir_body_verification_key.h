#pragma once

#include "gti/mir.h"

namespace lang {
struct MirCarrierFlow;
}
namespace lang::mir_detail {
inline constexpr char structureReceiptTag = 'S', loanReceiptTag = 'L';
std::string functionBodyVerificationKey(const MirBody &body,
                                        const MirProgram *program);
std::string functionLoanVerificationKey(std::string_view structuralKey,
                                        const MirCarrierFlow &carried);
bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program);
} // namespace lang::mir_detail
