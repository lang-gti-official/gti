#pragma once

#include "gti/class_type_index.h"
#include "gti/failure_metadata.h"
#include "gti/hir.h"
#include "gti/optional_payload.h"
#include "gti/region_relations.h"
#include <map>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {
namespace mir_detail {
struct StagedProgramIdentity;
struct StagedProgramCodec;
struct AsyncFrameLowering;
} // namespace mir_detail

using MirBlockId = std::size_t;
using MirPlaceId = std::size_t;
using MirLoanId = std::size_t;
using MirInstructionId = std::size_t;
using MirValueId = std::size_t;
using MirTemporaryId = std::size_t;
using MirDropObligationId = std::size_t;
using MirFailureRecordId = std::size_t;
using MirHostedStartupOperationId = std::size_t;
using MirNativeCallbackAdapterId = std::size_t;
using MirThreadTaskAdapterId = std::size_t;

struct MirFullExpression {
  HirFullExpressionId id = 0;
  HirFullExpressionId hirExpression = 0;
  HirStatementId statement = 0;
  std::size_t constructorInitializer = 0;
  std::vector<HirValueId> roots;

  friend bool operator==(const MirFullExpression &,
                         const MirFullExpression &) = default;
};

enum class MirCleanupBoundaryKind {
  Normal,
  Failure,
  Count,
};

struct MirCleanupBoundary {
  std::size_t id = 0;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  MirCleanupBoundaryKind kind = MirCleanupBoundaryKind::Normal;
  std::vector<MirDropObligationId> obligations;

  friend bool operator==(const MirCleanupBoundary &,
                         const MirCleanupBoundary &) = default;
};

enum class MirBodyKind {
  Module,
  FieldInitializers,
  StaticFieldInitializers,
  Function,
  Constructor,
  Destructor,
  Lambda,
  HostedStartup,
  ThreadLocalInitializer,
};

// Stable program-local address of one MIR body. `owner` is zero only for the
// module body. HostedStartup uses the exact nonzero entry function instance;
// every other kind uses its corresponding concrete instance ID.
struct MirBodyAddress {
  MirBodyKind kind = MirBodyKind::Module;
  std::size_t owner = 0;

  friend bool operator==(const MirBodyAddress &,
                         const MirBodyAddress &) = default;
};

enum class MirTransformKind {
  ReplaceInstruction,
  RemoveInstruction,
  ReplaceTerminator,
  RemoveBlock,
  PromotePlace,
  DischargeSafetyCheck,
  DevirtualizeCall,
  // Draft RFC 0015: the mandatory frame lowering of one async function. The
  // record names the function's body; coherence re-runs the deterministic
  // transform on source MIR and requires the identical result.
  AsyncFrame,
  Count,
};

enum class MirTransformProofKind {
  IdentityFold,
  ComputeFold,
  SparseConstant,
  BranchFold,
  UnreachableBlock,
  DeadUnusedComputation,
  ScalarPromotion,
  BoundsRange,
  ArithmeticRange,
  ExactReceiver,
  // The receiver is a caller-provided reference parameter whose referent
  // class is exact on every visible call of a closed function.
  ExactParameterReceiver,
  // Replaying the frame lowering on source MIR reproduces this body, frame
  // table and record exactly.
  AsyncFrameReplay,
  Count,
};

enum class MirSafetyCheckFamily : std::uint8_t {
  Bounds,
  ArithmeticOverflow,
  ArithmeticDomain,
  Count,
};

[[nodiscard]] constexpr std::string_view
mirSafetyCheckFamilyName(MirSafetyCheckFamily family) {
  switch (family) {
  case MirSafetyCheckFamily::Bounds:
    return "bounds";
  case MirSafetyCheckFamily::ArithmeticOverflow:
    return "arithmetic-overflow";
  case MirSafetyCheckFamily::ArithmeticDomain:
    return "arithmetic-domain";
  case MirSafetyCheckFamily::Count:
    return "invalid";
  }
  return "invalid";
}

// A backend may omit exactly this source-defined failure outcome. The
// optimizer attaches discharges only through the controlled MIR editor, and
// optimization coherence independently re-derives every attached outcome.
// Retaining the outcome identity, rather than a broad "cannot fail" bit,
// permits an instruction with unrelated failure modes to stay checked.
struct MirSafetyDischarge {
  MirSafetyCheckFamily family = MirSafetyCheckFamily::Count;
  std::size_t origin = 0;
  DefinedFailureOutcome outcome;

  friend bool operator==(const MirSafetyDischarge &,
                         const MirSafetyDischarge &) = default;
};

// Analyses whose exact facts justify one optimizer transformation. These are
// proof inputs, not cache-preservation claims; the optimizer's analysis manager
// owns invalidation separately.
struct MirTransformRequiredAnalyses {
  bool valueUses = false;
  bool effects = false;
  bool reachability = false;
  bool dominance = false;
  bool scalarPromotion = false;
  bool safetyChecks = false;
  bool sparseConstants = false;
  // Whole-program closed-world call-site facts (optimization/closed_world).
  bool closedWorld = false;

  friend bool operator==(const MirTransformRequiredAnalyses &,
                         const MirTransformRequiredAnalyses &) = default;
};

// Stable, deterministic evidence for one source-MIR to optimized-MIR edit.
// The verifier treats this record as an untrusted claim and independently
// replays it against canonical source MIR before LoweredProgram construction.
// Backends never receive these records.
struct MirTransformRecord {
  std::string pass;
  MirTransformKind kind = MirTransformKind::ReplaceInstruction;
  MirTransformProofKind proof = MirTransformProofKind::IdentityFold;
  MirBodyAddress body;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  MirPlaceId place = 0;
  HirValueId sourceValue = 0;
  HirStatementId sourceStatement = 0;
  // Replacement payloads are untrusted claims. Coherence replay derives the
  // same literal independently before applying an instruction replacement.
  std::optional<Literal> replacementLiteral;
  std::optional<MirSafetyDischarge> safetyDischarge;
  std::vector<MirBlockId> relatedBlocks;
  std::vector<MirInstructionId> relatedInstructions;
  std::vector<MirValueId> relatedValues;
  std::vector<MirPlaceId> relatedPlaces;
  MirTransformRequiredAnalyses requiredAnalyses;

  friend bool operator==(const MirTransformRecord &,
                         const MirTransformRecord &) = default;
};

[[nodiscard]] bool mirTransformRecordLess(const MirTransformRecord &left,
                                          const MirTransformRecord &right);

// Conservative instruction and callable-body effects. A false field is a
// proof obligation: verification independently derives the least summary that
// the current MIR can justify and rejects an under-approximation. True fields
// may conservatively over-approximate behavior.
struct MirEffectTraits {
  bool readsPlace = false;
  bool writesPlace = false;
  bool readsUnknownMemory = false;
  bool writesUnknownMemory = false;
  bool allocates = false;
  bool invokesRuntime = false;
  bool mayTrap = false;
  bool startsLoan = false;
  bool endsLoan = false;
  bool dependsOnLoan = false;
  bool copiesValue = false;
  bool movesValue = false;
  bool initializesValue = false;
  bool dropsValue = false;
  bool invokesUserCode = false;
  bool targetDependent = false;
  bool maySynchronize = false;
  bool speculatable = false;
  bool removableWhenUnused = false;
  bool reorderable = false;

  friend bool operator==(const MirEffectTraits &,
                         const MirEffectTraits &) = default;
};

struct MirEffectSummary {
  MirEffectTraits traits;
  bool receiverEscapes = false;
  std::vector<bool> argumentsEscape;

  friend bool operator==(const MirEffectSummary &,
                         const MirEffectSummary &) = default;
};

struct MirProgramEffectSummaries {
  std::vector<MirEffectSummary> functions;
  std::vector<MirEffectSummary> constructors;
  std::vector<MirEffectSummary> destructors;
  std::vector<MirEffectSummary> lambdas;
  std::vector<MirEffectSummary> threadLocalInitializers;

  friend bool operator==(const MirProgramEffectSummaries &,
                         const MirProgramEffectSummaries &) = default;
};

enum class MirPlaceRootKind {
  Binding,
  Symbol,
  This,
  Temporary,
  Value,
  Loan,
};

enum class MirProjectionKind {
  Field,
  Index,
  Dereference,
  RawIndex,
  RawDereference,
  PackElement,
  // A constructor-owned direct base subobject; selection is its concrete
  // HirClassInstanceId. It is not a field symbol or an independent object.
  Base,
};

struct MirPlaceProjection {
  MirProjectionKind kind = MirProjectionKind::Field;
  SymbolId field = 0;
  MirValueId index = 0;
  std::optional<std::uint64_t> constantIndex;
  std::size_t selection = 0;

  friend bool operator==(const MirPlaceProjection &,
                         const MirPlaceProjection &) = default;
};

struct MirPlace {
  MirPlaceId id = 0;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  MirPlaceRootKind root = MirPlaceRootKind::Value;
  HirBindingId binding = 0;
  SymbolId symbol = 0;
  std::size_t capture = 0;
  MirTemporaryId temporary = 0;
  MirValueId value = 0;
  MirLoanId loan = 0;
  std::vector<MirPlaceProjection> projections;
  SemanticType type = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  SemanticTypeTraits traits{};
  HirValueId sourceValue = 0;
  std::optional<PlaceKey> key;
  bool foreignStorage = false;
  bool initiallyAvailable = false;
  // Draft RFC 0015: after frame lowering, the storage of this place's root
  // lives in this slot of the async frame (`MirAsyncFrame::slots`). Storage
  // class only: roots, loans and debug identity are unchanged. Every place
  // with the same root names the same slot.
  std::optional<std::uint32_t> frameSlot;

  friend bool operator==(const MirPlace &, const MirPlace &) = default;
};

enum class MirOperandKind {
  Value,
  Constant,
  Address,
  Copy,
  Move,
  BorrowRead,
  BorrowWrite,
  Loan,
};

struct MirOperand {
  MirOperandKind kind = MirOperandKind::Value;
  MirValueId value = 0;
  // A Loan operand may additionally retain the exact runtime address source
  // for reference initialization; the loan remains provenance authority.
  MirPlaceId place = 0;
  MirLoanId loan = 0;
  std::optional<Literal> literal;
  SemanticType type = SemanticType::Unknown;

  friend bool operator==(const MirOperand &, const MirOperand &) = default;
};

enum class MirLoanKind {
  Local,
  CallResult,
  Stored,
  Return,
  Parameter,
  // A verifier-owned read-only loan for one fresh value argument, or a
  // read/mutable physical-shell loan for a fresh borrowed-carrier receiver.
  // The latter retains an independent Stored owner dependency. Backends erase
  // its representation; every path ends it immediately after invocation.
  CallArgument,
};

struct MirLoanDependency {
  MirPlaceId source = 0;
  MirLoanId parent = 0;
  std::vector<SymbolId> designatedFields;
  AccessMode access = AccessMode::ReadOnly;
  std::vector<BorrowDependencyCondition> conditions;

  friend bool operator==(const MirLoanDependency &,
                         const MirLoanDependency &) = default;
};

// Complete producer-attached borrow facts. Loan identity remains the authority
// for origin, access and liveness; the set records which typed alternative
// paths can carry those loans, including an explicitly proven empty set.
struct MirBorrowDependencySet {
  std::vector<MirLoanDependency> dependencies;
  std::vector<BorrowAlternativePath> possibleAlternatives;

  friend bool operator==(const MirBorrowDependencySet &,
                         const MirBorrowDependencySet &) = default;
};

// The evaluated reference address is selected from this exact payload
// extraction, not from the first of its possible external owner places.
// This descriptor does not grant a loan: independent dependency/liveness
// verification must establish every possible owner of the selected referent.
struct MirReferenceSelection {
  MirValueId value = 0;
  MirPlaceId carrier = 0;
  // Independently matched to the consumed carrier's complete dependency
  // group. Ending that shell does not end transferred external authority.
  MirLoanId transferredFrom = 0;
  std::vector<SymbolId> fields;
  std::vector<BorrowDependencyCondition> conditions;
  SemanticType reference = SemanticType::Unknown;

  friend bool operator==(const MirReferenceSelection &,
                         const MirReferenceSelection &) = default;
};

struct MirLoan {
  MirLoanId id = 0;
  MirLoanId parent = 0;
  // source/parent protect a reference's physical carrier shell. This
  // independent Stored loan protects its inherited external owners without
  // transferring ownership, suspending the dependency, or increasing access.
  MirLoanId storedDependency = 0;
  MirLoanKind kind = MirLoanKind::Local;
  MirPlaceId source = 0;
  // Each extra stored dependency retains its own provenance and permission.
  // Abstract entry dependencies designate a field rather than a concrete
  // caller place; concrete dependencies name their body-local source place.
  std::vector<MirLoanDependency> additionalDependencies;
  std::optional<MirReferenceSelection> referenceSelection;
  AccessMode access = AccessMode::ReadOnly;
  HirValueId producedBy = 0;
  std::vector<HirBindingId> carriers;
  SymbolId storedField = 0;
  // Exact nominal field path ending at the reference this loan designates.
  // Unlike storedField (a constructor storage target), this is provenance
  // metadata for a by-value carrier dependency and has no backend
  // representation.
  std::vector<SymbolId> designatedFields;
  // Exact active-alternative requirements for the primary dependency. These
  // are structural provenance, not runtime reads of inactive payloads.
  std::vector<BorrowDependencyCondition> conditions;
  // An owned carrier needs this dependency until cleanup, including read-only
  // dependencies used by source destructors. EndBorrow follows the exact Drop
  // or verified ownership transfer on every normal and failure edge. This
  // retention bit grants no mutable access or mutex-release authority.
  bool lifecycleBound = false;
  // A two-phase mutable call-result loan reserves one stable target place at
  // its producing call, but does not become exclusive until the unique
  // ActivateBorrow instruction immediately before the committing write.
  // Reads may overlap the reservation; writes, raw invalidation, escape, and
  // activation with a live overlapping loan are rejected by MIR verification.
  bool twoPhase = false;
  // Produced through exclusive access to what it borrows: a call or
  // construction that lends a read-only source of its result from a `mut`
  // receiver or a `mut T&` argument (mirCallBorrowsExclusiveInput). That
  // exclusive access lasts while this loan or anything derived from it is
  // live, so every other access to its sources conflicts with it, reads
  // included. The fact covers the loan, not one source: a loan that also
  // borrows another source read-only from a shared input keeps that source
  // exclusive too. `access` still bounds what the loan itself permits: a
  // `T&` result stays read-only.
  bool exclusiveSource = false;
  bool entry = false;
  bool escapes = false;

  // Whether every other access to this loan's sources conflicts with it
  // while it is live: it grants mutable access or was produced through
  // exclusive access. This is a conflict mode, not a permission.
  [[nodiscard]] bool excludesOtherAccess() const {
    return access == AccessMode::Mutable || exclusiveSource;
  }

  [[nodiscard]] bool protectsSource(MirPlaceId place) const {
    if (source == place)
      return true;
    for (const auto &dependency : additionalDependencies)
      if (dependency.source != 0 && dependency.source == place)
        return true;
    return false;
  }

  [[nodiscard]] std::vector<MirPlaceId> additionalSources() const {
    std::vector<MirPlaceId> result;
    for (const auto &dependency : additionalDependencies)
      if (dependency.source != 0)
        result.push_back(dependency.source);
    return result;
  }

  [[nodiscard]] std::vector<std::vector<SymbolId>>
  additionalDesignatedFields() const {
    std::vector<std::vector<SymbolId>> result;
    for (const auto &dependency : additionalDependencies)
      if (!dependency.designatedFields.empty())
        result.push_back(dependency.designatedFields);
    return result;
  }

  friend bool operator==(const MirLoan &, const MirLoan &) = default;
};

enum class MirDropObligationKind {
  Binding,
  Value,
  PreparedParameter,
  // A completed constructor subobject transferred into `this`. Explicit
  // constructor stages arm it through their stage-completing Initialize or
  // Reparent. Declaration-field defaults executed by the selected constructor
  // follow that same rule; defaults completed by a separate verified field
  // initializer schedule enter the constructor body already active. Every
  // defined-failure edge drains the active set in reverse construction order,
  // and normal completion retires it by transfer to the caller.
  // Compiler-generated: it has no HIR obligation or full-expression identity.
  // Constructor bodies use the exact This-rooted field place; the owning
  // field-initializer schedule uses that field's exact binding-rooted place.
  ConstructionRollback,
  // Storage for one not-yet-constructed unique-owner pointee. This generated
  // obligation only deallocates bytes: it never invokes the pointee's cleanup.
  // AllocateObject arms it, construction failure drops it, and successful
  // construction transfers it into the ordinary owning result.
  ObjectAllocation,
  // A completed return operand in the caller-provided destination, still
  // owned by this invocation until its remaining cleanup succeeds. Reparent
  // arms it from the exact Value obligation; only the final Return may
  // transfer it out. Failure before publication drops it first.
  // Generated, with no HIR obligation or full-expression lifetime of its own.
  ReturnResult,
};

// A homogeneous fixed-array drop walks these extents in reverse lexicographic
// order and applies the leaf cleanup descriptor to every element. Keeping the
// concrete shape in MIR avoids asking a backend to rediscover aggregate
// lifetime semantics from its chosen array representation.
struct MirFixedArrayDropSchedule {
  std::vector<std::size_t> extents;
  SemanticType leafType = SemanticType::Unknown;
  std::optional<HirClassInstanceId> leafClassInstance;

  friend bool operator==(const MirFixedArrayDropSchedule &,
                         const MirFixedArrayDropSchedule &) = default;
};

struct MirDropType {
  SemanticType type = SemanticType::Unknown;
  std::optional<HirClassInstanceId> classInstance;
  std::optional<HirLambdaId> lambdaInstance;
  std::optional<HirDestructorInstanceId> destructor;
  std::optional<MirFixedArrayDropSchedule> fixedArray;
  // Exact pointee cleanup for an owning pointer to a lifecycle-guarded leaf
  // class. The owner may be empty; otherwise Drop invokes this class's source
  // destructor through the failure ABI before releasing the allocation.
  std::optional<HirClassInstanceId> uniquePointeeClass;
  // An owning pointer to a polymorphic class retains the complete allocated
  // object's cleanup selection across upcasts. Dispatch its cleanup through
  // that selection, not the statically named base's subobject recipe.
  bool polymorphicCleanup = false;
  // Selection of this child within its enclosing aggregate schedule. Root
  // descriptors have no selector; a field/base/capture child has exactly one.
  SymbolId uniqueOwnerField = 0;
  std::optional<HirClassInstanceId> uniqueOwnerBase;
  // Zero-based capture projection within an enclosing closure recipe.
  std::optional<std::size_t> captureIndex;
  // Active-alternative field selection within an enclosing payload enum.
  // Both selectors are present together; fields run in reverse source order.
  std::optional<std::size_t> payloadVariant;
  std::optional<std::size_t> payloadField;
  // A finite back-edge to an enclosing class recipe with this exact
  // classInstance/type. It has no destructor or children of its own. Complete
  // root recipes still contain every reachable source destructor, so their
  // effect target inventory does not need to chase a cyclic native type.
  bool recursiveCleanup = false;
  // Ordered complete active-subobject cleanup. A class runs its guarded source
  // destructor, if present, then children in reverse field order, then base
  // order. A closure destroys active captures in reverse capture order.
  // A unique owner of an aggregate has
  // one unprojected pointee child, followed by allocation release. Source
  // containers use ordinary destructor bodies to schedule element lifetime
  // ends through the general object-lifetime operations. A first
  // failure drains remaining children; a second failure terminates immediately
  // with both records. Entering during failure returns on the first new
  // failure.
  std::vector<MirDropType> aggregate;
  bool requiresActiveCleanup = false;

  friend bool operator==(const MirDropType &, const MirDropType &) = default;
};

struct MirDropObligation {
  MirDropObligationId id = 0;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  HirDropObligationId hirObligation = 0;
  std::size_t constructionOrder = 0;
  MirDropObligationKind kind = MirDropObligationKind::Value;
  MirPlaceId place = 0;
  HirBindingId binding = 0;
  HirValueId value = 0;
  MirValueId generatedValue = 0;
  HirFullExpressionId hirFullExpression = 0;
  HirFullExpressionId fullExpression = 0;
  MirDropType dropType;
  bool initiallyActive = false;

  friend bool operator==(const MirDropObligation &,
                         const MirDropObligation &) = default;
};

enum class MirLifecycleEventKind {
  Initialize,
  Move,
  Reparent,
  Replace,
  TransferOut,
  Drop,
};

struct MirLifecycleEvent {
  MirLifecycleEventKind kind = MirLifecycleEventKind::Initialize;
  MirDropObligationId source = 0;
  MirDropObligationId target = 0;
  bool conditional = false;
  bool failureCleanup = false;

  friend bool operator==(const MirLifecycleEvent &,
                         const MirLifecycleEvent &) = default;
};

enum class MirInstructionKind {
  Compute,
  Load,
  Initialize,
  Assign,
  Modify,
  Move,
  Borrow,
  ActivateBorrow,
  CallInput,
  Call,
  Construct,
  Drop,
  EndBorrow,
  Lifecycle,
  CallBody,
  AllocateObject,
  // Invokes a selected base constructor in place. Completion arms only the
  // base's rollback obligation, never a standalone class result value.
  InitializeBase,
  // Drains a represented destination before its paired Assign commits. The
  // enclosing representation stays live but disarmed/empty, including on
  // failure. RHS ownership is untouched until the success-path Assign.
  CleanupBeforeAssign,
  // Compile-time-only permission transitions for the exact read-only endpoint
  // of a structural mutable range. They do not start/end a lifetime or release
  // resources. Verification binds them to the range inventory and both Invoke
  // continuations before a backend may erase them.
  ParkRangeCursor,
  RestoreRangeCursor,
  EnsureThreadLocal,
  DrainThreadLocals,
  BeginThreadLocals,
  // Draft RFC 0015: the running async frame's waker. Only an async body's
  // await lowering produces it.
  AsyncCurrentWaker,
  // Frame lowering (draft RFC 0015), only in a resume body. AsyncLoadState
  // reads the frame's state number for the entry dispatch. AsyncStoreState
  // records the state, its one constant operand, that the next resumption
  // enters; it immediately precedes that suspension's SuspendReturn.
  // AsyncComplete immediately precedes each Return: that Return publishes its
  // value into the frame's result, marks the frame done and calls
  // `functionTarget`, the recorded completion hook, with the frame itself.
  AsyncLoadState,
  AsyncStoreState,
  AsyncComplete,
  Count,
};

enum class MirCallInputRole {
  Receiver,
  Argument,
};

enum class MirOperation {
  None,
  Literal,
  EnumConstant,
  Aggregate,
  Index,
  Identity,
  Convert,
  Closure,
  NativeCallback,
  FunctionItem,
  PayloadConstruct,
  PayloadExtract,
  AddressOf,
  PointerAdd,
  PointerSubtract,
  PointerDifference,
  Comma,
  Add,
  Subtract,
  Multiply,
  Divide,
  Remainder,
  BitwiseAnd,
  BitwiseOr,
  BitwiseXor,
  ShiftLeft,
  ShiftRight,
  Equal,
  NotEqual,
  Less,
  LessEqual,
  Greater,
  GreaterEqual,
  Positive,
  Negate,
  LogicalNot,
  BitwiseNot,
  Assign,
  AddAssign,
  SubtractAssign,
  MultiplyAssign,
  DivideAssign,
  RemainderAssign,
  BitwiseAndAssign,
  BitwiseOrAssign,
  BitwiseXorAssign,
  ShiftLeftAssign,
  ShiftRightAssign,
  PreIncrement,
  PreDecrement,
  PostIncrement,
  PostDecrement,
  Count,
};

enum class MirLiteralProvenanceKind {
  None,
  Source,
  IdentityFold,
  ComputeFold,
  SparseConstant,
  Count,
};

// Every MIR Compute/Literal instruction says whether it came directly from
// lowering or from a verified optimizer rewrite. A rewrite retains its
// original MIR input rather than asking a backend to recover transformation
// authority from HIR. The provenance is proof-only metadata. An identity
// fold traces its dominating source value through same-typed identities to
// the exact literal. A compute fold retains the folded operation and its
// exact operand values, each of which must dominate the rewritten
// instruction and carry a literal the operation re-evaluates to this
// instruction's literal. A sparse constant retains the original operation and
// the complete SCCP evidence value set; optimization coherence reruns SCCP on
// canonical MIR before accepting it.
struct MirLiteralProvenance {
  MirLiteralProvenanceKind kind = MirLiteralProvenanceKind::None;
  MirValueId sourceValue = 0;
  MirOperation sourceOperation = MirOperation::Literal;
  std::vector<MirValueId> sourceValues;

  friend bool operator==(const MirLiteralProvenance &,
                         const MirLiteralProvenance &) = default;
};

// One consumed operand of a synchronous structured task group. A borrowed
// task retains its existing stored loan through the whole operation, including
// worker cleanup and join-all before either continuation. No handle escapes.
struct MirScopedThreadTask {
  MirThreadTaskAdapterId adapter = 0;
  MirLoanId dependency = 0;

  friend bool operator==(const MirScopedThreadTask &,
                         const MirScopedThreadTask &) = default;
};

struct MirInstruction {
  MirInstructionId id = 0;
  MirInstructionKind kind = MirInstructionKind::Compute;
  // Destructive optimizer removal preserves the stable instruction and
  // result identities as an inert slot. A tombstone has one canonical shape,
  // is never executable, and is admitted only by MIR verification/coherence.
  bool tombstone = false;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  SymbolId threadLocalStorage = 0;
  HirValueId hirValue = 0;
  HirStatementId hirStatement = 0;
  HirValueId callSite = 0;
  // One-based source constructor-initializer stage. This is zero for every
  // instruction outside a constructor prologue and lets verification and a
  // backend bind a field/base initialization to its exact MIR schedule without
  // reopening AST expressions.
  std::size_t constructorInitializer = 0;
  std::optional<MirCallInputRole> callInputRole;
  std::size_t callInputIndex = 0;
  HirCallInputKind callInputKind = HirCallInputKind::Value;
  // One-based preparation order for reordered designated constructors only.
  // callInputIndex always identifies the destination parameter.
  std::uint32_t designatedOrdinal = 0;
  // A retained pointee invocation consumes availability of this owning field,
  // not its accessor-result loan. Physical owner cleanup remains active.
  std::optional<MirPlaceId> retainedOwnerPlace;
  bool defaultArgument = false;
  std::optional<MirDropObligationId> preparedParameterDrop;
  std::optional<MirDropObligationId> successResultDrop;
  // A failure-capable call or construction whose result directly initializes
  // this binding publishes the value only on its Invoke success successor.
  // The successor must contain the unique matching Initialize instruction.
  std::optional<MirPlaceId> successResultDestination;
  UnsafeOperationKind unsafeOperation = UnsafeOperationKind::None;
  // See SemanticModel::vouchedForeignCall.
  bool vouchedForeignCall = false;
  bool rawMemoryAccess = false;
  std::optional<MirValueId> result;
  std::optional<MirPlaceId> destination;
  OptionalPayload<MirOperand> receiver;
  std::vector<MirOperand> operands;
  std::vector<SemanticType> parameterTypes;
  std::vector<SemanticType> closureCaptureTypes;
  std::vector<LambdaCaptureMode> closureCaptureModes;
  std::optional<MirLoanId> loan;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  // Preserve the frontend-selected origins; emission must not infer them.
  std::vector<std::size_t> borrowArguments;
  std::vector<BorrowedFieldOrigin> borrowFields;
  // A construction or call publishes dynamic text arguments into direct text
  // fields under its result loan. Its borrow facts describe this call, not
  // the target's summary.
  bool dependentTextPublication = false;
  // Semantics analyzed this call before its callee's text relays were final
  // (recursion), so each of its text arguments must be ownerless.
  bool provisionalTextRelays = false;
  std::optional<BorrowOriginPlace> borrowPlace;
  bool restoresReferenceResult = false;
  std::vector<RestoredBorrowField> restoredBorrowFields;
  MirOperation operation = MirOperation::None;
  std::optional<Literal> literal;
  MirLiteralProvenance literalProvenance;
  bool programConstantSubstitution = false;
  std::optional<EnumId> enumOwner;
  std::optional<EnumConstant> enumValue;
  std::optional<std::size_t> enumVariant;
  std::optional<std::size_t> payloadIndex;
  std::optional<PayloadExtractionKind> payloadExtractionKind;
  IntrinsicKind intrinsic = IntrinsicKind::None;
  std::optional<FunctionControlContract> intrinsicCallContract;
  // Concrete queried representation; only ObjectSize/ObjectAlignment may
  // carry this field. It is not a runtime argument or a borrow origin.
  OptionalPayload<SemanticType> objectLayoutType;
  bool neverReturns = false;
  bool noNormalBorrowResult = false;
  bool tracksCaller = false;
  std::optional<CallerLocationOrigin> callerLocation;
  FailureSiteId callerLocationSite = 0;
  bool forwardsCallerLocation = false;
  OptionalPayload<SourceLocationLiteral> sourceLocation;
  SynchronizationOperation synchronization;
  DefinedFailureOperation definedFailure;
  // Exact contained element cleanup for general object destruction and
  // explicit optional-slot destruction. The operation retires the slot before
  // executing this recipe; a destructor failure propagates its original record
  // through Invoke.
  OptionalPayload<MirDropType> elementCleanup;
  OptionalPayload<MirDropType> replacementCleanup;
  // Symmetric exact instruction pair: CleanupBeforeAssign <-> Assign.
  MirInstructionId replacementPair = 0;
  std::vector<FailureSiteId> localFailureSites;
  std::vector<MirSafetyDischarge> safetyDischarges;
  CallDispatch dispatch = CallDispatch::Static;
  SemanticType dispatchOwner = SemanticType::Unknown;
  std::optional<HirFunctionInstanceId> functionTarget;
  std::optional<HirFunctionInstanceId> functionPointerFunctionTarget;
  std::optional<HirLambdaId> functionPointerLambdaTarget;
  OptionalPayload<SemanticType> nativeCalleeType;
  std::optional<MirNativeCallbackAdapterId> nativeCallbackAdapter;
  std::optional<MirThreadTaskAdapterId> threadTaskAdapter;
  std::vector<MirScopedThreadTask> scopedThreadTasks;
  std::optional<HirConstructorInstanceId> constructorTarget;
  // Body-local ObjectAllocation obligation consumed by unique construction,
  // or established by AllocateObject. It is not a source-visible owner value.
  MirDropObligationId objectAllocation = 0;
  std::optional<MirBodyAddress> bodyTarget;
  ConstructorKind constructorKind = ConstructorKind::Ordinary;
  std::optional<HirLambdaId> lambdaTarget;
  std::vector<CallableArgumentBoundary> callableArguments;
  std::optional<CallableBoundary> callableBoundary;
  std::optional<CallableInvocationCapability> callableInvocation;
  ExpressionInfo info;
  OptionalPayload<OwnershipEvent> ownership;
  std::vector<MirLifecycleEvent> lifecycle;
  HirFullExpressionId fullExpressionEnd = 0;
  // A control-flow expression may end the same source full expression on a
  // mutually exclusive early-return edge. The ordinary continuation retains
  // the one primary boundary; every early endpoint is marked explicitly so
  // verification can prove path separation and exact cleanup independently.
  bool earlyExitFullExpressionEnd = false;
  std::size_t cleanupBoundaryEnd = 0;

  friend bool operator==(const MirInstruction &,
                         const MirInstruction &) = default;
};

// Exact enum instances come from typed results/source operands, not solely
// from the generic primary declaration identity.
[[nodiscard]] inline SemanticType
mirInstructionEnumType(const MirInstruction &instruction) {
  SemanticType type = instruction.info.type;
  if (instruction.operation == MirOperation::PayloadExtract &&
      !instruction.operands.empty())
    type = instruction.operands.front().type;
  while (type.kind == SemanticType::Reference && type.arguments.size() == 1) {
    SemanticType referent = type.arguments.front();
    type = std::move(referent);
  }
  return type;
}

[[nodiscard]] bool hasMirSafetyDischarge(const MirInstruction &instruction,
                                         MirSafetyDischarge discharge);
// Shared verifier/backend/failure-proof admission of the native indirect call
// family. The semantic signature remains authoritative; this independently
// checks its ABI shape and ordered callee/argument staging against MIR.
class MirProgram;
struct MirBody;
[[nodiscard]] bool isMirNativeIndirectCall(const MirProgram &program,
                                           const MirBody &body,
                                           const MirInstruction &instruction);
// Shared verifier/backend admission of a static member call that presents an
// interface-typed receiver at its target's owner: `dispatchOwner` names that
// owner, which directly implements the receiver's interface. Semantics never
// selects such a member; only the exact-parameter receiver refinement creates
// it, and optimization coherence replays that refinement's closed-world proof.
[[nodiscard]] bool
isMirExactReceiverPresentation(const MirProgram &program,
                               const MirInstruction &instruction,
                               const SemanticType &receiverType);
[[nodiscard]] bool
isMirFailureOutcomeDischarged(const MirInstruction &instruction,
                              std::size_t origin,
                              DefinedFailureOutcome outcome);
[[nodiscard]] bool
allMirLocalFailuresDischarged(const MirInstruction &instruction);

[[nodiscard]] MirInstruction
makeMirInstructionTombstone(const MirInstruction &instruction);

struct MirBody;

struct MirScalarPromotionRewrite {
  MirPlaceId place = 0;
  std::vector<MirBlockId> parameterBlocks;
  std::vector<MirInstructionId> replacedInstructions;
  std::vector<MirInstructionId> removedInstructions;
  std::vector<MirValueId> createdValues;

  friend bool operator==(const MirScalarPromotionRewrite &,
                         const MirScalarPromotionRewrite &) = default;
};

struct MirProgramConstantSubstitution {
  HirValueId hirValue = 0;
  ConstantValue constant;

  friend bool operator==(const MirProgramConstantSubstitution &,
                         const MirProgramConstantSubstitution &) = default;
};

enum class MirTerminatorKind {
  None,
  Goto,
  Branch,
  Switch,
  Invoke,
  Return,
  PropagateFailure,
  Unreachable,
  Exit,
  ContainFailure,
  TerminateCleanupFailure,
  // Enters a shared failure-cleanup continuation. The source block is a
  // primary cleanup block of any active record; `target` is the entry of the
  // continuation named by `failureRecord`, which then runs with that
  // continuation as its active record and propagates the incoming failure
  // unchanged.
  ContinueFailure,
  // Draft RFC 0015: an async body suspends at an await. `hirValue` names the
  // await; `target` is the resume block, entered when the frame is next
  // resumed. Within the body the edge behaves like `Goto`; across it, code
  // outside the frame runs, so it counts as an unknown GTI call for storage.
  Suspend,
  // Frame lowering (draft RFC 0015), only in a resume body. ResumeDispatch
  // ends the resume entry: `value` is the loaded state; state 0 continues to
  // `target`, the original entry, and state k to the resume block its frame
  // table row names. SuspendReturn ends a suspension: the resume function
  // returns, and `target` names the resume block entered next. Ownership,
  // loan, dominance and every other MIR proof follow the virtual CFG these
  // terminators present: a dispatch continues only to `target` (the state
  // edges are not terminator edges), a suspension continues to its resume
  // block. That is the body's CFG before lowering, so its proofs apply to
  // the resume body unchanged; only a backend executes the state edges.
  ResumeDispatch,
  SuspendReturn,
};

struct MirSwitchTarget {
  std::optional<SwitchCaseValue> value;
  MirBlockId target = 0;
  std::vector<MirOperand> arguments;

  friend bool operator==(const MirSwitchTarget &,
                         const MirSwitchTarget &) = default;
};

enum class MirTerminatorProvenanceKind {
  None,
  BranchFold,
  Count,
};

// A rewritten terminator retains replayable proof exactly like a rewritten
// literal. A branch fold keeps the folded branch's condition value: the
// verifier re-reads that value's dominating literal and re-selects the
// taken target, so a Goto produced by the optimizer can never disagree
// with the branch it replaced.
struct MirTerminatorProvenance {
  MirTerminatorProvenanceKind kind = MirTerminatorProvenanceKind::None;
  MirValueId foldSourceValue = 0;

  friend bool operator==(const MirTerminatorProvenance &,
                         const MirTerminatorProvenance &) = default;
};

struct MirTerminator {
  MirTerminatorKind kind = MirTerminatorKind::None;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  HirValueId hirValue = 0;
  HirStatementId hirStatement = 0;
  std::optional<MirOperand> value;
  std::optional<MirLoanId> returnLoan;
  MirInstructionId invokeInstruction = 0;
  MirFailureRecordId failureRecord = 0;
  MirBlockId target = 0;
  MirBlockId elseTarget = 0;
  std::vector<MirOperand> targetArguments;
  std::vector<MirOperand> elseArguments;
  std::vector<MirSwitchTarget> switchTargets;
  std::vector<MirLifecycleEvent> successLifecycle;
  MirTerminatorProvenance provenance;

  friend bool operator==(const MirTerminator &,
                         const MirTerminator &) = default;
};

struct MirBlockParameter {
  MirValueId value = 0;
  SemanticType type = SemanticType::Unknown;
  HirValueId sourceValue = 0;
  HirStatementId sourceStatement = 0;

  friend bool operator==(const MirBlockParameter &,
                         const MirBlockParameter &) = default;
};

// The first block-argument vocabulary is intentionally confined to scalar,
// non-owning values. Class values, owners, references, arrays, closures, and
// storage records retain their existing place/lifecycle representation until
// a client can preserve those semantics across CFG edges.
[[nodiscard]] bool isMirBlockParameterType(const SemanticType &type);

struct MirBlock {
  MirBlockId id = 0;
  ProgramInitializationStepId programInitializationStep = 0;
  MirFailureRecordId failureParameter = 0;
  MirFailureRecordId activeFailure = 0;
  std::vector<MirBlockParameter> parameters;
  std::vector<MirInstruction> instructions;
  MirTerminator terminator;
  bool reachable = false;

  friend bool operator==(const MirBlock &, const MirBlock &) = default;
};

// A producer record binds the failure of exactly one Invoke at its parameter
// block. A continuation record names a cleanup suffix shared by several
// failure paths: it has no producer, its parameter block is entered only by
// `ContinueFailure` edges from primary cleanup blocks, and it carries
// whichever producer's failure entered it to the endpoint unchanged. Failure
// provenance therefore stays with producers; continuations own only the
// cleanup schedule they share.
enum class MirFailureRecordKind {
  Producer,
  Continuation,
};

struct MirFailureRecord {
  MirFailureRecordId id = 0;
  MirFailureRecordKind kind = MirFailureRecordKind::Producer;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  MirBlockId producerBlock = 0;
  MirInstructionId producerInstruction = 0;
  MirBlockId parameterBlock = 0;

  friend bool operator==(const MirFailureRecord &,
                         const MirFailureRecord &) = default;
};

struct MirValue {
  MirValueId id = 0;
  MirHostedStartupOperationId hostedStartupOperation = 0;
  HirValueId sourceValue = 0;
  ExpressionInfo info;
  MirBlockId definitionBlock = 0;
  MirInstructionId definition = 0;
  std::optional<MirBorrowDependencySet> borrowDependencies;

  friend bool operator==(const MirValue &, const MirValue &) = default;
};

enum class MirValueUseKind {
  InstructionOperand,
  InstructionReceiver,
  Terminator,
  EdgeArgument,
  PlaceRoot,
  PlaceIndex,
};

struct MirValueUse {
  MirValueId value = 0;
  MirValueUseKind kind = MirValueUseKind::InstructionOperand;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  MirPlaceId place = 0;
  MirBlockId edgeTarget = 0;
  std::size_t edgeIndex = 0;
  std::size_t operandIndex = 0;

  friend bool operator==(const MirValueUse &, const MirValueUse &) = default;
};

struct MirRangeEndpointParking {
  MirLoanId cursor = 0;
  HirValueId endValue = 0;
  MirInstructionId beginCall = 0;
  MirInstructionId endCall = 0;
  MirInstructionId endReceiver = 0;
  MirInstructionId park = 0;
  MirInstructionId restore = 0;
  std::vector<MirInstructionId> failureRestores;

  friend bool operator==(const MirRangeEndpointParking &,
                         const MirRangeEndpointParking &) = default;
};

struct MirRangeIteration {
  std::size_t id = 0;
  HirStatementId hirStatement = 0;
  HirStatementId coreLoop = 0;
  RangeIterationStrategy strategy = RangeIterationStrategy::Structural;
  SemanticType rangeType = SemanticType::Unknown;
  SemanticType iteratorType = SemanticType::Unknown;
  SemanticType sentinelType = SemanticType::Unknown;
  SemanticType elementType = SemanticType::Unknown;
  AccessMode elementAccess = AccessMode::ReadOnly;
  MirPlaceId owner = 0;
  MirPlaceId rangeCarrier = 0;
  MirPlaceId iterator = 0;
  MirPlaceId sentinel = 0;
  MirPlaceId element = 0;
  MirPlaceId elementOwner = 0;
  HirStatementId elementOwnerStatement = 0;
  MirLoanId rangeLoan = 0;
  MirLoanId elementLoan = 0;
  MirLoanId elementOwnerLoan = 0;
  MirValueId elementAccessValue = 0;
  HirValueId elementAccessSource = 0;
  FunctionId dereferenceFunction = 0;
  MirDropObligationId elementOwnerDrop = 0;
  MirDropObligationId elementSourceDrop = 0;
  MirDropObligationId ownerDrop = 0;
  MirBlockId conditionEntryBlock = 0;
  MirBlockId conditionBlock = 0;
  MirBlockId bodyBlock = 0;
  MirBlockId incrementBlock = 0;
  MirBlockId cleanupBlock = 0;
  MirBlockId exitBlock = 0;
  std::uint64_t arrayLength = 0;
  bool ownsRangeTemporary = false;
  bool materializesElementValue = false;
  // Semantic fact: the element value retains Stored loans on external owners
  // the cursor protects, not a loan of the cursor or range shell.
  bool elementBorrowsCursorRegions = false;
  // Semantic fact: the traversal lends each mutable element at most once.
  bool disjointElements = false;
  std::optional<MirRangeEndpointParking> endpointParking;

  friend bool operator==(const MirRangeIteration &,
                         const MirRangeIteration &) = default;
};

struct MirDebugPoint {
  MirBlockId block = 0;
  // Zero names the boundary before the terminator, unless blockEntry is set.
  MirInstructionId instruction = 0;
  bool after = false;
  bool blockEntry = false;
  friend bool operator==(const MirDebugPoint &,
                         const MirDebugPoint &) = default;
};

enum class MirSourceLocalPolicy : std::uint8_t {
  ExistingPlace,
  Unproven,
  OptimizedOut,
};

struct MirSourceLocal {
  HirSourceLocal declaration;
  MirPlaceId place = 0;
  MirSourceLocalPolicy policy = MirSourceLocalPolicy::Unproven;
  friend bool operator==(const MirSourceLocal &,
                         const MirSourceLocal &) = default;
};

struct MirSourceLocalEnd {
  SourceLocalId local = 0;
  MirDebugPoint point;
  friend bool operator==(const MirSourceLocalEnd &,
                         const MirSourceLocalEnd &) = default;
};

struct MirSourceValueEvent {
  SourceLocalId local = 0;
  MirDebugPoint point;
  MirValueId value = 0;
  friend bool operator==(const MirSourceValueEvent &,
                         const MirSourceValueEvent &) = default;
};

struct MirSourceDebugTables {
  PlaceDomain domain;
  std::vector<SourceDebugScope> scopes;
  std::vector<MirSourceLocal> locals;
  std::vector<SourceDebugAnchor> statements;
  std::vector<SourceDebugAnchor> values;
  // Descriptive exits from the actual lexical lowering walk, not Drop events
  // or evidence that any storage was initialized or readable.
  std::vector<MirSourceLocalEnd> localEnds;
  std::vector<MirSourceValueEvent> valueEvents;
  friend bool operator==(const MirSourceDebugTables &,
                         const MirSourceDebugTables &) = default;
};

struct MirScopeEnd {
  HirBindingId binding = 0;
  MirDebugPoint point;
};

// Where the storage of the body's variables ends, for the lifetime check.
// Lowering records it only if its `recordScopeEnds` is set. It changes nothing
// about the body, so comparisons, verification keys and archives leave it out:
// a body from an archive has none recorded.
struct MirScopeEnds {
  bool recorded = false;
  std::vector<MirScopeEnd> ends;
  friend bool operator==(const MirScopeEnds &, const MirScopeEnds &) {
    return true;
  }
};

// Where an async body's await stands in the source, for failure reports
// (draft RFC 0015 question 16): the `await`, or the `?` whose exit waits.
struct MirAwaitLocation {
  HirValueId await = 0;
  SourceUnitId sourceUnit = 0;
  int line = 0;
  friend bool operator==(const MirAwaitLocation &,
                         const MirAwaitLocation &) = default;
};

// A signature lets this body store a borrow of what a read-only reference
// formal refers to (RFC 0004). No destination binding means the receiver.
struct MirReferentStore {
  HirBindingId destination = 0;
  HirBindingId source = 0;

  friend bool operator==(const MirReferentStore &,
                         const MirReferentStore &) = default;
};

struct MirBody {
  MirBodyKind kind = MirBodyKind::Function;
  // Only a tracked source function owns an incoming caller-location parameter.
  bool hasCallerLocation = false;
  // Source-defined standard-library wrappers are part of the complete MIR
  // declaration inventory even when their public surface is unavailable in
  // the selected execution profile. Lowering sets this bit only on a
  // compiler-trusted body that actually contains an exact private
  // synchronization intrinsic. Program verification treats it as a narrow
  // exemption for that dormant wrapper body, never as executable profile
  // authority.
  bool compilerTrustedSynchronization = false;
  // Draft RFC 0015: the body of an async function. Before frame lowering only
  // such a body may contain `Suspend` and `AsyncCurrentWaker`.
  bool async = false;
  // Frame lowering made this async body its frame's resume body: it may
  // contain the frame instructions and terminators, and no `Suspend`.
  bool asyncResume = false;
  // One row per await that can suspend, in lowering order; every Suspend or
  // frame state names its row through the await.
  std::vector<MirAwaitLocation> awaitLocations;
  PlaceDomain placeDomain;
  MirBlockId entry = 0;
  SemanticType returnType = SemanticType::Void;
  std::vector<MirBlock> blocks;
  std::vector<MirPlace> places;
  std::vector<MirLoan> loans;
  std::vector<MirFullExpression> fullExpressions;
  std::vector<MirCleanupBoundary> cleanupBoundaries;
  std::vector<MirDropObligation> dropObligations;
  std::vector<MirFailureRecord> failureRecords;
  std::vector<MirProgramConstantSubstitution> programConstantSubstitutions;
  std::vector<MirRangeIteration> rangeIterations;
  std::vector<MirReferentStore> referentStores;
  std::vector<MirValue> values;
  std::vector<std::vector<MirValueUse>> valueUses;
  SourceDebugRecord<MirSourceDebugTables> sourceDebug;
  MirScopeEnds scopeEnds;

  [[nodiscard]] const MirBlock *findBlock(MirBlockId id) const {
    return id == 0 || id > blocks.size() ? nullptr : &blocks[id - 1];
  }

  [[nodiscard]] MirBlock *findBlock(MirBlockId id) {
    return id == 0 || id > blocks.size() ? nullptr : &blocks[id - 1];
  }

  [[nodiscard]] const MirPlace *findPlace(MirPlaceId id) const {
    return id == 0 || id > places.size() ? nullptr : &places[id - 1];
  }

  [[nodiscard]] const MirLoan *findLoan(MirLoanId id) const {
    return id == 0 || id > loans.size() ? nullptr : &loans[id - 1];
  }

  [[nodiscard]] const MirDropObligation *
  findDropObligation(MirDropObligationId id) const {
    return id == 0 || id > dropObligations.size() ? nullptr
                                                  : &dropObligations[id - 1];
  }

  [[nodiscard]] const MirFailureRecord *
  findFailureRecord(MirFailureRecordId id) const {
    return id == 0 || id > failureRecords.size() ? nullptr
                                                 : &failureRecords[id - 1];
  }

  [[nodiscard]] const MirValue *findValue(MirValueId id) const {
    return id == 0 || id > values.size() ? nullptr : &values[id - 1];
  }

  [[nodiscard]] const std::vector<MirValueUse> &usesOf(MirValueId id) const;

  [[nodiscard]] std::size_t instructionCount() const;

  friend bool operator==(const MirBody &, const MirBody &) = default;
};

// An input whose enclosing invocation never executes may have no SSA consumer
// only when every remaining normal path in this full expression reaches an
// explicit terminal call. This query does not replace the independent loan and
// drop checks on failure edges, or declaration-contract verification.
[[nodiscard]] bool mirCallInputAbandonedByTerminal(const MirBody &body,
                                                   const MirInstruction &input);

// A source temporary is either still rooted directly in its SSA value or has
// been promoted into one hidden slot so it remains nameable across a CFG
// merge. This query accepts only those two exact forms and returns the unique
// MIR producer that materializes the source identity.
struct MirTemporaryMaterialization {
  const MirValue *value = nullptr;
  const MirInstruction *producer = nullptr;

  [[nodiscard]] explicit operator bool() const {
    return value != nullptr && producer != nullptr;
  }
};

[[nodiscard]] MirTemporaryMaterialization
findMirTemporaryMaterialization(const MirBody &body, const MirPlace &place,
                                HirValueId sourceValue);
// The same, among a caller's known values of `sourceValue` (a superset).
[[nodiscard]] MirTemporaryMaterialization
findMirTemporaryMaterialization(const MirBody &body, const MirPlace &place,
                                HirValueId sourceValue,
                                std::span<const MirValueId> candidates);

// An explicit move of a whole binding publishes its value into one exact
// value-rooted temporary, whose obligation the enclosing full expression owns.
[[nodiscard]] MirTemporaryMaterialization
findMirMovedTemporaryMaterialization(const MirBody &body, const MirPlace &place,
                                     HirValueId sourceValue);

// An uncarried borrowed class temporary keeps its exact producer's Stored
// owner dependency until its full-expression value obligation is retired.
// This derives lifetime authority from existing identities, not a second
// cleanup flag. The published fullExpression id may still be pending while
// lowering; hirFullExpression must already identify the source boundary.
struct MirTemporaryCarrierDependency {
  MirTemporaryMaterialization materialization;
  const MirLoan *loan = nullptr;
  const MirDropObligation *drop = nullptr;

  [[nodiscard]] explicit operator bool() const {
    return materialization && loan != nullptr && drop != nullptr;
  }
};

[[nodiscard]] MirTemporaryCarrierDependency
findMirTemporaryCarrierDependency(const MirBody &body, const MirPlace &place);

// RFC 0003 M6: the whole-value stored group a call publishes for a temporary
// result whose type has no stored-reference path (an opaque-borrow result,
// such as a container of carriers). The temporary's cleanup may read the
// group, so the group, with its ancestry, may end after that cleanup.
[[nodiscard]] const MirLoan *findMirOpaqueTemporaryLoan(const MirBody &body,
                                                        const MirPlace &place);

// Includes the loan itself, physical-parent/stored-owner edges, and the
// independent input authorities retained by composed stored dependencies.
[[nodiscard]] bool mirLoanRetainsDependency(const MirBody &body, MirLoanId loan,
                                            MirLoanId dependency);

// Whether the loan a Call or Construct produces borrows some source
// read-only from an input the operation took with exclusive access: a `mut`
// receiver, an argument passed to a `mut T&` parameter, or an input that
// passes on a loan taken exclusively that the result does not descend from.
// With `includeSharedRelays`, a shared receiver that relays such a loan it
// holds (a stored `mut T&` region) or passes one on counts too; without it,
// the answer says whether the call took exclusive access itself, which is
// what keeps the carrier the result was obtained through exclusively
// borrowed. Each read-only
// source (the loan's own when its access is read-only, and each read-only
// additional dependency) is matched to the suppliers the operation records
// for its designated field path; a path with no recorded supplier may come
// from any named supplier, or from any input when none is named. Mutable
// sources need no such fact. Lowering records the answer as
// MirLoan::exclusiveSource and loan verification checks it.
[[nodiscard]] bool
mirCallBorrowsExclusiveInput(const MirBody &body, const MirInstruction &call,
                             bool includeSharedRelays = true);

// When the only reason the loan a call produces is exclusive is a loan taken
// exclusively that an input lent shared (a shared receiver, or an argument
// to a `T&` parameter) passed on, the result is a shared reborrow of that
// loan: these are the held loans and their ancestors up to the one that took
// exclusive access. A read-only loan derived from one of them is another
// shared reborrow of the same exclusive borrow and may be live beside the
// result. Empty when any other reason makes the result exclusive.
[[nodiscard]] std::vector<MirLoanId>
mirExclusiveResultThroughLoans(const MirBody &body, const MirInstruction &call);

// Whether other shared accesses to a live loan's sources may proceed beside
// it: it grants read-only access through its primary source and every
// composed dependency, and was not produced through exclusive access.
[[nodiscard]] bool mirLoanAdmitsSharedAccess(const MirLoan &loan);

[[nodiscard]] bool supportsMirFailureControlFlow(MirBodyKind kind);
// Body-level refinement: a constructor whose lowering silently transferred a
// subobject into `this` without arming rollback routes no defined-failure
// edges at all.
// `payloadTransfers` admits a constructor that hands prepared payloads to an
// enum value. Only the native judgment follows what such a value borrows.
[[nodiscard]] bool mirBodyRoutesFailureEdges(const MirBody &body,
                                             bool payloadTransfers = false);
[[nodiscard]] bool
requiresMirFailureControlFlow(const MirInstruction &instruction);
// A read that leaves its place available has nothing for a failure edge to
// restore, so it never decides whether an operation can take an Invoke edge.
[[nodiscard]] bool
isStatePreservingOwnership(const OptionalPayload<OwnershipEvent> &event);
struct MirFieldDrop {
  HirBindingId field = 0;
  SymbolId symbol = 0;
  SemanticType type = SemanticType::Unknown;
  bool requiresActiveCleanup = false;

  friend bool operator==(const MirFieldDrop &, const MirFieldDrop &) = default;
};

struct MirClassFieldLifecycle {
  HirBindingId field = 0;
  SymbolId symbol = 0;
  SemanticType type = SemanticType::Unknown;
  DropKind dropKind = DropKind::Trivial;
  bool requiresActiveCleanup = false;

  friend bool operator==(const MirClassFieldLifecycle &,
                         const MirClassFieldLifecycle &) = default;
};

struct MirClassFieldInfo {
  HirBindingId field = 0;
  SymbolId symbol = 0;
  SemanticType type = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  DropKind dropKind = DropKind::Trivial;
  bool requiresActiveCleanup = false;
  // Written `std::string_view<static>`: every write into it is a checked
  // ownerless text write, so it holds no owner dependency (L-OWN-02).
  bool staticText = false;

  friend bool operator==(const MirClassFieldInfo &,
                         const MirClassFieldInfo &) = default;
};

struct MirCAbiRecordFieldLayout {
  SymbolId field = 0;
  SemanticType type = SemanticType::Unknown;
  std::uint64_t offsetBytes = 0;
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;

  friend bool operator==(const MirCAbiRecordFieldLayout &,
                         const MirCAbiRecordFieldLayout &) = default;
};

struct MirCAbiRecordLayout {
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;
  std::vector<MirCAbiRecordFieldLayout> fields;

  friend bool operator==(const MirCAbiRecordLayout &,
                         const MirCAbiRecordLayout &) = default;
};

struct MirUnionFieldLayout {
  SymbolId field = 0;
  SemanticType type = SemanticType::Unknown;
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;

  friend bool operator==(const MirUnionFieldLayout &,
                         const MirUnionFieldLayout &) = default;
};

struct MirUnionLayout {
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;
  std::vector<MirUnionFieldLayout> fields;

  friend bool operator==(const MirUnionLayout &,
                         const MirUnionLayout &) = default;
};

struct MirClassTypeAlias {
  TypeAliasId declaration = 0;
  SemanticType type = SemanticType::Unknown;

  friend bool operator==(const MirClassTypeAlias &,
                         const MirClassTypeAlias &) = default;
};

struct MirClassInstance {
  HirClassInstanceId id = 0;
  SourceUnitId sourceUnit = 0;
  ClassId declaration = 0;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits;
  ConcurrencyCapabilityPolicy transferPolicy =
      ConcurrencyCapabilityPolicy::Structural;
  ConcurrencyCapabilityPolicy sharePolicy =
      ConcurrencyCapabilityPolicy::Structural;
  std::optional<CapabilityCondition> transferCondition;
  std::optional<CapabilityCondition> shareCondition;
  CompilerCapabilityTypeKind compilerCapability =
      CompilerCapabilityTypeKind::None;
  CompileTimeSyntaxKind syntaxKind = CompileTimeSyntaxKind::None;
  bool lifecycleBoundBorrowCarrier = false;
  bool mutexGuardBorrowCarrier = false;
  // The source destructor is declared [[unsafe_drop_unobserved]].
  bool unobservedDrop = false;
  ClassKind kind = ClassKind::Class;
  std::vector<HirBaseInstance> bases;
  std::vector<HirBaseInstance> structuralBases;
  std::vector<HirVirtualDispatch> virtualDispatch;
  bool abstract = false;
  bool polymorphic = false;
  bool cAbiRecord = false;
  bool cOpaqueHandle = false;
  std::optional<MirCAbiRecordLayout> cAbiLayout;
  std::optional<MirUnionLayout> unionLayout;
  SpecialMemberStatus defaultConstructor = SpecialMemberStatus::Deleted;
  bool generatedDefaultRequiresSchedule = false;
  SpecialMemberStatus copyConstructor = SpecialMemberStatus::Deleted;
  SpecialMemberStatus moveConstructor = SpecialMemberStatus::Deleted;
  SpecialMemberStatus copyAssignment = SpecialMemberStatus::Deleted;
  SpecialMemberStatus moveAssignment = SpecialMemberStatus::Deleted;
  SpecialMemberStatus destructorStatus = SpecialMemberStatus::Generated;
  std::optional<HirDestructorInstanceId> destructor;
  bool requiresActiveDropState = false;
  std::optional<SymbolId> inactiveDropPointerField;
  bool requiresActiveCleanup = false;
  std::vector<MirClassFieldInfo> declaredFields;
  std::vector<MirClassTypeAlias> typeAliases;
  std::vector<MirClassFieldLifecycle> fields;
  MirBody fieldInitializers;
  MirBody staticFieldInitializers;
  std::vector<MirFieldDrop> fieldDropOrder;

  friend bool operator==(const MirClassInstance &,
                         const MirClassInstance &) = default;
};

struct MirCallableSignature {
  SemanticType returnType = SemanticType::Void;
  std::vector<SemanticType> parameterTypes;
  CallableInvocationCapability requiredCapability =
      CallableInvocationCapability::Read;
  std::optional<CallableInvocationCapability> selectedCapability;
  std::optional<HirFunctionInstanceId> functionTarget;
  std::optional<HirLambdaId> lambdaTarget;
  std::optional<SemanticType> nativeCalleeType;

  friend bool operator==(const MirCallableSignature &,
                         const MirCallableSignature &) = default;
};

struct MirCallableForwarding {
  std::size_t parameterIndex = 0;
  std::optional<HirFunctionInstanceId> functionTarget;

  friend bool operator==(const MirCallableForwarding &,
                         const MirCallableForwarding &) = default;
};

struct MirCallableParameter {
  std::size_t parameterIndex = 0;
  SemanticType callableType = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  CallableBoundary boundary = CallableBoundary::Confined;
  std::optional<CallableOwnedTransport> ownedTransport;
  std::vector<MirCallableSignature> signatures;
  std::vector<MirCallableForwarding> forwardings;
  // For a function whose body this program omits: whether the callable is used
  // at most once, here or where it is forwarded.
  bool once = false;

  friend bool operator==(const MirCallableParameter &,
                         const MirCallableParameter &) = default;
};

// Draft RFC 0015 frame lowering. An async function's frame is one block of
// storage, a heap allocation or a ChildFrame slot of its caller's frame: a
// header (resume entry, intrusive queue link, waiter, state, done flag), the
// result, then these slots' storages in order. MIR fixes
// which storage is frame-resident, slot order, types and storage sharing; a
// backend computes bytes. Storage MIR leaves out of the table is an ordinary
// stack slot of the resume function, created afresh at each resumption.
enum class MirAsyncSlotKind {
  // A by-value parameter the ramp moves into the frame; `place` is its root.
  Parameter,
  // The root storage of a binding or temporary whose storage may be live
  // across a suspension.
  Place,
  // The address a loan publishes, when the loan's storage may be live across
  // a suspension.
  Loan,
  // An SSA value live across a suspension, or one whose storage may be: it
  // resides in the frame from its definition, so every suspension path has
  // spilled it and every use after a resumption reads it there.
  Value,
  // The whole frame of async callable `callee`, created in place by the
  // call `instruction` (slice 6 phase 1b, inline placement). It lives with
  // the storage class of that call's task, from the call until the task is
  // taken. Its size is the callee's frame size, which only a backend knows.
  ChildFrame,
};

struct MirAsyncSlot {
  MirAsyncSlotKind kind = MirAsyncSlotKind::Place;
  HirBindingId binding = 0;
  MirPlaceId place = 0;
  MirLoanId loan = 0;
  MirValueId value = 0;
  // ChildFrame only: the callee, an async function or lambda, and the call
  // that creates its frame here.
  MirBodyAddress callee;
  MirInstructionId instruction = 0;
  SemanticType type = SemanticType::Unknown;
  // The frame storage this slot occupies. Slots whose storage lifetimes
  // never overlap share one storage; a backend sizes and aligns each storage
  // for the largest of its slots. Storages are numbered in order of their
  // first slot, and each parameter slot has a storage of its own.
  std::uint32_t storage = 0;

  friend bool operator==(const MirAsyncSlot &, const MirAsyncSlot &) = default;
};

// State k >= 1 resumes after the await `await`: its suspension block stores
// k and returns, and the dispatch enters `resumeBlock`. State 0 is the entry.
struct MirAsyncState {
  std::uint32_t index = 0;
  HirValueId await = 0;
  MirBlockId suspendBlock = 0;
  MirBlockId resumeBlock = 0;

  friend bool operator==(const MirAsyncState &,
                         const MirAsyncState &) = default;
};

// Where the frame of one async call made by an async body lives (RFC 0015
// question 6). Placement is a fixed rule of frame lowering, never an
// optimization: `Inline` puts the callee's frame in a `ChildFrame` slot of
// the caller's frame; every other placement is one heap allocation at the
// call, for the reason it names.
enum class MirAsyncPlacement {
  Inline,
  // The task may leave the body's ownership: it is moved to anything but
  // the `await` that consumes it, copied, mutably borrowed, returned or
  // stored.
  Moved,
  // The call lies on a cycle of inline placements (recursion), so its
  // frame would contain itself.
  Recursive,
  // The callee's frame is not described by this program (no async source
  // body here, such as across the ADR 032 compiled-library boundary).
  External,
};

struct MirAsyncCall {
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  MirBodyAddress callee;
  MirAsyncPlacement placement = MirAsyncPlacement::Moved;
  // Inline only: the caller's ChildFrame slot.
  std::uint32_t slot = 0;

  friend bool operator==(const MirAsyncCall &, const MirAsyncCall &) = default;
};

struct MirAsyncFrame {
  std::vector<MirAsyncSlot> slots;
  // States 1..n in order; state 0 enters `initialBlock`. The dispatch block
  // is the resume body's entry; a backend switches on the loaded state.
  std::vector<MirAsyncState> states;
  MirBlockId dispatchBlock = 0;
  MirBlockId initialBlock = 0;
  // Every call of an async function in this body, in block and instruction
  // order, with its frame placement.
  std::vector<MirAsyncCall> calls;

  friend bool operator==(const MirAsyncFrame &,
                         const MirAsyncFrame &) = default;
};

// The ramp is the function's call entry. Its shape is fixed: allocate the
// frame, move each by-value parameter into `parameterSlots[i]`, run the resume
// body until it first suspends or completes, and return the task over the
// frame. It has no source code, so MIR records it rather than a body.
struct MirAsyncRamp {
  std::vector<std::uint32_t> parameterSlots;

  friend bool operator==(const MirAsyncRamp &, const MirAsyncRamp &) = default;
};

struct MirAsyncFunction {
  SemanticType resultType = SemanticType::Unknown;
  MirAsyncRamp ramp;
  MirAsyncFrame frame;
  // The scheduler's completion hook, called with the frame once its body
  // has returned, bound by trusted declaration identity. Absent when the
  // program does not import std.async; code generation then refuses the
  // frame.
  std::optional<HirFunctionInstanceId> completionTarget;

  friend bool operator==(const MirAsyncFunction &,
                         const MirAsyncFunction &) = default;
};

enum class MirDefinitionKind {
  Source,
  RuntimeBinding,
  Declaration,
};

// Caller-visible signature and contract. Both executable definitions and
// independently derived summaries use the same fields. A consumer of this
// type cannot reach a callee's instructions or local proof state.
struct MirFunctionContract {
  HirFunctionInstanceId id = 0;
  FunctionId declaration = 0;
  // The instance's substituted generic arguments in declaration order;
  // empty for non-generic declarations. Emission spells them explicitly
  // where C++ deduction cannot recover them from the parameter types.
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  std::optional<HirClassInstanceId> owner;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  // Formals a returned fresh value holds in a direct text field (L-OWN-02).
  std::vector<PublishedTextField> publishedTextFields;
  std::vector<DeclaredStore> declaredStores;
  // FunctionInfo::storedOnlyResultParameters: a call's borrow of the
  // argument at one of these positions reaches the result only through the
  // references the argument stores.
  std::vector<std::size_t> storedOnlyResultParameters;
  // Positive declaration proof for a reference result. Empty sourceFields
  // means the referent itself. Stored paths include their exact alternatives.
  // Independent of the caller's conservative dependency inventory.
  std::vector<BorrowedFieldOrigin> referenceResultSuppliers;
  // The returned value views the referent of read-only reference formal
  // returnBorrowParameter at the one returnBorrowFields path (L-OWN-02).
  bool dependentTextReturn = false;
  std::vector<HirBindingId> parameterBindings;
  ProgramEntryKind entryKind = ProgramEntryKind::None;
  std::optional<HirFunctionInstanceId> entryArgumentAppendTarget;
  bool staticMember = false;
  ReceiverMutability receiverMutability = ReceiverMutability::ReadOnly;
  std::optional<OverloadedOperator> overloadedOperator;
  bool constexprFunction = false;
  bool proceduralFunction = false;
  bool requiresUnsafe = false;
  bool neverReturns = false;
  bool tracksCaller = false;
  FunctionCodegenAttributes codegenAttributes;
  CThreadRuntimeOperation cThreadOperation = CThreadRuntimeOperation::None;
  bool threadConfinedCallback = false;
  // Async slice 3: parameters named by [[unborrowed(...)]], ascending. The
  // argument a call passes there carries no live loan (program verification).
  std::vector<std::size_t> unborrowedParameters;
  ProcessMemoryRuntimeOperation processMemoryOperation =
      ProcessMemoryRuntimeOperation::None;
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  // Resolved source intent supplied by semantics, not inferred from this body.
  bool explicitReturnBorrowOrigin = false;
  std::size_t returnBorrowParameter = 0;
  AccessMode returnBorrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> returnBorrowParameters;
  std::vector<BorrowedFieldOrigin> returnBorrowFields;
  std::optional<FunctionBorrowDependencySummary> completeReturnBorrow;
  std::optional<BorrowOriginPlace> returnBorrowPlace;
  bool restoresReferenceResult = false;
  std::vector<RestoredBorrowField> restoredBorrowFields;
  std::optional<OwnedPointeeProjection> ownedPointeeProjection;
  LanguageLinkage linkage = LanguageLinkage::Gti;
  std::string externalSymbol;
  std::optional<std::size_t> cArrayCountParameter;
  bool virtualMethod = false;
  bool pureVirtual = false;
  bool overrideMethod = false;
  std::vector<FunctionId> virtualRoots;
  std::vector<MirCallableParameter> callableParameters;
  using DefinitionKind = MirDefinitionKind;
  DefinitionKind definitionKind = DefinitionKind::Declaration;
  // MIR-owned defined-failure propagation dimension. Verification proves
  // every false value from the complete acyclic scalar/static-call graph.
  // This does not summarize allocation, user-code, synchronization, or other
  // O-MIR-02 effect dimensions.
  bool mayRaiseDefinedFailure = true;
  MirEffectSummary effectSummary;
  // Draft RFC 0015: HirFunctionInstance::asyncCompletionTarget of an async
  // function; frame lowering records it as the frame's completionTarget.
  std::optional<HirFunctionInstanceId> asyncCompletionTarget;
  // Present after frame lowering: `body` is then the frame's resume body.
  std::optional<MirAsyncFunction> async;
  friend bool operator==(const MirFunctionContract &,
                         const MirFunctionContract &) = default;
};

struct MirFunctionInstance : MirFunctionContract {
  MirBody body;

  friend bool operator==(const MirFunctionInstance &,
                         const MirFunctionInstance &) = default;
};

enum class MirNativeCallbackFailurePolicy {
  TerminateInvocation,
};

struct MirNativeCallbackAdapter {
  MirNativeCallbackAdapterId id = 0;
  HirFunctionInstanceId target = 0;
  SemanticType type = SemanticType::Unknown;
  CThreadCallbackKind cThreadCallback = CThreadCallbackKind::None;
  bool targetMayRaiseDefinedFailure = true;
  MirNativeCallbackFailurePolicy failurePolicy =
      MirNativeCallbackFailurePolicy::TerminateInvocation;
  bool catchesNativeExceptions = true;

  friend bool operator==(const MirNativeCallbackAdapter &,
                         const MirNativeCallbackAdapter &) = default;
};

struct MirThreadTaskAdapter {
  MirThreadTaskAdapterId id = 0;
  SemanticType taskType = SemanticType::Unknown;
  SemanticType resultType = SemanticType::Unknown;
  HirValueId spawnValue = 0;
  MirBodyAddress sourceBody;
  MirInstructionId spawnInstruction = 0;
  std::optional<HirFunctionInstanceId> functionTarget;
  std::optional<HirLambdaId> lambdaTarget;
  CallableInvocationCapability targetInvocation =
      CallableInvocationCapability::Read;
  CallableInvocationCapability invocation = CallableInvocationCapability::Once;
  bool catchesWorkerFailure = true;
  bool catchesNativeExceptions = true;
  bool scoped = false;
  std::size_t scopeArgument = 0;

  friend bool operator==(const MirThreadTaskAdapter &,
                         const MirThreadTaskAdapter &) = default;
};

struct MirConstructorInitializer {
  ConstructorInitializerTargetKind kind =
      ConstructorInitializerTargetKind::Field;
  SemanticType targetType = SemanticType::Unknown;
  SymbolId field = 0;
  std::optional<HirClassInstanceId> base;
  std::optional<HirConstructorInstanceId> constructorTarget;
  std::vector<HirValueId> arguments;
  std::size_t explicitArgumentCount = 0;
  bool storesReference = false;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  bool generatedDefault = false;
  std::optional<std::size_t> ownedParameter;

  friend bool operator==(const MirConstructorInitializer &,
                         const MirConstructorInitializer &) = default;
};

struct MirConstructorDispatchState {
  HirClassInstanceId activeClass = 0;
  // Activation follows successful execution of this exact InitializeBase.
  // Zero selects entry only when there is no state-bearing base.
  MirInstructionId afterBaseInitialization = 0;

  friend bool operator==(const MirConstructorDispatchState &,
                         const MirConstructorDispatchState &) = default;
};

struct MirConstructorInstance {
  FunctionCodegenAttributes codegenAttributes;
  HirConstructorInstanceId id = 0;
  HirClassInstanceId owner = 0;
  bool constexprConstructor = false;
  bool requiresUnsafe = false;
  bool generatedDefault = false;
  // Constructor-local generic arguments are part of the concrete instance
  // identity just as owner arguments are part of the class instance. Keep
  // them explicit in MIR so verification and later phases never have to
  // reconstruct deduction from substituted parameter types.
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  std::vector<SemanticType> parameterTypes;
  std::vector<HirBindingId> parameterBindings;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowParameter = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> borrowParameters;
  // Which inputs the constructor's written lifetimes let it store in the
  // object (destination 0) or another input (RFC 0003 M6).
  std::vector<DeclaredStore> declaredStores;
  std::optional<FunctionBorrowDependencySummary> completeBorrow;
  MirDefinitionKind definitionKind = MirDefinitionKind::Declaration;
  bool mayRaiseDefinedFailure = true;
  MirEffectSummary effectSummary;
  std::vector<MirConstructorInitializer> initializers;
  // Absent for a construction family whose base staging is not represented
  // yet. This remains valid core MIR; native admission must reject that shape.
  std::optional<MirConstructorDispatchState> dispatchState;
  MirBody body;

  friend bool operator==(const MirConstructorInstance &,
                         const MirConstructorInstance &) = default;
};

// The lifecycle-dispatch contract of a source destructor of a polymorphic
// class: from the destructor's entry, through its body and the cleanup of the
// class's own fields, the object dispatches as an object of activeClass, the
// destructor's own class. A virtual call on `this`, directly or through a
// helper, selects that class's members; a destroyed derived part is never
// reached. Base cleanup then runs under each base's own transition.
struct MirDestructorDispatchState {
  HirClassInstanceId activeClass = 0;

  friend bool operator==(const MirDestructorDispatchState &,
                         const MirDestructorDispatchState &) = default;
};

struct MirDestructorInstance {
  FunctionCodegenAttributes codegenAttributes;
  HirDestructorInstanceId id = 0;
  HirClassInstanceId owner = 0;
  MirDefinitionKind definitionKind = MirDefinitionKind::Declaration;
  bool mayRaiseDefinedFailure = true;
  MirEffectSummary effectSummary;
  // Present exactly for a source destructor of a polymorphic class.
  std::optional<MirDestructorDispatchState> dispatchState;
  MirBody body;

  friend bool operator==(const MirDestructorInstance &,
                         const MirDestructorInstance &) = default;
};

struct MirLambdaInstance {
  HirLambdaId id = 0;
  MirDefinitionKind definitionKind = MirDefinitionKind::Source;
  // Of a declaration: whether the body that another build checked can raise a
  // defined failure.
  bool importedMayRaise = false;
  LambdaId declaration = 0;
  SemanticType type = SemanticType::Unknown;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  std::vector<HirBindingId> parameterBindings;
  std::vector<SemanticType> captureTypes;
  std::vector<LambdaCaptureMode> captureModes;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  std::vector<SymbolId> captureSymbols;
  std::vector<bool> captureRequiresActiveCleanup;
  // Semantics' decision that this environment is a cleanup-bound borrow
  // carrier: a capture is one, so a loan it carries ends only at its drop.
  bool lifecycleBoundBorrowCarrier = false;
  // A reference result's owner contract: the parameter whose entry loan the
  // escaping Return loan must reach. Captures never own a result.
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  std::size_t returnBorrowParameter = 0;
  AccessMode returnBorrowAccess = AccessMode::ReadOnly;
  MirEffectSummary effectSummary;
  // An async lambda: `returnType` is the call's std::task<T>, which borrows
  // the closure (origin Receiver) and these parameters; as for an async
  // function, `body` returns T and becomes the frame's resume body.
  std::vector<std::size_t> returnBorrowParameters;
  std::optional<HirFunctionInstanceId> asyncCompletionTarget;
  std::optional<MirAsyncFunction> async;
  MirBody body;

  [[nodiscard]] bool mayRaise() const {
    return definitionKind == MirDefinitionKind::Source
               ? !body.failureRecords.empty()
               : importedMayRaise;
  }
  friend bool operator==(const MirLambdaInstance &,
                         const MirLambdaInstance &) = default;
};

// Pointer-free public-root authority for one host embedding export. These
// rows are selected in semantics and copied through HIR; MIR never reopens
// source-level name lookup when establishing an ABI root.
struct MirEmbeddingExport {
  FunctionId declaration = 0;
  HirFunctionInstanceId function = 0;
  std::string qualifiedName;
  std::string symbol;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  SourceSpan requestSource;

  friend bool operator==(const MirEmbeddingExport &,
                         const MirEmbeddingExport &) = default;
};

struct MirEmbeddingPlan {
  std::uint32_t abiVersion = embeddingAbiVersionV1;
  std::vector<MirEmbeddingExport> exports;

  friend bool operator==(const MirEmbeddingPlan &,
                         const MirEmbeddingPlan &) = default;
};

struct MirProgramInitializationUnit {
  SourceUnitId sourceUnit = 0;
  std::vector<ProgramInitializationStepId> steps;

  friend bool operator==(const MirProgramInitializationUnit &,
                         const MirProgramInitializationUnit &) = default;
};

enum class MirProgramDataInitializationKind {
  None,
  ImplicitZero,
  Constant,
  Count,
};

// A lexical binding evaluated inside one storage initializer, never persistent
// program storage. Retain its exact source and place identity independently of
// the operation shapes emitted for its initialization or cleanup. A structured
// name's place is its published projection of a separate hidden local owner;
// binding remains the name's semantic identity, not the physical owner's ID.
struct MirProgramInitializationLocal {
  HirBindingId binding = 0;
  SymbolId symbol = 0;
  MirPlaceId place = 0;

  friend bool operator==(const MirProgramInitializationLocal &,
                         const MirProgramInitializationLocal &) = default;
};

// Pointer-free identity for one program-wide storage step in the merged
// Module/0 body. Data-only steps retain an explicit implicit-zero/constant
// provenance discriminator and the exact constant payload when applicable.
// Executable steps instead retain the exact HIR statement/root and published
// MIR full-expression identities.
struct MirProgramInitializationStep {
  ProgramInitializationStepId id = 0;
  SourceUnitId sourceUnit = 0;
  ProgramStorageKind storageKind = ProgramStorageKind::NamespaceGlobal;
  ProgramInitializationStepRole role =
      ProgramInitializationStepRole::Initializer;
  SymbolId symbol = 0;
  HirClassInstanceId ownerClass = 0;
  bool requiresActiveCleanup = false;
  HirBindingId binding = 0;
  MirPlaceId storagePlace = 0;
  MirBlockId entryBlock = 0;
  MirInstructionId storageInitialization = 0;
  MirProgramDataInitializationKind dataInitialization =
      MirProgramDataInitializationKind::None;
  std::optional<ConstantValue> dataConstant;
  HirStatementId statement = 0;
  HirValueId initializer = 0;
  HirFullExpressionId fullExpression = 0;
  std::vector<MirProgramInitializationLocal> locals;
  std::vector<HirFullExpressionId> nestedFullExpressions;

  friend bool operator==(const MirProgramInitializationStep &,
                         const MirProgramInitializationStep &) = default;
};

struct MirProgramInitializationPlan {
  std::vector<MirProgramInitializationUnit> units;
  std::vector<MirProgramInitializationStep> steps;
  // The first dynamic step whose initializer cannot complete normally on any
  // path (it reaches a never-returning call unconditionally), or 0. That step
  // owns blocks but publishes no storage Initialize, full-expression marker or
  // transition; every later step is unreached and owns no block, entry or
  // storage Initialize, and Module/0 has no Exit.
  ProgramInitializationStepId terminalStep = 0;

  [[nodiscard]] const MirProgramInitializationStep *
  findStep(ProgramInitializationStepId id) const {
    return id == 0 || id > steps.size() ? nullptr : &steps[id - 1];
  }

  [[nodiscard]] const MirProgramInitializationStep *
  findStepForSymbol(SymbolId symbol) const {
    const auto found =
        std::find_if(steps.begin(), steps.end(), [symbol](const auto &step) {
          return step.symbol == symbol;
        });
    return found == steps.end() ? nullptr : &*found;
  }

  friend bool operator==(const MirProgramInitializationPlan &,
                         const MirProgramInitializationPlan &) = default;
};

enum class MirHostedStartupExitPolicy {
  ImmediateExit70,
  Count,
};

enum class MirHostedStartupFailureBehavior {
  None,
  Detect,
  Propagate,
  Count,
};

enum class MirHostedStartupOperationKind {
  ValidateArgumentCount,
  ConvertArgumentCount,
  CallProgramInitialization,
  ConstructArgumentVector,
  InitializeArgumentIndex,
  EnterArgumentLoop,
  LoadArgumentIndex,
  TestArgumentIndex,
  BranchArgumentLoop,
  ReadArgumentView,
  PrepareStringConstructorArgument,
  ConstructArgumentString,
  PrepareAppendReceiver,
  PrepareAppendArgumentMove,
  CallAppend,
  ComputeNextArgumentIndex,
  AdvanceArgumentIndex,
  ContinueArgumentLoop,
  PrepareEntryCount,
  PrepareEntryArgumentsMove,
  CallEntry,
  ReturnEntry,
  RouteOperationFailure,
  DropFailureCleanup,
  RouteCleanupFailure,
  EndFailureCleanup,
  ContainFailure,
  TerminateCleanupFailure,
  BeginCThreadRuntime,
  EndCThreadRuntime,
  DrainThreadLocals,
  BeginThreadLocals,
  Count,
};

struct MirHostedStartupSourceAnchor {
  SourceUnitId sourceUnit = 0;
  std::size_t start = 0;
  std::size_t end = 0;
  int line = 1;

  friend bool operator==(const MirHostedStartupSourceAnchor &,
                         const MirHostedStartupSourceAnchor &) = default;
};

struct MirHostedStartupOperation {
  MirHostedStartupOperationId id = 0;
  MirHostedStartupOperationKind kind =
      MirHostedStartupOperationKind::ValidateArgumentCount;
  MirHostedStartupFailureBehavior failureBehavior =
      MirHostedStartupFailureBehavior::None;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  MirPlaceId place = 0;
  MirValueId value = 0;
  MirDropObligationId dropObligation = 0;
  MirFailureRecordId failureRecord = 0;
  std::size_t cleanupBoundary = 0;
  bool terminator = false;

  friend bool operator==(const MirHostedStartupOperation &,
                         const MirHostedStartupOperation &) = default;
};

// Pointer-free authority for the compiler-generated hosted boundary. The
// operation rows are dense and close over every generated place, value, drop,
// instruction, and terminator in `HostedStartup/<entry>`; source HIR
// identities never appear in that body. Failure cleanup and terminal
// containment remain a later MIR capability even though
// detection/propagation intent is retained here.
struct MirHostedStartupPlan {
  ProgramEntryKind kind = ProgramEntryKind::None;
  HirFunctionInstanceId entry = 0;
  HirFunctionInstanceId appendFunction = 0;
  HirConstructorInstanceId vectorConstructor = 0;
  HirConstructorInstanceId stringConstructor = 0;
  MirHostedStartupSourceAnchor sourceAnchor;
  MirBodyAddress programInitializationTarget;
  MirHostedStartupExitPolicy exitPolicy =
      MirHostedStartupExitPolicy::ImmediateExit70;
  MirPlaceId argumentIndexPlace = 0;
  MirPlaceId argumentVectorPlace = 0;
  MirValueId stabilizedCount = 0;
  MirValueId argumentVector = 0;
  MirValueId entryResult = 0;
  HirFunctionInstanceId cThreadBegin = 0;
  HirFunctionInstanceId cThreadEnd = 0;
  std::vector<MirHostedStartupOperation> operations;

  [[nodiscard]] const MirHostedStartupOperation *
  findOperation(MirHostedStartupOperationId id) const {
    return id == 0 || id > operations.size() ? nullptr : &operations[id - 1];
  }

  friend bool operator==(const MirHostedStartupPlan &,
                         const MirHostedStartupPlan &) = default;
};

// Exact numeric representation selected by semantics for a payload-free enum.
struct MirIntegralEnum {
  EnumId declaration = 0;
  SemanticType type = SemanticType::Unknown;
  SourceUnitId sourceUnit = 0;
  SemanticType underlyingType = SemanticType::Unknown;
  friend bool operator==(const MirIntegralEnum &,
                         const MirIntegralEnum &) = default;
};

// Pointer-free lifecycle authority for a closed payload enum. Variant rows
// retain the exact ordered field types and active-cleanup facts that MIR
// construction, extraction, ownership flow, and backends are allowed to use.
// Names remain declaration/lowered-program presentation metadata.
struct MirPayloadEnumVariant {
  std::size_t variantIndex = 0;
  std::vector<SemanticType> payloadTypes;
  std::vector<SymbolId> payloadSymbols;
  std::vector<bool> payloadRequiresActiveCleanup;
  // By payload: written `std::string_view<static>` (L-OWN-02).
  std::vector<bool> payloadStaticText;

  [[nodiscard]] bool staticTextPayload(std::size_t index) const {
    return index < payloadStaticText.size() && payloadStaticText[index];
  }

  friend bool operator==(const MirPayloadEnumVariant &,
                         const MirPayloadEnumVariant &) = default;
};

struct MirPayloadEnum {
  EnumId declaration = 0;
  SourceUnitId sourceUnit = 0;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits{};
  std::vector<MirPayloadEnumVariant> variants;
  bool requiresActiveCleanup = false;

  friend bool operator==(const MirPayloadEnum &,
                         const MirPayloadEnum &) = default;
};

struct MirThreadLocalStorage {
  SymbolId symbol = 0;
  SourceUnitId sourceUnit = 0;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits;
  AccessMode access = AccessMode::ReadOnly;
  bool requiresActiveCleanup = false;
  std::optional<Literal> dataInitializer;
  MirDropType cleanup;
  MirEffectSummary effectSummary;
  MirBody initializer;

  friend bool operator==(const MirThreadLocalStorage &,
                         const MirThreadLocalStorage &) = default;
};

class MirProgram {
public:
  [[nodiscard]] std::uint64_t semanticSnapshot() const {
    return semanticSnapshot_;
  }
  [[nodiscard]] bool
  importedWithoutAmbientStorage(HirFunctionInstanceId id) const {
    return noAmbientStorageImports_.contains(id);
  }
  [[nodiscard]] const auto &checkedPackageDefinitions() const {
    return checkedPackageDefinitions_;
  }
  [[nodiscard]] bool checkedPackageDefinition(HirFunctionInstanceId id) const {
    return checkedPackageDefinitions_.contains(id);
  }
  // Whether bodies of the application's previous build stand in for some of
  // its functions: the program is then not closed over the application.
  [[nodiscard]] bool omitsApplicationDefinitions() const {
    return omitsApplicationDefinitions_;
  }
  // See HirProgram::hiddenImplementations.
  [[nodiscard]] const HirProgram::HiddenImplementations &
  hiddenImplementations() const {
    return hiddenImplementations_;
  }
  void setHiddenImplementations(HirProgram::HiddenImplementations hidden) {
    hiddenImplementations_ = std::move(hidden);
  }
  // See HirProgram::omittedStatics.
  [[nodiscard]] const std::vector<HirProgram::OmittedStatic> &
  omittedStatics() const {
    return omittedStatics_;
  }
  // See HirProgram::assumedPointerTargets.
  [[nodiscard]] const HirProgram::AssumedPointerTargets &
  assumedPointerTargets() const {
    return assumedPointerTargets_;
  }
  // Whether a GTI body exists, in this program or in a checked package.
  [[nodiscard]] bool
  definedFunction(const MirFunctionInstance &function) const {
    return function.definitionKind == MirDefinitionKind::Source ||
           (function.definitionKind == MirDefinitionKind::Declaration &&
            checkedPackageDefinition(function.id));
  }
  // What the producer recorded with `packageRetention`.
  [[nodiscard]] const std::string &
  checkedPackageRetention(HirFunctionInstanceId id) const {
    static const std::string none;
    const auto row = packageRetentions_.find(id);
    return row == packageRetentions_.end() ? none : row->second;
  }
  // Constructors and destructors that a package defines, with what
  // `packageRetention` recorded for each. A producer exports one only if it
  // writes nothing but the object and its own storage.
  [[nodiscard]] const std::string *
  packageConstructor(HirConstructorInstanceId id) const {
    const auto row = packageConstructors_.find(id);
    return row == packageConstructors_.end() ? nullptr : &row->second;
  }
  // What the callers of a function, constructor or destructor must observe
  // (RFC 0021, LC-7): recorded by the check of a body in this program, or by
  // the producer of one that is defined elsewhere. Null if nothing did.
  [[nodiscard]] const RegionRelations *
  regionRelations(MirBodyAddress body) const {
    const auto row = regionRelations_.find({body.kind, body.owner});
    return row == regionRelations_.end() ? nullptr : &row->second;
  }
  void recordRegionRelations(MirBodyAddress body, RegionRelations relations) {
    regionRelations_.insert_or_assign({body.kind, body.owner},
                                      std::move(relations));
  }
  // Whether the verified producer of a body that this program only declares
  // proved that it cannot raise a defined failure.
  [[nodiscard]] bool importedFailureFree(MirBodyAddress body) const {
    return failureFreeImports_.contains({body.kind, body.owner});
  }
  // As `packageConstructor`.
  [[nodiscard]] const std::string *
  packageDestructor(HirDestructorInstanceId id) const {
    const auto row = packageDestructors_.find(id);
    return row == packageDestructors_.end() ? nullptr : &row->second;
  }
  // The same for a lambda that the application's own previous build checked.
  [[nodiscard]] const std::string *packageLambda(HirLambdaId id) const {
    const auto row = packageLambdas_.find(id);
    return row == packageLambdas_.end() ? nullptr : &row->second;
  }
  // The program storage that such a constructor, destructor or lambda uses, as
  // `checkedPackageDefinitions` says for a function. Only the application's own
  // previous build supplies one that uses any.
  [[nodiscard]] const auto &lifecycleStorage() const {
    return lifecycleStorage_;
  }
  [[nodiscard]] bool requiresNativeObjectLayout() const {
    return nativeObjectLayout_;
  }
  [[nodiscard]] const std::vector<MirThreadLocalStorage> &
  threadLocalStorage() const {
    return threadLocalStorage_;
  }
  [[nodiscard]] const MirThreadLocalStorage *
  findThreadLocalStorage(SymbolId symbol) const {
    const auto found = std::find_if(
        threadLocalStorage_.begin(), threadLocalStorage_.end(),
        [symbol](const auto &storage) { return storage.symbol == symbol; });
    return found == threadLocalStorage_.end() ? nullptr : &*found;
  }
  [[nodiscard]] const std::vector<ForeignStorageInfo> &
  foreignStorageDeclarations() const {
    return foreignStorage_;
  }
  [[nodiscard]] const ForeignStorageInfo *
  findForeignStorage(SymbolId symbol) const {
    const auto found = std::find_if(
        foreignStorage_.begin(), foreignStorage_.end(),
        [symbol](const auto &storage) { return storage.symbol == symbol; });
    return found == foreignStorage_.end() ? nullptr : &*found;
  }

  [[nodiscard]] bool valid() const { return valid_; }
  // An admission obligation, never evidence that native checking succeeded.
  [[nodiscard]] bool requiresNativeBorrowProof() const {
    return nativeBorrowProofRequired_;
  }
  // Lowered for a constant or a macro. Such a program has only the signature of
  // a function that can't run during compilation. It's never code to emit.
  [[nodiscard]] bool isStagedForNativeCheck() const {
    return stagedForNativeCheck_;
  }
  // The bodies of an invalid program where lowering gave up on a part of the
  // source and went on. They lack that part, so no analysis of one of them can
  // show that it is safe.
  [[nodiscard]] const std::vector<MirBodyAddress> &incompleteBodies() const {
    return incompleteBodies_;
  }
  [[nodiscard]] SourceDebugProfile sourceDebugProfile() const {
    return sourceDebugProfile_;
  }
  [[nodiscard]] const TargetInfo &target() const { return target_; }
  [[nodiscard]] ExecutionProfile executionProfile() const {
    return executionProfile_;
  }
  [[nodiscard]] ProgramKind programKind() const { return programKind_; }
  [[nodiscard]] bool requiresCThreadRuntime() const {
    if (executionProfile_ != ExecutionProfile::Concurrent) {
      return false;
    }
    if (omitsThreadStart_)
      return true;
    for (const auto &function : functions) {
      if (requiresCThreadConcurrency(function.cThreadOperation)) {
        return true;
      }
    }
    for (const auto &adapter : nativeCallbacks) {
      if (adapter.cThreadCallback != CThreadCallbackKind::None) {
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] const MirBody &module() const { return moduleBody; }

  [[nodiscard]] const std::optional<MirEmbeddingPlan> &embeddingPlan() const {
    return embeddingPlan_;
  }

  [[nodiscard]] const MirProgramInitializationPlan &
  programInitializationPlan() const {
    return programInitialization;
  }

  // Immutable data with no borrowed contents can outlive a caller store.
  [[nodiscard]] bool immutableStaticData(SymbolId symbol) const;

  // The initialized globals and statics whose declared type is text, known
  // from HIR before any body is lowered, so that analyses running during
  // lowering see them although their storage places do not exist yet.
  [[nodiscard]] const std::vector<SymbolId> &textStaticSymbols() const {
    return textStaticSymbols_;
  }

  [[nodiscard]] const std::optional<MirHostedStartupPlan> &
  hostedStartupPlan() const {
    return hostedStartupPlan_;
  }

  [[nodiscard]] const MirBody *hostedStartup() const {
    return hostedStartupBody ? &*hostedStartupBody : nullptr;
  }

  [[nodiscard]] const FailureMetadata &failureMetadata() const {
    return failureMetadata_;
  }

  [[nodiscard]] const std::vector<MirClassInstance> &classInstances() const {
    return classes;
  }

  // The members of every union. The members of one union are the same memory,
  // so two paths that part at such a field still overlap.
  [[nodiscard]] const std::unordered_set<SymbolId> &unionMembers() const {
    return unionMembers_;
  }

  [[nodiscard]] std::vector<MirClassInstance>::const_iterator
  findClassByType(const SemanticType &type) const {
    return classesByType_.find(classes, type);
  }

  [[nodiscard]] const std::vector<MirPayloadEnum> &payloadEnums() const {
    return payloadEnums_;
  }

  [[nodiscard]] const std::vector<MirIntegralEnum> &integralEnums() const {
    return integralEnums_;
  }

  [[nodiscard]] const MirIntegralEnum *findIntegralEnum(EnumId id) const {
    return findIntegralEnum(SemanticType::enumType(id));
  }

  [[nodiscard]] const MirIntegralEnum *
  findIntegralEnum(const SemanticType &type) const {
    const auto found =
        std::find_if(integralEnums_.begin(), integralEnums_.end(),
                     [&](const MirIntegralEnum &candidate) {
                       return candidate.type == type;
                     });
    return found == integralEnums_.end() ? nullptr : &*found;
  }

  [[nodiscard]] const MirPayloadEnum *findPayloadEnum(EnumId id) const {
    return findPayloadEnum(SemanticType::enumType(id));
  }

  [[nodiscard]] const MirPayloadEnum *
  findPayloadEnum(const SemanticType &type) const {
    const auto found = std::find_if(payloadEnums_.begin(), payloadEnums_.end(),
                                    [&](const MirPayloadEnum &candidate) {
                                      return candidate.type == type;
                                    });
    return found == payloadEnums_.end() ? nullptr : &*found;
  }

  [[nodiscard]] const std::vector<MirFunctionInstance> &
  functionInstances() const {
    return functions;
  }

  [[nodiscard]] const std::vector<MirNativeCallbackAdapter> &
  nativeCallbackAdapters() const {
    return nativeCallbacks;
  }

  [[nodiscard]] const std::vector<MirThreadTaskAdapter> &
  threadTaskAdapters() const {
    return threadTasks;
  }

  [[nodiscard]] const std::vector<MirConstructorInstance> &
  constructorInstances() const {
    return constructors;
  }

  [[nodiscard]] const std::vector<MirDestructorInstance> &
  destructorInstances() const {
    return destructors;
  }

  [[nodiscard]] const std::vector<MirLambdaInstance> &lambdaInstances() const {
    return lambdas;
  }

  [[nodiscard]] const MirFunctionInstance *
  findFunctionInstance(HirFunctionInstanceId id) const {
    return id == 0 || id > functions.size() ? nullptr : &functions[id - 1];
  }

  [[nodiscard]] const MirNativeCallbackAdapter *
  findNativeCallbackAdapter(MirNativeCallbackAdapterId id) const {
    return id == 0 || id > nativeCallbacks.size() ? nullptr
                                                  : &nativeCallbacks[id - 1];
  }

  [[nodiscard]] const MirThreadTaskAdapter *
  findThreadTaskAdapter(MirThreadTaskAdapterId id) const {
    return id == 0 || id > threadTasks.size() ? nullptr : &threadTasks[id - 1];
  }

  [[nodiscard]] const MirClassInstance *
  findClassInstance(HirClassInstanceId id) const {
    return id == 0 || id > classes.size() ? nullptr : &classes[id - 1];
  }

  [[nodiscard]] const MirConstructorInstance *
  findConstructorInstance(HirConstructorInstanceId id) const {
    return id == 0 || id > constructors.size() ? nullptr
                                               : &constructors[id - 1];
  }

  [[nodiscard]] const MirDestructorInstance *
  findDestructorInstance(HirDestructorInstanceId id) const {
    return id == 0 || id > destructors.size() ? nullptr : &destructors[id - 1];
  }

  [[nodiscard]] const MirLambdaInstance *findLambda(HirLambdaId id) const {
    return id == 0 || id > lambdas.size() ? nullptr : &lambdas[id - 1];
  }

  // A closure type names its semantic lambda, whose numbering is separate
  // from the instance ids above; the two coincide only when every semantic
  // lambda is instantiated. Resolve the exact instance by its closure type.
  [[nodiscard]] const MirLambdaInstance *
  findLambdaForType(const SemanticType &type) const {
    if (type.kind != SemanticType::Lambda)
      return nullptr;
    for (const MirLambdaInstance &instance : lambdas)
      if (instance.type == type)
        return &instance;
    return nullptr;
  }

  [[nodiscard]] std::size_t blockCount() const;

  friend bool operator==(const MirProgram &, const MirProgram &) = default;

private:
  std::vector<ForeignStorageInfo> foreignStorage_;
  friend class MirLowerer;
  friend struct MirProgramTestAccess;
  friend struct MirNativePolicyTestAccess;
  friend class Frontend;
  friend struct mir_detail::AsyncFrameLowering;
  friend struct mir_detail::StagedProgramIdentity;
  friend struct mir_detail::StagedProgramCodec;

  bool nativeObjectLayout_ = false;
  std::uint64_t semanticSnapshot_ = 0;
  bool valid_ = true;
  bool nativeBorrowProofRequired_ = false;
  bool stagedForNativeCheck_ = false;
  std::vector<MirBodyAddress> incompleteBodies_;
  SourceDebugProfile sourceDebugProfile_ = SourceDebugProfile::None;
  TargetInfo target_ = TargetInfo::host();
  ExecutionProfile executionProfile_ = ExecutionProfile::SingleThreaded;
  ProgramKind programKind_ = ProgramKind::Executable;
  FailureMetadata failureMetadata_;
  std::optional<MirEmbeddingPlan> embeddingPlan_;
  MirProgramInitializationPlan programInitialization;
  std::vector<SymbolId> textStaticSymbols_;
  // Lowering only. Discarded when the module storage places become available.
  std::vector<SymbolId> pendingImmutableData_;
  std::optional<MirHostedStartupPlan> hostedStartupPlan_;
  std::optional<MirBody> hostedStartupBody;
  MirBody moduleBody;
  std::vector<MirThreadLocalStorage> threadLocalStorage_;
  std::vector<MirPayloadEnum> payloadEnums_;
  std::vector<MirIntegralEnum> integralEnums_;
  std::vector<MirClassInstance> classes;
  ClassTypeIndex classesByType_;
  // Derived from `classes` by collectUnionMembers, wherever that list changes.
  std::unordered_set<SymbolId> unionMembers_;
  void collectUnionMembers();
  // Only authenticated bodyless declarations may carry this contract.
  std::unordered_set<HirFunctionInstanceId> noAmbientStorageImports_;
  std::set<std::pair<MirBodyKind, std::size_t>> failureFreeImports_;
  // Unlike a scalar facade, this is an ordinary GTI definition checked in
  // the producer. A no-storage proof alone is not a lifetime contract.
  std::map<HirFunctionInstanceId, std::vector<HirStorageAccess>>
      checkedPackageDefinitions_;
  bool omitsApplicationDefinitions_ = false;
  bool omitsThreadStart_ = false;
  HirProgram::HiddenImplementations hiddenImplementations_;
  HirProgram::AssumedPointerTargets assumedPointerTargets_;
  std::vector<HirProgram::OmittedStatic> omittedStatics_;
  std::map<HirFunctionInstanceId, std::string> packageRetentions_;
  std::map<HirConstructorInstanceId, std::string> packageConstructors_;
  std::map<std::pair<MirBodyKind, std::size_t>, RegionRelations>
      regionRelations_;
  std::map<HirDestructorInstanceId, std::string> packageDestructors_;
  std::map<HirLambdaId, std::string> packageLambdas_;
  std::map<std::pair<MirBodyKind, std::size_t>, std::vector<HirStorageAccess>>
      lifecycleStorage_;
  std::vector<MirFunctionInstance> functions;
  std::vector<MirNativeCallbackAdapter> nativeCallbacks;
  std::vector<MirThreadTaskAdapter> threadTasks;
  std::vector<MirConstructorInstance> constructors;
  std::vector<MirDestructorInstance> destructors;
  std::vector<MirLambdaInstance> lambdas;
};

// Returns every body exactly once in deterministic program order: module,
// each class's field/static initializers, functions, constructors,
// destructors, lambdas, then the optional hosted-startup body. An address not
// owned by the program resolves to nullptr; only Module uses owner zero and
// HostedStartup uses the exact nonzero entry function instance.
[[nodiscard]] std::vector<MirBodyAddress>
enumerateMirBodyAddresses(const MirProgram &program);
// Resolve a published constant address using the same program storage and
// concrete types for verification, constexpr replay, and LLVM emission.
struct MirConstantAddress {
  const MirPlace *storage = nullptr;
  // The root type followed by the type after each place projection.
  std::vector<const SemanticType *> types;
  const SemanticType *referent = nullptr;
  bool erased = false;
};

[[nodiscard]] const MirPlace *findMirConstantStorage(const MirProgram &program,
                                                     SymbolId symbol);
[[nodiscard]] std::optional<MirConstantAddress>
resolveMirConstantAddress(const MirProgram &program,
                          const ConstantStorageAddress &address,
                          const SemanticType &type);

// Draft RFC 0015: lowers every async function body that still suspends into
// its frame's resume body and records the frame. Deterministic, so
// optimization coherence replays it on source MIR. Returns one AsyncFrame
// record per lowered function, in body order.
[[nodiscard]] std::vector<MirTransformRecord>
lowerMirAsyncFrames(MirProgram &program);

// Where the storage of each of `places`, root places of one async resume
// body, may no longer hold the value last written there: after a suspension,
// for storage outside the frame, and once another slot has used the frame
// storage they share. Entry k of a (place, block) row tells so after the
// block's first k instructions; a row without any is absent. Debug information
// reads this. Ownership does not: nothing names such a place again before
// writing it.
[[nodiscard]] std::map<std::pair<MirPlaceId, MirBlockId>, std::vector<bool>>
mirAsyncLostStorage(const MirProgram &program, MirBodyAddress address,
                    const std::set<MirPlaceId> &places);

[[nodiscard]] const MirBody *findMirBody(const MirProgram &program,
                                         MirBodyAddress address);
[[nodiscard]] MirBody *findMirBody(MirProgram &program, MirBodyAddress address);

// Shape of a declaration-only instance-field inventory row. Source/HIR-to-MIR
// coherence independently proves that the exact field has no declaration
// initializer. Consumers must use a verified source-sealed program; this does
// not authorize omitting a required constructor write or publishing a loan.
[[nodiscard]] bool
isMirDeclarationOnlyFieldInitialization(const MirClassInstance &owner,
                                        const MirBody &body,
                                        const MirInstruction &instruction);

// A constructor record can publish a field initializer that the body leaves
// unstaged: no Initialize instruction carries that initializer, so the field
// is written from the MIR value defined by the initializer's single HIR
// argument. Returns that initializer when `instruction` defines such a value
// in constructor `owner`'s body, or nullptr when an explicit Initialize owns
// the field write, the initializer stores a reference, the body is not a
// constructor, or the record names no such argument. The record is a consumer
// of that value even when the body records no use of it, so a verified
// rewrite must not remove the instruction as unused. Lowering, optimization
// and the backend share this one rule.
[[nodiscard]] const MirConstructorInitializer *
mirRecordPublishedConstructorInitializer(const MirProgram &program,
                                         const MirBody &body, std::size_t owner,
                                         const MirInstruction &instruction);

// These exact producers and stable places are consumed by the independently
// verified range inventory, not just ordinary SSA uses. Canonical rewrites
// must preserve them until they can repair and replay the corresponding range
// publication contract. Ordinary computations inside a range body are not
// protected merely because they occur in a loop.
[[nodiscard]] const MirRangeIteration *
mirRangePublishedInstruction(const MirBody &body,
                             const MirInstruction &instruction);
[[nodiscard]] const MirRangeIteration *
mirRangePublishedElementOwner(const MirBody &body, MirPlaceId place);

// Exact protected places, in deterministic first-seen order. A missing
// answer cannot support disjointness or justify removing a use.
[[nodiscard]] std::optional<std::vector<MirPlaceId>>
mirLoanProtectedSources(const MirBody &body, MirLoanId loan);

// For may-alias and retention analyses only. When the set is unknown,
// every place in this body may be protected.
[[nodiscard]] std::vector<MirPlaceId>
mirPossibleLoanSources(const MirBody &body, MirLoanId loan);

// Conservative same-block lifecycle proof. A moved-from shell still needs
// retirement, but cannot invoke its source destructor. Zero means block end.
[[nodiscard]] bool
mirDropFollowsDefiniteMove(const MirBlock &block,
                           MirDropObligationId obligation,
                           MirInstructionId beforeInstruction = 0);

// The same proof when the block itself leaves the obligation untouched: it
// follows invoke edges, from an invoke's success or failure continuation back
// to the invoking block, until the obligation's last event. The entry of a
// shared failure cleanup needs the proof on every edge that enters it. Any
// other incoming edge, a merge or the entry stops it, so a partial CFG during
// lowering gives the complete CFG's answer. Lowering, verification and the
// backend share this one rule.
[[nodiscard]] bool
mirDropFollowsDefiniteMove(const MirBody &body, const MirBlock &block,
                           MirDropObligationId obligation,
                           MirInstructionId beforeInstruction = 0);

// Each block's incoming edge count and, when its only incoming edge is an
// invoke edge, the invoking block. Also the blocks that end by continuing
// their failure there. Lowering records each terminator as it is set; a
// complete body builds the same table at once.
struct MirInvokeContinuations {
  std::vector<std::uint32_t> incomingEdges;
  std::vector<MirBlockId> invoker;
  std::vector<bool> successEdge;
  std::unordered_map<MirBlockId, std::vector<MirBlockId>> continuing;

  void record(const MirBlock &block);
};

[[nodiscard]] MirInvokeContinuations
mirInvokeContinuations(const MirBody &body);

// The same proof against a prepared continuation table, for callers that
// query many drops of one body.
[[nodiscard]] bool mirDropFollowsDefiniteMove(
    const MirBody &body, const MirInvokeContinuations &continuations,
    const MirBlock &block, MirDropObligationId obligation,
    MirInstructionId beforeInstruction = 0);

} // namespace lang
