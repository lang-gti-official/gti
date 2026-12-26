#pragma once

#include "gti/mir.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace lang {
namespace mir_detail {
class VerificationSession;
}

// A verifier rejection that is a property of the source program, not an
// internal inconsistency: MIR is the single authority for body-local borrow
// validity, so these become user diagnostics.
enum class MirBorrowRejectionKind {
  None,
  // An access overlaps a live loan it is incompatible with.
  Conflict,
  // A returned or stored borrow outlives the storage it depends on.
  Escape,
  // A stored value is used after a dependency becomes unavailable.
  ExpiredDependency,
  // A parent loan is used while a child reborrow of it is still live.
  ParentUse,
  // A returned borrow comes from a formal parameter its signature does not
  // name as a supplier of the result.
  Supplier,
  // A lambda borrows a place MIR cannot key in its body's ownership domain:
  // an enclosing lambda's by-reference capture.
  NestedCapture,
  // A consuming switch moves a borrowed carrier whose dependency group
  // another live binding still carries.
  SharedConsumedGroup,
  // A retaining call cannot represent the lifetime of an input it stores.
  UnrepresentedRetention,
  // Callable conversion loses a target's retaining-input relation.
  ErasedRetention,
  // An override keeps text that a call through its base cannot account for.
  DispatchedRetention,
  // A guard stores a borrow in an object that outlives the guard.
  GuardedRetention,
  // A stored value has an external owner where a boundary requires none.
  OwnerlessRequirement,
  // What an awaited result borrows cannot be followed to its owners.
  AwaitedBorrow,
  // Storage that outlives a body keeps text borrowed within it.
  CallerRetention,
  // Static storage cannot keep a borrow of a body owner.
  StaticRetention,
  // A body stores one input in another that its signature's lifetimes do not
  // say it may be stored in.
  UndeclaredStore,
  // A call may keep a borrow of an argument that nothing keeps borrowed.
  UnprotectedStore,
  // A call of unknown effect might store an input where lifetimes forbid it.
  UnresolvedStore,
  // As CallerRetention, for an object that holds a reference.
  CallerReference,
  // A result whose regions name different suppliers for different parts
  // returns a value whose owner per part MIR cannot reconstruct.
  UnprovedResultPath,
  // A return puts in some part of the result an owner that the result's
  // regions do not name for that part.
  UnnamedResultSupplier,
  // An object holding a borrow its constructor stored goes into a container
  // whose element borrows MIR does not record.
  ContainedConstructorStore,
  // A borrow is read through a container element that a constructor filled
  // with borrowed referents; MIR cannot tell which referent it names.
  ConstructorStoreElementBorrow,
  // An enum payload is an object whose owners it cannot name completely, such
  // as a reference and text assigned later; a payload records one group.
  PayloadUnresolvedBorrows,
};

struct MirBorrowRejection {
  MirBorrowRejectionKind kind = MirBorrowRejectionKind::None;
  // Conflict: whether the rejected access writes.
  bool write = false;
  // Conflict: the access of the live loan it overlaps.
  AccessMode loanAccess = AccessMode::ReadOnly;
  // Conflict: that loan is read-only but was produced through exclusive
  // access, so it excludes reads as well (MirLoan::exclusiveSource).
  bool exclusiveLoan = false;
  // Conflict: the access is a destructor's, which may write what an exclusive
  // reference in its object reaches.
  bool cleanupWrite = false;
  // The function returns a value that depends on the loan.
  bool returned = false;
  MirLoanId loan = 0;
  // Conflict: the rejected instruction's kind (a Borrow creates a loan).
  MirInstructionKind instruction = MirInstructionKind::Compute;
  // ParentUse: the live child that prevents access through `loan`. Preserve
  // this witness from verification rather than guessing from all descendants
  // when rendering the diagnostic (some may already have ended).
  MirLoanId conflictingLoan = 0;
  // UndeclaredStore: the inputs, numbered as in DeclaredStore.
  std::size_t storeDestination = 0;
  std::size_t storeSource = 0;

  friend bool operator==(const MirBorrowRejection &,
                         const MirBorrowRejection &) = default;
};

// What proof was missing is independent of whether there is a usable
// source diagnostic. This tag explains a failed verification. It is never
// permission to ignore an error or treat partial MIR as verified.
enum class MirVerificationObligation {
  Structure,
  Publication,
  OwnerEvidence,
  BorrowRule,
};

struct MirVerificationError {
  MirBodyKind bodyKind = MirBodyKind::Function;
  std::size_t owner = 0;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  std::string message;
  MirBorrowRejection borrow;
  // Exact global or thread-local symbol addressed by a rejected access.
  SymbolId conflictingStorage = 0;
  // A check may specify its own proof independently of any later source
  // explanation. Otherwise derive it from the rejection, if present.
  std::optional<MirVerificationObligation> invariant;

  [[nodiscard]] MirVerificationObligation obligation() const {
    if (invariant)
      return *invariant;
    switch (borrow.kind) {
    case MirBorrowRejectionKind::None:
      return MirVerificationObligation::Structure;
    case MirBorrowRejectionKind::Conflict:
    case MirBorrowRejectionKind::Escape:
    case MirBorrowRejectionKind::ExpiredDependency:
    case MirBorrowRejectionKind::ParentUse:
    case MirBorrowRejectionKind::Supplier:
    case MirBorrowRejectionKind::CallerRetention:
    case MirBorrowRejectionKind::StaticRetention:
    case MirBorrowRejectionKind::CallerReference:
    case MirBorrowRejectionKind::UndeclaredStore:
    case MirBorrowRejectionKind::UnprotectedStore:
    case MirBorrowRejectionKind::DispatchedRetention:
    case MirBorrowRejectionKind::ErasedRetention:
    case MirBorrowRejectionKind::UnnamedResultSupplier:
      return MirVerificationObligation::BorrowRule;
    case MirBorrowRejectionKind::NestedCapture:
    case MirBorrowRejectionKind::SharedConsumedGroup:
    case MirBorrowRejectionKind::UnrepresentedRetention:
    case MirBorrowRejectionKind::GuardedRetention:
    case MirBorrowRejectionKind::OwnerlessRequirement:
    case MirBorrowRejectionKind::AwaitedBorrow:
    case MirBorrowRejectionKind::UnresolvedStore:
    case MirBorrowRejectionKind::UnprovedResultPath:
    case MirBorrowRejectionKind::ContainedConstructorStore:
    case MirBorrowRejectionKind::ConstructorStoreElementBorrow:
    case MirBorrowRejectionKind::PayloadUnresolvedBorrows:
      return MirVerificationObligation::OwnerEvidence;
    }
    return MirVerificationObligation::Structure;
  }
};

struct MirVerificationResult {
  std::vector<MirVerificationError> errors;

  [[nodiscard]] bool valid() const { return errors.empty(); }
};

// A program permits reconstructing source-call storage effects from callee
// bodies. Without it, call retention stays unknown; carrier annotations alone
// never establish conditional cleanup or permission to use a stored value.
[[nodiscard]] MirVerificationResult
verifyMirBody(const MirBody &body, std::size_t owner = 0,
              mir_detail::VerificationSession *reuse = nullptr,
              const MirProgram *program = nullptr);

// Whole-program verification can share converged helper summaries across its
// body checks. The session supplies the immutable program it was created for.
class MirCarrierAnalysis;
[[nodiscard]] MirVerificationResult
verifyMirBody(const MirBody &body, std::size_t owner,
              MirCarrierAnalysis &analysis,
              mir_detail::VerificationSession *reuse = nullptr);

enum class MirDebugReadability { Unknown, Unavailable, DefinitelyReadable };
enum class MirDebugAvailabilityReason {
  Unproven,
  Inactive,
  Readable,
  OutOfScope
};

struct MirDebugAvailabilityRequest {
  SourceLocalId local = 0;
  MirDebugPoint point;
};

struct MirDebugAvailabilityFact {
  MirDebugAvailabilityRequest request;
  MirPlaceId place = 0;
  MirDebugReadability readability = MirDebugReadability::Unknown;
  MirDebugAvailabilityReason reason = MirDebugAvailabilityReason::Unproven;
};

struct MirDebugAvailabilityBatch {
  MirVerificationResult verification;
  std::vector<MirDebugAvailabilityFact> requested;
  std::vector<MirSourceLocalEnd> requiredStops;
};

// Fresh canonical execution facts after joining each source local to its exact
// body-local binding/type/domain. Lexical ends are additional required cuts,
// never initialization evidence. This batch is not a construction certificate.
[[nodiscard]] MirDebugAvailabilityBatch queryMirDebugAvailability(
    const MirProgram &program, MirBodyAddress address,
    std::span<const MirDebugAvailabilityRequest> requests);

// The exact type of a canonical concrete parameter-pack element. Complete
// projections additionally prove their physical type, read-only carrier
// access, traits and initial availability; longer paths retain the element's
// type for the independent remaining projection checks.
[[nodiscard]] const SemanticType *
mirConcretePackElementType(const MirBody &body, const MirPlace &place);

// Identity-only projection containment using the same carrier/value forwarding
// as loan verification. This is not a liveness or access permission proof.
[[nodiscard]] bool mirCanonicalPlaceContains(const MirBody &body,
                                             MirPlaceId parent,
                                             MirPlaceId child);

enum class MirVerificationComponent : std::uint8_t {
  BodyLocal = 1U << 0U,
  ProgramContracts = 1U << 1U,
  EffectSummaries = 1U << 2U,
};

using MirVerificationComponents = std::uint8_t;

[[nodiscard]] constexpr MirVerificationComponents
mirVerificationComponent(MirVerificationComponent component) {
  return static_cast<MirVerificationComponents>(component);
}

inline constexpr MirVerificationComponents requiredMirVerificationComponents =
    mirVerificationComponent(MirVerificationComponent::BodyLocal) |
    mirVerificationComponent(MirVerificationComponent::ProgramContracts) |
    mirVerificationComponent(MirVerificationComponent::EffectSummaries);

// The public facade admits only the complete component set. The explicit mask
// exists for controlled verification tests and fails closed when a component
// is omitted or an unknown bit is supplied.
[[nodiscard]] MirVerificationResult verifyMirProgram(
    const MirProgram &program,
    MirVerificationComponents components = requiredMirVerificationComponents,
    mir_detail::VerificationSession *reuse = nullptr);
[[nodiscard]] MirVerificationResult
verifyMirEffectSummaries(const MirProgram &program);

// Verifies that `optimized` is exactly `source` plus rewrites admitted by the
// controlled MIR editor. Every transformation record is treated as an
// untrusted claim and replayed through the canonical rewrite authority.
[[nodiscard]] MirVerificationResult
verifyMirOptimizationCoherence(const MirProgram &source,
                               const MirProgram &optimized,
                               const std::vector<MirTransformRecord> &records);

} // namespace lang
