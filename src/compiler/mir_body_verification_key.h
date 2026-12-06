#pragma once

#include "gti/mir.h"

namespace lang {
struct MirCarrierFlow;
struct SourceUnit;
} // namespace lang
namespace lang::mir_detail {
struct FunctionReceiptIdentities;
// A domain tag followed by a 256-bit BLAKE3 digest.
inline constexpr std::size_t stagedDigestSize = 33;
inline constexpr char structureReceiptTag = 'S', loanReceiptTag = 'L';
std::string stagedSourceKey(const SourceUnit &, std::string_view);
std::string stagedInputKey(const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SourceGraph &graph,
                           const SemanticModel &model);
std::string stagedProgramVerificationKey(const MirProgram &program);
std::string
functionBodyVerificationKey(const MirBody &body, const MirProgram *program,
                            const FunctionReceiptIdentities *identities);
std::string
functionLoanVerificationKey(std::string_view structuralKey,
                            const MirCarrierFlow &carried,
                            const FunctionReceiptIdentities *identities);
bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program);
} // namespace lang::mir_detail
