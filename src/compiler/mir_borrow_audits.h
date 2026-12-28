#pragma once

#include "gti/mir.h"

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lang {
namespace mir_detail {
class NativeBorrowVerification;
}

// One MIR-derived finding of a borrow audit that semantics also performs
// (RFC 0004 phase 2 re-host). It names the executable instruction whose access
// overlaps a live checked loan and the loans it overlaps. Source mapping is the
// caller's: `hirValue`/`hirStatement`/`callSite` name the instruction's HIR
// origin in the body's HIR counterpart.
struct MirBorrowAuditFinding {
  MirBodyAddress body;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  HirValueId hirValue = 0;
  HirStatementId hirStatement = 0;
  HirValueId callSite = 0;
  // The binding an instruction without an HIR value acts on (a scope-exit
  // drop names the destroyed local).
  HirBindingId binding = 0;
  // HIR values of the instructions that follow in the same block, for an
  // instruction with no source of its own (an expanded pack element).
  std::vector<HirValueId> following;
  std::vector<HirStatementId> followingStatements;
  std::vector<MirLoanId> loans;
  // Persistent storage: the rejected invocation reaches a GTI target whose
  // effects are unknown, and the first transitive access to the protected
  // storage it reaches, when one is known.
  bool unknownEffects = false;
  // Why the rejected instruction runs code: the source-level context the
  // diagnostic names (empty for an ordinary invocation).
  std::string context;
  std::optional<MirBodyAddress> accessBody;
  MirBlockId accessBlock = 0;
  MirInstructionId accessInstruction = 0;
  // Bodyless package leaves contributing to the rejected invocation.
  std::vector<MirBodyAddress> packageSourceCandidates;
  bool packageCandidateCoverageComplete = false;
  // Task consumption: the HIR value that created the task, and the value of
  // the return the destroying path takes (a `?` propagation, say).
  HirValueId taskOrigin = 0;
  HirBindingId taskBinding = 0;
  HirValueId exitValue = 0;
  HirStatementId exitStatement = 0;
  // A consuming (`&&`) member returns while its receiver may still own a
  // task: the receiver's class and the field that owns it (0 when only a
  // base or a type argument owns it).
  std::optional<HirClassInstanceId> taskReceiverClass;
  HirBindingId taskReceiverField = 0;
  // A non-consuming member called on a moved receiver destroys that
  // receiver, and the task it owns, when the call ends.
  bool taskReceiverCall = false;
  // A value held across a suspension: the [[not_across_await]] class that it
  // is or owns, and whether it is a task (which would own its result).
  // `hirValue` is the await; `taskOrigin` and `taskBinding` name the value.
  ClassId heldClass = 0;
  bool heldTask = false;
  std::string detail;
};

// Fills a finding's source facts from its instruction in `body`.
void attachMirFindingSource(const MirBody &body,
                            MirBorrowAuditFinding &finding);

// Raw-pointer audit: a raw dereference/index access whose address may
// designate storage protected by a live, incompatible checked loan. Loan
// liveness is MIR's own: a loan is live between the instruction that starts it
// (or body entry) and its materialized `EndBorrow`. Raw address provenance is
// a flow-sensitive MIR analysis of `AddressOf`, pointer arithmetic, loads and
// stores; raw pointers carry no loans.
[[nodiscard]] std::vector<MirBorrowAuditFinding>
auditMirRawAccesses(const MirProgram &program);

// Cross-function persistent storage: an invocation whose transitive callees
// (program effect closure over executable MIR) access a global or thread-local
// place that a live loan of the calling body protects with an incompatible
// access. Reuses the persistent-storage effect closure and the body loan-flow
// engine of `verifyMirPersistentStorageEffects`, collecting every rejected
// invocation instead of stopping at the first. Defined in
// mir_storage_effects.cpp.
[[nodiscard]] std::vector<MirBorrowAuditFinding>
auditMirPersistentStorageBorrows(
    const MirProgram &program,
    const mir_detail::NativeBorrowVerification *native = nullptr);

// Task consumption (draft RFC 0015): a normal-path Drop that may destroy a
// still-owned `std::task<T>` or task group. A task must be awaited or moved
// to another owner before its scope ends; failure cleanup is exempt. A
// consuming (`&&`) member owns its receiver like a by-value parameter, so a
// normal return while a receiver field may still own a task is a finding, as
// is a non-consuming member call that destroys a moved receiver owning one.
// Program verification rejects the first finding; the audit form reports
// every one. Defined in mir_task_audit.cpp.
[[nodiscard]] std::vector<MirBorrowAuditFinding>
auditMirTaskConsumption(const MirProgram &program);

// Which types of one program may own a task, each answered once. Almost every
// type owns none, and finding that out searches everything it is made of. The
// program must not change while the table is used, and one verification or
// audit holds a table on one thread. Under GTI_COMPILER_VALIDATION every
// repeated answer is derived again and compared.
class MirTaskOwners final {
public:
  explicit MirTaskOwners(const MirProgram &program) : program_(&program) {}
  [[nodiscard]] bool operator()(const SemanticType &type);

private:
  struct TypeHash {
    std::size_t operator()(const SemanticType &type) const;
  };
  const MirProgram *program_;
  std::unordered_map<SemanticType, bool, TypeHash> answers_;
};

[[nodiscard]] std::optional<MirBorrowAuditFinding>
firstMirLiveTaskDrop(const MirProgram &program, const MirBody &body,
                     MirBodyAddress address);
// The same audit for one of many bodies of the program `owners` answers for.
[[nodiscard]] std::optional<MirBorrowAuditFinding>
firstMirLiveTaskDrop(const MirProgram &program, const MirBody &body,
                     MirBodyAddress address, MirTaskOwners &owners);

// Values held across a suspension (draft RFC 0015, question 17): at each
// `Suspend` of frontend MIR, every value that may still be owned there and
// whose type is or owns a class for which `marked` holds (one declared
// [[not_across_await]]). Defined in mir_task_audit.cpp.
[[nodiscard]] std::vector<MirBorrowAuditFinding>
auditMirAwaitHolds(const MirProgram &program,
                   const std::function<bool(ClassId)> &marked);

// Async slice 3: the first call in `body` whose [[unborrowed(...)]] argument
// may carry a live loan (a call-result loan it was produced with, or a live
// loan a binding it moves or copies out carries). Semantics rejects such a
// call with GTI-S2140; this is MIR's re-check. Defined in mir_task_audit.cpp.
[[nodiscard]] std::optional<MirBorrowAuditFinding>
firstMirBorrowedUnborrowedArgument(const MirProgram &program,
                                   const MirBody &body, MirBodyAddress address);

} // namespace lang
