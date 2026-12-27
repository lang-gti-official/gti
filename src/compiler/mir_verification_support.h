#pragma once

#include "gti/mir_editor.h"
#include "gti/mir_verifier.h"

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lang::mir_detail {

// The comparison checker also runs on inspection MIR, before whole-program
// verification. Both consumers need the same concrete dispatch inventory.
using VirtualMembers =
    std::unordered_map<HirClassInstanceId,
                       std::vector<const MirFunctionInstance *>>;
VirtualMembers indexVirtualMembers(const MirProgram &program);
void verifyDispatch(const MirProgram &program,
                    const VirtualMembers &virtualMembers,
                    const MirClassInstance &instance,
                    MirVerificationResult &result);

// Consume an exact cached proof, or verify the original input in full on a
// miss. Retire the thread's old snapshots before optimization allocates its
// mutable working copy. The caller keeps the actual input as source authority.
[[nodiscard]] MirVerificationResult
verifyMirOptimizationInput(const MirProgram &program);

// A fresh lowering builds independent MIR. Previous whole-program snapshots
// need not overlap its construction; incremental body proofs are separate.
void discardRecentMirVerifications();

// Runs every program check. Body-local structure may be reused only for equal
// bodies at the same address in a verified immutable input. Carrier loan flow
// is rechecked against the current program because callee effects may change.
[[nodiscard]] MirVerificationResult
verifyMirProgramWithVerifiedBodies(const MirProgram &program,
                                   const MirProgram *verifiedInput,
                                   VerificationSession *reuse = nullptr);

// Whole-program verification depends only on program content, and callers
// often hold a program they have just verified. These entry points skip only
// that repeated check; every other step, and so every result, is unchanged.
//
// rewriteMirDeadInstruction for a program that already passed
// verifyMirProgram. The program is unchanged when the rewrite is refused,
// and only the rewritten body is verified afterwards: tombstoning an unused,
// effect-free computation touches nothing another body or the program
// metadata refers to, and callers that apply a batch verify the whole
// program once at its end.
[[nodiscard]] std::optional<MirDeadInstructionRewrite>
rewriteVerifiedMirDeadInstruction(MirProgram &program, MirBodyAddress body,
                                  MirInstructionId instruction);
// Whether rewriteVerifiedMirDeadInstruction would accept the instruction,
// without mutating or copying the program: the rewrite's exact preconditions.
[[nodiscard]] bool
canRewriteVerifiedMirDeadInstruction(const MirProgram &program,
                                     MirBodyAddress body,
                                     MirInstructionId instruction);
// verifyMirOptimizationCoherence where `sourceVerified` or
// `optimizedVerified` records that the program already passed
// verifyMirProgram.
[[nodiscard]] MirVerificationResult verifyVerifiedMirOptimizationCoherence(
    const MirProgram &source, const MirProgram &optimized,
    const std::vector<MirTransformRecord> &records, bool sourceVerified,
    bool optimizedVerified);

// Draft RFC 0015: every lowered async function's frame table against its
// resume body, including an independent re-derivation of frame residency.
[[nodiscard]] MirVerificationResult
verifyMirAsyncFrames(const MirProgram &program);

struct CanonicalPlace {
  MirPlaceRootKind root = MirPlaceRootKind::Value;
  HirBindingId binding = 0;
  SymbolId symbol = 0;
  std::size_t capture = 0;
  MirTemporaryId temporary = 0;
  MirValueId value = 0;
  std::vector<MirPlaceProjection> projections;
  MirLoanId throughLoan = 0;
  bool ambiguous = false;
};

[[nodiscard]] MirVerificationResult
verificationFailure(const MirBody &body, std::size_t owner, std::string message,
                    MirBlockId block = 0, MirInstructionId instruction = 0);
void appendVerification(MirVerificationResult &destination,
                        MirVerificationResult source);

[[nodiscard]] std::vector<MirBlockId>
terminatorSuccessors(const MirTerminator &terminator);
[[nodiscard]] bool constantMatchesType(const ConstantValue &constant,
                                       const SemanticType &type,
                                       const MirProgram *program = nullptr);
// The bounded conversions represented by a CallInput, after semantics selects
// the parameter. Pack lowering must preserve this same input contract.
[[nodiscard]] bool validCallInputType(const SemanticType &source,
                                      const SemanticType &parameter,
                                      HirCallInputKind kind);

[[nodiscard]] const MirInstruction *linearDefinition(const MirBody &body,
                                                     MirValueId value);
[[nodiscard]] bool receiverIsConsumed(const MirBody &body,
                                      const MirOperand &operand,
                                      MirValueUseKind expectedUseKind,
                                      MirInstructionId expectedUseInstruction,
                                      std::size_t expectedOperandIndex = 0);
[[nodiscard]] bool movedValueInto(const MirBody &body,
                                  const MirOperand &operand,
                                  MirInstructionId expectedInstruction,
                                  std::size_t expectedOperandIndex);
[[nodiscard]] bool freshOwnedValueInto(const MirProgram &program,
                                       const MirBody &body,
                                       const MirOperand &operand,
                                       MirInstructionId expectedInstruction,
                                       std::size_t expectedOperandIndex);

[[nodiscard]] CanonicalPlace canonicalBorrowOrigin(
    const MirBody &body, MirPlaceId place,
    const std::unordered_map<HirBindingId, std::vector<MirLoanId>>
        &bindingLoans,
    bool physicalCarrier = false);
[[nodiscard]] bool sameCanonicalPlace(const CanonicalPlace &left,
                                      const CanonicalPlace &right);
[[nodiscard]] bool sameGlobalBorrowPlace(const BorrowOriginPlace &expected,
                                         const CanonicalPlace &actual);

} // namespace lang::mir_detail
