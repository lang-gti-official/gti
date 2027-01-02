#pragma once

#include "gti/mir.h"
#include "gti/mir_verifier.h"
#include "mir_carrier_flow.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace lang::mir_detail {

// Which argument supplies each reference that the constructor's object stores,
// for a program that omits the body: " f:" and a row for each stored reference
// of the class, or nothing if there are none. No value if an origin has no name
// there.
[[nodiscard]] std::optional<std::string>
constructorBorrowRecord(const MirProgram &program,
                        const MirConstructorInstance &constructor);

// A ramp retains typed input occurrences, not one uniform access for all
// references nested inside an object. Parameter indices are zero-based;
// receiver is a separate occurrence. ValueDependencies transfers the value's
// complete dependency set, preserving each nested loan's original access.
struct AsyncTaskInput {
  enum class Source { Receiver, Parameter };
  enum class Retention { Reference, ValueDependencies };
  Source source = Source::Parameter;
  std::size_t parameter = 0; // Only meaningful for Parameter.
  SemanticType type = SemanticType::Unknown;
  Retention retention = Retention::ValueDependencies;
  std::optional<AccessMode> access; // Exactly for Reference.
  friend bool operator==(const AsyncTaskInput &,
                         const AsyncTaskInput &) = default;
};

// Derives inputs from concrete types, independently of returnBorrow* metadata.
// nullopt is incomplete or unsupported concrete type evidence; an empty vector
// means no eligible parameter under the verifier rule.
[[nodiscard]] std::optional<std::vector<AsyncTaskInput>>
asyncTaskRetainedParameters(const MirProgram &program,
                            const std::vector<SemanticType> &parameters);

struct AsyncTaskContract {
  MirBodyAddress callee;
  SemanticType taskType = SemanticType::Unknown;
  SemanticType resultType = SemanticType::Unknown;
  std::vector<AsyncTaskInput> inputs; // Receiver first, then parameter order.
  friend bool operator==(const AsyncTaskContract &,
                         const AsyncTaskContract &) = default;
};

// Requires canonical program identity/shape (excluding recorded borrow
// summaries). Recursive/opaque type shapes and consuming receivers currently
// refuse. Type validation memoizes completed shapes and refuses at 4096 visits
// or depth 64; exceeding these observation bounds never yields partial
// evidence. A description of the direct ramp's retention obligation, NOT
// evidence that its resume body, frame, cleanup, or recorded return-borrow
// summary is valid. A consumer must also verify those facts. No concrete
// call-site operands or region-slot numbers are inferred here. Task-only
// retention does not describe the dependencies of the eventual result, which
// need their own body proof.
[[nodiscard]] std::optional<AsyncTaskContract>
describeAsyncTaskContract(const MirProgram &program,
                          const MirFunctionInstance &function);
[[nodiscard]] std::optional<AsyncTaskContract>
describeAsyncTaskContract(const MirProgram &program,
                          const MirLambdaInstance &lambda);

// Every reachable normal return copies the whole value behind one shared
// reference formal. This proves contents forwarding, not a borrow of the
// formal's referent storage. Unknown or mixed return shapes have no proof.
[[nodiscard]] std::optional<std::size_t>
copiedReferenceParameter(const MirFunctionInstance &function);

// Validate the selected process-runtime operation against its exact native
// declaration and target. None is valid but grants no runtime contract.
[[nodiscard]] bool
exactProcessMemoryRuntimeFunction(const MirProgram &program,
                                  const MirFunctionInstance &function);

// Read-only verification acceleration, never proof authority. The body must
// remain immutable for this scope. Nested scopes reuse the same body's index
// or restore the previous body's index. No index survives an editor mutation.
class MirBodyReadScope {
public:
  explicit MirBodyReadScope(const MirBody &body);
  ~MirBodyReadScope();
  MirBodyReadScope(const MirBodyReadScope &) = delete;
  MirBodyReadScope &operator=(const MirBodyReadScope &) = delete;

private:
  struct Index;
  static thread_local const Index *current;
  const Index *previous;
  std::unique_ptr<Index> owned;
  friend std::optional<std::span<const MirValue *const>>
  indexedSourceValues(const MirBody &, HirValueId);
  friend std::optional<const MirInstruction *>
  indexedInstruction(const MirBody &, const MirBlock &, MirInstructionId);
};
// nullopt means no applicable index: the caller retains its scan semantics.
[[nodiscard]] std::optional<std::span<const MirValue *const>>
indexedSourceValues(const MirBody &body, HirValueId source);
[[nodiscard]] std::optional<const MirInstruction *>
indexedInstruction(const MirBody &body, const MirBlock &block,
                   MirInstructionId id);

// Validate the semantic representation witness against the executable null
// path, without interpreting the non-null destructor or inspecting source.
[[nodiscard]] bool nullGuardedDestructor(const MirProgram &program,
                                         const MirClassInstance &owner);

using ::lang::MirDebugPoint;

using ::lang::MirDebugAvailabilityReason;
using ::lang::MirDebugReadability;

struct MirExistingPlaceQuery {
  MirPlaceId place = 0;
  MirDebugPoint point;
  friend bool operator==(const MirExistingPlaceQuery &,
                         const MirExistingPlaceQuery &) = default;
};

struct MirExistingPlaceFact {
  MirExistingPlaceQuery request;
  MirDebugReadability readability = MirDebugReadability::Unknown;
  MirDebugAvailabilityReason reason = MirDebugAvailabilityReason::Unproven;
};

struct MirExistingPlaceQueryBatch {
  MirVerificationResult verification;
  std::vector<MirExistingPlaceFact> requested;
  // A positive interval cannot cross these canonical inactive/consuming cuts.
  std::vector<MirExistingPlaceQuery> requiredStops;
};

// Fresh observations of the verifier's canonical transfers. This transient
// result is not a proof token and cannot authorize a lowered snapshot.
[[nodiscard]] MirExistingPlaceQueryBatch
verifyMirBodyWithPlaceQueries(const MirBody &body, std::size_t owner,
                              std::span<const MirExistingPlaceQuery> requests);

struct MirDebugEntryPlaces {
  MirVerificationResult verification;
  std::vector<MirPlaceId> initialized;
};
// Exact concrete formal/receiver entry facts, not a lifetime or borrow proof.
// The program-aware query combines these fresh facts with canonical body flow.
[[nodiscard]] MirDebugEntryPlaces debugEntryPlaces(const MirProgram &program,
                                                   MirBodyAddress address);
[[nodiscard]] MirExistingPlaceQueryBatch
verifyMirBodyWithPlaceQueries(const MirProgram &program, MirBodyAddress address,
                              std::span<const MirExistingPlaceQuery> requests);

// Shape of one closed consuming-arm setup: cache every payload address, retire
// one exact dependency group, then publish its successor bindings. This is not
// authority by itself: body flow must observe the old group alive, and program
// verification must prove the sealed field inventory and complete origin sets.
struct MirSelectedReferenceHandoff {
  MirBlockId block = 0;
  MirPlaceId carrier = 0;
  MirLoanId group = 0;
  MirInstructionId retirement = 0;
  std::size_t endPosition = 0;
  std::vector<MirLoanId> successors;
};
[[nodiscard]] std::optional<MirSelectedReferenceHandoff>
selectedReferenceHandoff(const MirBody &body, const MirLoan &selected);

// Concrete complete object representation, independent of any lifetime action.
[[nodiscard]] bool completeObjectType(const MirProgram &program,
                                      const SemanticType &type);

// Trivial generated default and same-type copy/move construction have no
// source constructor target. The program verifier checks the class's exact
// special-member policy, including the absence of a required default schedule.
// Allocation and staged input ownership still have distinct MIR identities.
[[nodiscard]] bool
generatedUniqueConstruction(const MirInstruction &instruction);

// A zero-input ordinary Construct explicitly represents generated default
// construction without a source constructor instance. An unexplained Call is
// never construction authority. This is only its producer shape:
// program verification must prove the exact owner's generated policy and
// absence of a required initializer schedule, while ordinary materialization,
// full-expression drop, and call-loan verification remain mandatory.
[[nodiscard]] bool
generatedDefaultConstruction(const MirInstruction &instruction);

// Whether this call takes a finished task's result from its frame.
[[nodiscard]] inline bool taskTake(const MirInstruction &instruction) {
  return instruction.kind == MirInstructionKind::Call &&
         instruction.intrinsic == IntrinsicKind::AsyncTaskTake &&
         !instruction.functionTarget && !instruction.constructorTarget &&
         !instruction.lambdaTarget && !instruction.bodyTarget;
}

// A passive union's one-input first-field initialization is independent of
// generated default construction. Prove its exact concrete owner, overlapping
// field layout, first field type and neutral construction metadata. This does
// not grant source-call, cleanup, borrow or precise effect authority.
[[nodiscard]] bool
passiveUnionFieldConstruction(const MirProgram &program,
                              const MirInstruction &instruction);

// Only passive scalar destinations participate. NotApplicable grants no
// reference, aggregate, text, callable or ownership-return authority. Existing
// initialization conversion policy owns eligibility. Copy/Move bind the source
// type to their exact selected place; ordinary operand and availability
// verification remains mandatory.
enum class MirScalarReturnConversion {
  NotApplicable,
  Exact,
  Initialization,
  Invalid
};
[[nodiscard]] MirScalarReturnConversion
scalarReturnConversion(const MirBody &body, const MirOperand &operand);

// Runtime representation queries have no runtime input and cannot acquire
// ownership or borrow authority merely by naming a type.
[[nodiscard]] bool objectLayoutQuery(const MirProgram &program,
                                     const MirInstruction &instruction);
// Exact explicit-failure call, including its authorized failure-site outcome.
[[nodiscard]] bool explicitFailure(const MirProgram &program,
                                   const MirInstruction &instruction);

// Exact raw-address lifetime end. Cleanup/failure recipes are independently
// derived by the program verifier; this query checks the operation's shape.
[[nodiscard]] bool objectDestroy(const MirProgram &program,
                                 const MirInstruction &instruction);
// Unsafe address validity is the caller's obligation; this shape binds the
// transferred value to an explicit mutable storage-owner borrow.
[[nodiscard]] bool objectRelocateOwned(const MirProgram &program,
                                       const MirInstruction &instruction);
[[nodiscard]] bool objectInitializeOwned(const MirProgram &program,
                                         const MirInstruction &instruction);
[[nodiscard]] bool objectConstruct(const MirProgram &program,
                                   const MirInstruction &instruction);
[[nodiscard]] bool constantCharacterStorage(const MirProgram &program,
                                            const MirInstruction &instruction);
[[nodiscard]] bool objectRelocate(const MirProgram &program,
                                  const MirInstruction &instruction);
[[nodiscard]] bool objectTake(const MirProgram &program,
                              const MirInstruction &instruction);

// Inert, const-preserving typed/erased address conversion; never a borrow or
// an assertion that the pointee is initialized, aligned, live or writable.
[[nodiscard]] bool rawPointerConversion(const MirInstruction &instruction);

// The runtime address comes from operand zero; the checked lifetime and
// access authority come from the explicit witness in operand one.
[[nodiscard]] const MirLoan *
rawBorrowResultLoan(const MirBody &body, const MirInstruction &instruction);
// Whether that loan also records its witness as its parent. The native judgment
// relates the two by itself; the earlier checker reads this record.
[[nodiscard]] bool rawBorrowNamesWitness(const MirBody &body,
                                         const MirInstruction &instruction);

// Whether an override may stand for the method that a call names. The call
// keeps every supplier of the root's result borrowed, so the override may
// borrow from fewer of them, and a text may borrow from none.
[[nodiscard]] bool overrideKeepsRootBorrow(const MirFunctionInstance &target,
                                           const MirFunctionInstance &root);

// Abstract dependencies of an opaque storage owner, proved by an exact
// owner-aware read and kept separate from the physical reference entry.
// With no program, checks the local edge shape only; whole-program callers
// additionally trace static helper/formal chains to the concrete primitive.
[[nodiscard]] bool ownedContentEntry(const MirBody &body, const MirLoan &loan,
                                     const MirProgram *program = nullptr);
// Whether a function reads the contents that its receiver, or this argument,
// owns: its body proves one of those entries, or did when it was recorded.
[[nodiscard]] bool readsOwnedContents(const MirProgram &program,
                                      const MirFunctionInstance &function,
                                      std::optional<std::size_t> parameter);
[[nodiscard]] const MirLoan *
erasedReferenceResultLoan(const MirProgram &program, const MirBody &body,
                          const MirInstruction &instruction);
// A restored borrow-carrying referent retains the exact opaque checked
// witness. This body-local query traces explicit restore publications and
// transfers only; program verification separately proves the concrete
// intrinsic/helper contract and complete reference-field paths.
[[nodiscard]] const MirInstruction *
restoredBorrowAuthority(const MirBody &body, const MirLoan &loan);
// Program-wide proof that one restored-reference call is backed by an exact,
// finite source-helper chain ending at the checked restore intrinsic. This is
// the verifier's authority for the call's opaque witness, type, fields, access
// and argument origin; a summary flag or public helper name is never enough.
[[nodiscard]] bool
verifiedReferenceRestoreCall(const MirProgram &program, const MirBody &body,
                             const MirInstruction &instruction);
// Nonempty, exact local reference aliases of a CallResult. Every alias has
// one dominating Initialize from this loan, after its unique typed producer
// and before consumerPosition; its pointer storage is never reseated, moved,
// copied, addressed or passed to another operation. Returns that exact
// producer. Ordinary call, type, provenance and live-loan verification remain
// mandatory; this query proves alias storage identity, not independent escape
// authority.
[[nodiscard]] const MirInstruction *
callResultReferenceAliases(const MirBody &body, const MirLoan &loan,
                           const MirBlock &consumer,
                           std::size_t consumerPosition);
// Direct caller-owned restoration shape, usable while lowering an incomplete
// CFG. It grants no escape authority without the complete alias/order proof.
[[nodiscard]] bool restoredReferenceReturnWitness(const MirBody &body,
                                                  const MirLoan &loan);
// A named restored reference may publish only the same direct caller-owned
// opaque witness. This adds no origin or lifetime to the alias identity proof.
[[nodiscard]] bool restoredReferenceReturnAliases(const MirBody &body,
                                                  const MirLoan &loan,
                                                  const MirBlock &consumer,
                                                  std::size_t consumerPosition);
// Exact safe GTI invocation signature and stateless selected body. These are
// language-call boundaries, not native C function-pointer adaptation.
[[nodiscard]] const SemanticType *
functionPointerSignature(const MirProgram &program, const SemanticType &type);
// A reference field may bind the exact reference returned by an ordinary
// checked helper. This correlates the initializer call, argument-origin
// contract and escaping Stored publication without assuming equal referent
// types or replacing execution of the helper with its input address.
[[nodiscard]] const MirInstruction *
referenceInitializerCall(const MirProgram &program,
                         const MirConstructorInstance &constructor,
                         const MirConstructorInitializer &initializer);
// The formal a return-origin contract names, by expanded parameter position.
// Instance parameter lists are expanded per element and a concrete pack's
// elements repeat the pack binding, so the origin is the binding plus the
// element's position within that binding; whether the binding is a pack is a
// fact of its place type, which callers consult.
struct MirReturnOriginFormal {
  HirBindingId binding = 0;
  std::size_t elementWithinBinding = 0;
};
[[nodiscard]] std::optional<MirReturnOriginFormal>
returnOriginFormal(std::span<const SemanticType> parameterTypes,
                   std::span<const HirBindingId> parameterBindings,
                   std::size_t expandedIndex);
// A text result that returns one direct text field of its origin formal or
// receiver (L-OWN-02). It carries the dependency the caller's value holds in
// that field; inside the callee the field's text is ownerless, so no loan
// names the origin there. TextContracts proves the returned field.
[[nodiscard]] bool textFieldResult(const SemanticType &returnType,
                                   BorrowOriginKind origin,
                                   std::size_t parameter,
                                   std::span<const BorrowedFieldOrigin> fields);

// Text that a call copies out of the one field its contract names, from a
// parameter or the receiver of this body, or from an object inside of it. The
// caller owns that text, so the call has no loan here.
[[nodiscard]] bool callerTextResult(const MirBody &body,
                                    const MirInstruction &call);

[[nodiscard]] bool functionPointerOperation(const MirProgram &program,
                                            const MirInstruction &instruction);
// Unsafe raw text assertions retain a checked witness without assigning
// ownership or validity to the address itself. The exact ordered input
// stages and resulting loan source are shared by verification and emission.
[[nodiscard]] const MirLoan *
textAddressResultLoan(const MirBody &body, const MirInstruction &instruction,
                      const MirProgram *program = nullptr);
// A distinct loan-rooted address retains either descendant provenance or a
// parallel read-only loan over the identical source/dependencies. Check typed
// call publication too; this proves identity and access, never liveness or
// permission to use a suspended loan.
[[nodiscard]] bool referenceAddressRetainsLoan(const MirBody &body,
                                               const MirPlace &address,
                                               const MirLoan &retained);

// A stable, checked field projection through an entry reference parameter is
// still caller-owned. This establishes owner containment, not the referent
// address or permission to escape; call publication and loan flow prove those.
[[nodiscard]] bool referenceParameterContainsPlace(const MirBody &body,
                                                   const MirLoan &parameter,
                                                   MirPlaceId place);

// The exact stored field reached by a local alias and its by-value formal's
// entry loan. The formal's own storage cannot supply a returned reference.
struct MirStoredFieldAlias {
  const MirLoan *entry;
  MirPlaceId referent;
};
[[nodiscard]] std::optional<MirStoredFieldAlias>
byValueFormalStoredFieldAlias(const MirBody &body, const MirLoan &alias);

// A place rooted at a reference formal whose first indirection past the
// formal's referent crosses one of `group`'s designated stored references,
// followed only by fields and further indirections. The formal's entry Stored
// group owns that referent and every reference it stores; the formal's own
// Parameter loan does not contain it.
[[nodiscard]] bool storedGroupReachesProjections(
    const MirLoan &group, const std::vector<MirPlaceProjection> &projections);

// Publish an exact runtime alias of an entry-reference dependency. A unique,
// dominating initializer chain must establish its typed address, and the return
// expression must identify the selected alias. Shared by verification and
// backend admission; carrier membership alone never proves the referent.
[[nodiscard]] bool
referenceParameterReturnPublication(const MirBody &body, const MirBlock &block,
                                    const MirInstruction &instruction);

// Prove the runtime address separately from the result lifetime authority.
[[nodiscard]] bool storedMemberReturnAddress(const MirBody &body,
                                             const MirBlock &block,
                                             const MirInstruction &instruction,
                                             const MirLoan &retained);

// Recognize the exact, single-use signed-minimum literal schedule shared by
// native emission and constant execution. Ordinary runtime negation is not
// interchangeable with this failure-free literal formation.
[[nodiscard]] const MirInstruction *
fusedSignedMinimumLiteral(const MirBody &body, const MirInstruction &negation);
[[nodiscard]] const MirInstruction *
fusedSignedMinimumNegation(const MirBody &body, const MirInstruction &carrier);

// Whether a function calls this parameter at most once, itself or through the
// functions that it forwards it to.
[[nodiscard]] bool callsParameterOnce(const MirProgram &program,
                                      HirFunctionInstanceId function,
                                      std::size_t parameterIndex);

[[nodiscard]] const MirInstruction *definitionFor(const MirBody &body,
                                                  MirValueId value);
// Recover a cleanup-bound carrier's original publication after subsequent
// moves changed its current carrier list. This proves identity, not liveness;
// ordinary ownership/loan dataflow still checks availability at each use.
[[nodiscard]] bool bindingReceivedStoredLoan(const MirBody &body,
                                             HirBindingId binding,
                                             MirLoanId dependency,
                                             std::size_t depth = 0);
[[nodiscard]] std::optional<MirPlaceId>
borrowSourceForPlace(const MirBody &body, MirPlaceId place, std::size_t depth);
[[nodiscard]] std::optional<MirPlaceId>
borrowSourceForOperand(const MirBody &body, const MirOperand &operand,
                       std::size_t depth = 0);
[[nodiscard]] std::optional<MirPlaceId>
borrowSourceForValue(const MirBody &body, MirValueId value, std::size_t depth);
// Whether `loan` protects `place`: its source or an additional source contains
// the place, with all possible carried groups supplied for each binding.
// Ambiguous origins cannot establish one exact protected referent.
// A Stored group protects only places reached through a dereference past its
// source, since it retains what the source's stored references point at.
[[nodiscard]] bool loanProtectsPlace(
    const MirBody &body, MirLoanId loan, MirPlaceId place,
    const std::unordered_map<HirBindingId, std::vector<MirLoanId>> &carried);

// A retired local Stored capability may still name a caller-owned referent.
// This proves only physical extent; the return signature must separately admit
// the formal as a supplier, and carrier flow must prove the value carries it.
// RFC 0003 M6: whether a by-value value of this type may hold borrows that no
// stored-reference path of its type describes.
[[nodiscard]] bool opaqueBorrowResult(const MirProgram &program,
                                      const SemanticType &type);
// RFC 0003 M6: whether a class both stores a reference and holds such borrows.
[[nodiscard]] bool storedAndOpaqueBorrows(const MirProgram &program,
                                          const SemanticType &type);
// RFC 0003 M6: whether a reference formal of type `parameter` supplies such a
// result only with what its referent holds: no reference the result may keep
// can designate the referent or any storage it owns. A caller then relays the
// referent's contents from the callee's return relation instead of borrowing
// the referent, as Rust's `fn cl<'a>(v: &Vec<P<'a>>) -> Vec<P<'a>>` ties its
// result to 'a and not to the borrow of `v`.
[[nodiscard]] bool
opaqueResultLendsReferentContents(const MirProgram &program,
                                  const SemanticType &result,
                                  const SemanticType &parameter);
[[nodiscard]] bool callerOwnedSharedContents(const MirBody &body,
                                             const MirLoan &loan);
// RFC 0003 M6: the stored groups that a temporary, or an argument prepared for
// a call, holds when its type does not name its borrows: its call's own group,
// or those of the temporaries that moved into it, as in `Bag(views(x))`.
[[nodiscard]] std::vector<MirLoanId> temporaryHeldGroups(const MirBody &body,
                                                         const MirPlace &place);
// RFC 0003 M6: whether `place` is a referent an immutable by-value carrier
// formal's entry group designates: the formal, then exactly one of the group's
// reference-field paths, then the dereference of that reference. The caller
// owns that referent; the formal holds only a copy of the reference.
[[nodiscard]] bool entryDesignatedReferent(const MirBody &body,
                                           MirPlaceId place);
// RFC 0003 M6: whether every path of a multi-path capability names storage the
// caller owns, each at its own access: a place in a reference formal's referent
// or the receiver, an entry-designated referent, or a reborrow of either. The
// opaque-return proof checks each path's supplier.
[[nodiscard]] bool callerOwnedOpaqueContents(const MirBody &body,
                                             const MirLoan &loan);
// A by-value text formal's view storage ends at the return, while its checked
// text owner remains with the caller. This proves that exact distinction for
// a retained read-only group; the caller's result relation is checked apart.
[[nodiscard]] bool callerOwnedTextContents(const MirBody &body,
                                           const MirLoan &loan);
// Locals a call may have written, and the groups they hold. A call can leave
// a borrow of its argument's own storage in that argument, or, through a
// constructor, a borrow flow does not follow. What flow knows such a local
// holds is therefore not all that it may refer to.
struct CallWrittenContents {
  std::set<HirBindingId> locals;
  std::unordered_set<MirLoanId> groups;
};
[[nodiscard]] CallWrittenContents
callWrittenContents(const MirBody &body, const MirCarrierFlow &flow);
// The formals, or the receiver, that own everything a shared group of a record
// borrows, or nothing if this body owns any of it or an owner is unknown. The
// return signature must admit each of them, as for callerOwnedSharedContents.
[[nodiscard]] std::optional<std::vector<MirCarrierRoot>>
callerOwnedSharedSuppliers(const MirBody &body, const MirLoan &loan);
// Whether a Return loan takes over everything `group` protects: the same
// owners, at the same access.
[[nodiscard]] bool publishesWholeGroup(const MirLoan &published,
                                       const MirLoan &group);

} // namespace lang::mir_detail
