#pragma once

#include "gti/compiled_interface_names.h"
#include "gti/concurrency.h"
#include "gti/optional_payload.h"
#include "gti/process_memory_runtime.h"
#include "gti/program_request.h"
#include "gti/semantic_core.h"
#include "gti/source_debug.h"

#include <functional>
#include <set>
#include <span>

namespace lang {
struct LambdaNames;

// What one binding retains, as semantic analysis summarizes it for its own
// borrow-origin rules. It is not a loan: MIR derives every loan, and no later
// phase reads a summary. A summary is an immutable value naming the binding
// that formed it; sharing one is an optimization, never an identity.
struct BindingDependency;
using BindingDependencyRef = std::shared_ptr<const BindingDependency>;
// Value equality of two summaries (both absent, or equal in every fact).
[[nodiscard]] bool sameBindingDependency(const BindingDependencyRef &left,
                                         const BindingDependencyRef &right);

enum class UnsafeOperationKind {
  None,
  RawDereference,
  RawIndex,
  RawMember,
  UnionMember,
  PointerArithmetic,
  ForeignPointerCall,
  ForeignStorage,
  DeclaredUnsafeCall,
  ObjectLifetime,
  DeclaredUnsafeConstruction,
  ErasedReferenceRestore,
};

using SemanticLoanPlaceProjectionKind = PlaceProjectionKind;
using SemanticLoanPlaceProjection = PlaceProjection;
using SemanticLoanPlace = PlaceKey;

// One exact tag proposition for a typed enum subobject. A path of these
// propositions is a conjunction along nested active alternatives; it does not
// refer to a runtime load of an inactive payload or an arbitrary Boolean fact.
struct BorrowDependencyCondition {
  std::vector<SymbolId> subobject;
  SemanticType enumeration = SemanticType::Unknown;
  std::size_t variant = 0;

  friend bool operator==(const BorrowDependencyCondition &,
                         const BorrowDependencyCondition &) = default;
};

struct BorrowAlternativePath {
  std::vector<BorrowDependencyCondition> conditions;

  friend bool operator==(const BorrowAlternativePath &,
                         const BorrowAlternativePath &) = default;
};

// One field of a composed borrowed value protects its own independent owner.
// The first dependency remains in the scalar loan fields for the ordinary
// one-owner reference path; these records contain the additional dependencies.
struct SemanticLoanDependency {
  SemanticLoanPlace place;
  std::vector<SymbolId> designatedFields;
  AccessMode access = AccessMode::ReadOnly;
  bool protectsStorage = false;
  // The retained dependency whose capability was reborrowed to create this
  // one, if any. Composed carriers can retain independently borrowed parents.
  BindingDependencyRef parent;
  std::vector<BorrowDependencyCondition> conditions;

  friend bool operator==(const SemanticLoanDependency &left,
                         const SemanticLoanDependency &right) {
    return left.place == right.place &&
           left.designatedFields == right.designatedFields &&
           left.access == right.access &&
           left.protectsStorage == right.protectsStorage &&
           left.conditions == right.conditions &&
           sameBindingDependency(left.parent, right.parent);
  }
};

// Presence certifies a complete dependency set for the attached producer.
// Empty dependencies are meaningful only with that producer's exact typed
// alternative evidence (or a nonconditional dependency-free layout).
struct SemanticBorrowDependencySet {
  std::vector<SemanticLoanDependency> dependencies;
  std::vector<BorrowAlternativePath> possibleAlternatives;

  friend bool operator==(const SemanticBorrowDependencySet &,
                         const SemanticBorrowDependencySet &) = default;
};

// The evaluated address of a stored reference is independent of the complete
// set of external places that may own its referent. In particular a branch
// join must not select the first dependency as though it were that address.
struct SemanticReferenceSelection {
  const Expr *source = nullptr;
  const Expr *carrier = nullptr;
  std::vector<SymbolId> fields;
  std::vector<BorrowDependencyCondition> conditions;
  SemanticType reference = SemanticType::Unknown;
};

enum class RangeIterationStrategy {
  Structural,
  FixedArray,
  Consuming,
};

// The semantic authority for one range statement. Generated syntax remains a
// recovery/implementation detail; later phases consume these exact owner,
// access, and protocol identities instead of rediscovering a range from
// member spellings.
struct ResolvedRangeIterationInfo {
  // Semantics selects this ordinary-call lowering after resolving the range
  // owner. Its arena is retained by the same snapshot as the selected calls.
  std::shared_ptr<const RangeForStmt> consumingLowering;
  RangeIterationStrategy strategy = RangeIterationStrategy::Structural;
  SemanticType rangeType = SemanticType::Unknown;
  SemanticType iteratorType = SemanticType::Unknown;
  SemanticType sentinelType = SemanticType::Unknown;
  SemanticType elementType = SemanticType::Unknown;
  AccessMode elementAccess = AccessMode::ReadOnly;
  SymbolId owner = 0;
  SymbolId rangeCarrier = 0;
  SymbolId iterator = 0;
  SymbolId sentinel = 0;
  SymbolId element = 0;
  // Synthetic per-iteration staging: a reference alias for place yields, or
  // an independent lexical value for value yields. Its exact producer and
  // declaration identity remain part of the range contract.
  SymbolId elementOwner = 0;
  FunctionId beginFunction = 0;
  FunctionId endFunction = 0;
  FunctionId compareFunction = 0;
  FunctionId dereferenceFunction = 0;
  FunctionId incrementFunction = 0;
  std::uint64_t arrayLength = 0;
  bool ownsRangeTemporary = false;
  // The selected zero-argument read-only endpoint returns a value with no
  // retained reference or stored-owner dependency. This permits MIR to park a
  // fresh hidden mutable cursor while evaluating that exact endpoint.
  bool nonBorrowingEndpoint = false;
  bool materializesElementValue = false;
  // The selected read-only operator* yields a copyable value whose borrowed
  // state its signature writes only in the cursor class's own lifetime
  // parameters (or `static`): the element borrows what the cursor stores,
  // never the cursor or the range shell, so it survives advancement.
  bool elementBorrowsCursorRegions = false;
  // Each step of a mutable traversal lends a different element: a fixed
  // array's do, and a cursor class asserts it with [[unsafe_disjoint]].
  bool disjointElements = false;
};

enum class StructuredBindingProjectionKind {
  Field,
  ArrayElement,
};

struct StructuredBindingElementInfo {
  const VariableDecl *declaration = nullptr;
  BindingInfo binding;
  StructuredBindingProjectionKind projection =
      StructuredBindingProjectionKind::Field;
  SymbolId field = 0;
  std::uint64_t index = 0;
};

struct StructuredBindingInfo {
  BindingInfo source;
  std::vector<StructuredBindingElementInfo> elements;
  // A range already owns/borrows its current element. Decompose that place
  // through ordinary checked reference locals, without another owner/copy.
  StmtList rangeProjections;
};

enum class CallableInvocationCapability {
  Read,
  Mutable,
  Once,
};

[[nodiscard]] constexpr CallableInvocationCapability
callableInvocationCapability(AccessMode access) {
  return access == AccessMode::Mutable ? CallableInvocationCapability::Mutable
                                       : CallableInvocationCapability::Read;
}

[[nodiscard]] constexpr CallableInvocationCapability
callableInvocationCapability(ReceiverMutability mutability) {
  switch (mutability) {
  case ReceiverMutability::ReadOnly:
    return CallableInvocationCapability::Read;
  case ReceiverMutability::Mutable:
    return CallableInvocationCapability::Mutable;
  case ReceiverMutability::Consuming:
    return CallableInvocationCapability::Once;
  }
  return CallableInvocationCapability::Read;
}

[[nodiscard]] constexpr bool
callableCapabilitySatisfies(CallableInvocationCapability provided,
                            CallableInvocationCapability required) {
  switch (required) {
  case CallableInvocationCapability::Read:
    return provided == CallableInvocationCapability::Read;
  case CallableInvocationCapability::Mutable:
    return provided == CallableInvocationCapability::Read ||
           provided == CallableInvocationCapability::Mutable;
  case CallableInvocationCapability::Once:
    return true;
  }
  return false;
}

// What selecting an overload reads of an argument beyond its type.
struct CallableArgumentPlace {
  ValueCategory category = ValueCategory::Value;
  AccessMode access = AccessMode::ReadOnly;
};

struct CallableSignatureRequirement {
  const Call *source = nullptr;
  SemanticType returnType = SemanticType::Void;
  std::vector<SemanticType> parameterTypes;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  // Direct arguments of open callables and arms of inferred conditional
  // values may defer their result. Concrete semantics resolves an exact
  // non-void, non-borrowing value before HIR.
  bool inferResultFromInstantiation = false;
  // Of a call that this program did not check, which has no source here.
  std::vector<std::optional<CallableArgumentPlace>> places;
};

// The part of a resolved call that says which instance it selects.
struct CallableForwardingInstance {
  SemanticType dispatchOwner = SemanticType::Unknown;
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
};

struct CallableForwardingRequirement {
  const Call *source = nullptr;
  FunctionId function = 0;
  std::size_t parameterIndex = 0;
  // Of a call that this program did not check, which has no source here.
  std::shared_ptr<const CallableForwardingInstance> recorded;
};

enum class CallableBoundary {
  Confined,
  Owned,
};

enum class CallableOwnedTransportKind {
  ExactReturn,
  ExactField,
  ThreadTask,
  // An ordinary owned value at parameter entry. Subsequent transfers and
  // cleanup are governed by value/loan/lifecycle analysis, not return syntax.
  Value,
};

struct CallableOwnedTransport {
  CallableOwnedTransportKind kind = CallableOwnedTransportKind::ExactReturn;
  SemanticType destinationType = SemanticType::Unknown;
  SymbolId field = 0;

  friend bool operator==(const CallableOwnedTransport &,
                         const CallableOwnedTransport &) = default;
};

struct CallableArgumentBoundary {
  std::size_t parameterIndex = 0;
  CallableBoundary boundary = CallableBoundary::Confined;

  friend bool operator==(const CallableArgumentBoundary &,
                         const CallableArgumentBoundary &) = default;
};

// The exact source callable selected for a managed-thread task. A concrete
// task names exactly one function declaration or one lambda declaration; the
// selected invocation capability is retained so later phases never reopen
// operator() selection from the host-language type.
struct ResolvedThreadTaskEntry {
  FunctionId function = 0;
  LambdaId lambda = 0;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;

  friend bool operator==(const ResolvedThreadTaskEntry &,
                         const ResolvedThreadTaskEntry &) = default;
};

// A type-level prerequisite for a confined, join-all worker boundary. This is
// not permission to spawn: the invocation must additionally retain the actual
// origin loans and prove joining before any normal/failure continuation. A
// successful query never changes the type's ordinary transfer/share traits.
struct ScopedThreadTaskDependency {
  std::vector<SymbolId> fields;
  SemanticType reference = SemanticType::Unknown;

  friend bool operator==(const ScopedThreadTaskDependency &,
                         const ScopedThreadTaskDependency &) = default;
};

struct ScopedThreadTaskShape {
  SemanticType taskType = SemanticType::Unknown;
  ResolvedThreadTaskEntry entry;
  std::vector<ScopedThreadTaskDependency> dependencies;

  friend bool operator==(const ScopedThreadTaskShape &,
                         const ScopedThreadTaskShape &) = default;
};

// One consumed task of a synchronous join-all invocation. The dependencies
// name the existing checked places, not a second concurrency provenance map.
// Their endpoint is the enclosing call's completion (including failure).
struct ResolvedScopedThreadTask {
  ScopedThreadTaskShape shape;
  std::vector<SemanticLoanDependency> dependencies;

  friend bool operator==(const ResolvedScopedThreadTask &,
                         const ResolvedScopedThreadTask &) = default;
};

struct CallableParameterContract {
  std::size_t parameterIndex = 0;
  GenericParameterId genericParameter = 0;
  SemanticType callableType = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  CallableBoundary boundary = CallableBoundary::Confined;
  std::optional<CallableOwnedTransport> ownedTransport;
  std::vector<CallableSignatureRequirement> signatures;
  std::vector<CallableForwardingRequirement> forwardings;
};

enum class IntrinsicKind {
  None,
  SyntaxSize,
  SyntaxText,
  SyntaxKind,
  SyntaxAdjacent,
  SyntaxRawText,
  SyntaxInterpolations,
  SyntaxLex,
  SyntaxRawSpan,
  SyntaxSlice,
  SyntaxGroup,
  SyntaxSpan,
  SyntaxLiteral,
  SyntaxStringLiteral,
  SyntaxPunctuation,
  SyntaxIdentifier,
  SyntaxKeyword,
  SyntaxFresh,
  SyntaxReference,
  SyntaxJoin,
  SyntaxParse,
  SyntaxSplice,
  SyntaxFail,
  SyntaxFailRelated,
  SyntaxReadStringLiteral,
  SyntaxStringValue,
  SyntaxSourceSpan,
  // std.macro: package roots and tracked file reads (RFC 0018).
  MacroCaller,
  MacroDefinition,
  MacroPackageName,
  MacroHasDependency,
  MacroDependency,
  MacroRead,
  MacroFileFound,
  MacroFileContents,
  MacroFilePath,
  MacroFileSpan,

  NumericTypeParameterConversion,
  NumericAliasConversion,
  DefaultTypeParameterConstruction,
  Move,
  AllocateUniqueOwner,
  UniqueOwnerBorrow,
  UniqueOwnerBorrowMut,
  UniqueOwnerIsNull,
  UniqueOwnerSwap,
  UniqueOwnerUpcast,
  IntegerWrappingAdd,
  IntegerWrappingSubtract,
  IntegerWrappingMultiply,
  IntegerSaturatingAdd,
  IntegerSaturatingSubtract,
  IntegerSaturatingMultiply,
  IntegerAddOverflows,
  IntegerSubtractOverflows,
  IntegerMultiplyOverflows,
  StorageBoundsCheck,
  OptionalStorageHasValue,
  OptionalStorageConstruct,
  OptionalStorageRead,
  OptionalStorageReadMut,
  OptionalStorageReset,
  PolymorphicStorageHasValue,
  PolymorphicStorageConstruct,
  PolymorphicStorageRead,
  PolymorphicStorageReadMut,
  PolymorphicStorageReset,
  EraseReference,
  EraseReferenceMut,
  RestoreReference,
  RestoreReferenceMut,
  FunctionPointerFromItem,
  FunctionPointerInvoke,
  StringViewSize,
  StringViewEmpty,
  ArrayRangeBegin,
  ArraySize,
  ThreadHandleEmpty,
  ThreadSpawn,
  ThreadJoinable,
  ThreadJoin,
  // Moves a successful typed join's owned result out of its handle.
  ThreadResultTake,
  ThreadAutoJoin,
  AtomicLoad,
  AtomicStore,
  AtomicExchange,
  AtomicCompareExchange,
  AtomicWait,
  AtomicNotifyOne,
  AtomicNotifyAll,
  MutexLock,
  MutexUnlock,
  MutexGuardActive,
  MutexGuardRead,
  MutexGuardReadMut,
  MutexLockFailure,
  ExactTypeParameterConstruction,
  RequireKey,
  RequireContainerArgument,
  Panic,
  FailEmptyOwner,
  FailInactiveValue,
  FailInactiveError,
  SharedOwnerEmpty,
  SharedOwnerFromUnique,
  SharedOwnerClone,
  SharedOwnerBorrow,
  SharedOwnerIsNull,
  SharedOwnerUseCount,
  SharedOwnerSwap,
  SharedOwnerUpcast,
  SourceFileName,
  SourceFunctionName,
  SourceLine,
  SourceColumn,
  // Written expression metadata, folded to a literal before executable HIR.
  SourceExpressionText,
  // Compile-time reflection queries (std/meta). Folded to program constants
  // in semantics whenever their generic arguments are concrete; they never
  // execute.
  MetaFieldCount,
  MetaFieldName,
  MetaFieldIsPublic,
  MetaFieldHasDefault,
  MetaTypeName,
  // Exact type identity for checked erasure, empty if unavailable.
  MetaTypeIdentity,
  MetaTypeKind,
  MetaFieldAttributeCount,
  MetaFieldHasAttribute,
  MetaTypeAttributeCount,
  MetaTypeHasAttribute,
  // <T, Trait>: 0 payload enum, 1 generic instance, 2 reflectable,
  // 3 signed integral; further selectors are shared with generic proof
  // transport in semantic_reflection_traits.h.
  MetaTypeTrait,
  // <T, U, Relation>: 0 exact type identity, 1 exact enum underlying type.
  MetaTypeRelation,
  MetaEnumeratorCount,
  MetaEnumeratorName,
  // <E, I>: the enumerator as a constant of E (integral enums).
  MetaEnumeratorValue,
  MetaPayloadCount,
  MetaPayloadName,
  MetaBaseCount,
  MetaArgumentCount,
  // Callable metadata: methods (including operators and static methods) in
  // declaration order, constructors in declaration order, their parameters.
  MetaMethodCount,
  MetaMethodName,
  // <T, I, Trait>: 0 static, 1 operator, 2 constexpr, 3 virtual, 4 mutable
  // receiver, 5 public.
  MetaMethodTrait,
  MetaMethodParameterCount,
  MetaParameterName,
  MetaConstructorCount,
  MetaConstructorParameterCount,
  MetaConstructorParameterName,
  // <T, Kind, I>: 0 type, 1 field, 2 enumerator, 3 method, 4 constructor.
  MetaDeclarationLine,
  MetaDeclarationFile,
  // <T>: the qualified name of T's primary declaration, without arguments.
  MetaTypePrimaryName,
  // Attribute value access: semantics records the attribute's constant on the
  // call and aliases it to a construction of the attribute struct.
  MetaFieldAttribute,
  MetaTypeAttribute,
  // Declared default value: semantics aliases the call to a clone of the
  // field's default initializer.
  MetaFieldDefault,
  // Reflected field access: semantics analyses the field projection it
  // denotes and aliases the call to it.
  MetaFieldGet,
  MetaFieldGetMut,
  // Structural construction: semantics selects the subject's designated
  // constructor for the call's arguments, so the call is a construction.
  MetaConstruct,
  SimdAdd,
  SimdSubtract,
  SimdMultiply,
  SimdDivide,
  SimdEqual,
  SimdLess,
  // Sealed initialized-place transfers: all owned inputs are prepared before
  // entry; eligible generated relocation cannot fail or invoke user code.
  RestoringExchange,
  RestoringSwap,
  RestoringIndexedSwap,
  EnumUnderlyingValue,
  RawBorrow,
  RawBorrowMut,
  RawPointerConversion,
  ObjectSize,
  ObjectAlignment,
  ObjectDestroy,
  ObjectConstruct,
  ObjectRelocate,
  ObjectRelocateRange,
  ObjectTake,
  RequireVacantStorage,
  RequireLiveStorage,
  RequireRelocationCapacity,
  RequireRelocationSource,
  RequireRelocationDestination,
  TextViewFromAddress,
  CStringFromAddress,
  RequireAllocation,
  ThreadScope,
  AtomicFetchAddWrapping,
  AtomicFetchSubWrapping,
  // Unsafe address validity is separate from checked dependency retention:
  // (T* destination, mut Owner& storage, T completedValue).
  ObjectInitializeOwned,
  // Shared typed access with both physical owner and retained-content proof.
  ObjectBorrowOwned,
  ObjectRelocateOwned,
  // Final-address construction with a checked destination-owner witness.
  ObjectConstructOwned,
  // Exclusive typed access with an independently tracked content dependency.
  ObjectBorrowOwnedMut,
  // Compile-time allocation floor. ConstantEvaluation is true only inside the
  // MIR constant evaluator; every backend lowers it to false, so the runtime
  // path is the only reachable one there. ConstantAllocate/ConstantRelease are
  // evaluator-owned storage operations that no backend ever executes.
  ConstantEvaluation,
  ConstantAllocate,
  ConstantRelease,
  // Narrows a counted text view in place to [offset, offset + count). The
  // unsafe caller proves that extent; the view keeps its owner dependency.
  TextViewNarrow,
  // Draft RFC 0015 frame operations, bound in the prelude by declaration
  // identity. Each is a fixed-offset access of the frame header; scheduling
  // policy (the run queue, wakes) is ordinary std.async source.
  AsyncTaskReady,
  AsyncTaskFrame,
  AsyncTaskTake,
  // Async slice 3 task groups: a released task's frame keeps running owned
  // by a group registry slot; adopt re-wraps it to take its result. The
  // group token (AsyncTaskGroup) is made from, read as and released to its
  // slot.
  AsyncTaskRelease,
  AsyncTaskAdopt,
  AsyncGroupMake,
  AsyncGroupSlot,
  AsyncGroupRelease,
  AsyncWakerNone,
  AsyncWakerIsNone,
  AsyncWakerDone,
  AsyncWakerNext,
  AsyncWakerSetNext,
  AsyncWakerWaiter,
  AsyncWakerSetWaiter,
  AsyncWakerWait,
  AsyncWakerSetWait,
  AsyncWakerSibling,
  AsyncWakerSetSibling,
  AsyncWakerFlags,
  AsyncWakerSetFlags,
  AsyncWakerPark,
  AsyncWakerSetPark,
  AsyncWakerWaitToken,
  AsyncWakerSetWaitToken,
  AsyncWakerGroup,
  AsyncWakerSetGroup,
  AsyncWakerResume,
  // Failure reports (RFC 0015 question 16). Begin lets this thread's failure
  // report ask std.async, through its completion hook, which awaits are
  // pending; WakerReport names one frame to that report.
  AsyncReportBegin,
  AsyncWakerReport,
  // Whether this thread is running failure cleanup. A failure chain never
  // rejoins normal execution, so std.async refuses to resume frames there.
  AsyncFailureCleanupActive,
  // Construct a counted view's code units in vacant evaluator-owned storage.
  ConstantConstructText,
  // Retire a live prefix of evaluator-owned character slots in reverse.
  ConstantDestroyChars,
  Count,
};

[[nodiscard]] inline bool
constantCharacterStorageParameters(IntrinsicKind kind,
                                   std::span<const SemanticType> types) {
  if (types.empty() ||
      types.front() != SemanticType::rawPointerTo(SemanticType::Char))
    return false;
  if (kind == IntrinsicKind::ConstantDestroyChars)
    return types.size() == 2 && types[1] == SemanticType::UInt64;
  return kind == IntrinsicKind::ConstantConstructText && types.size() == 4 &&
         types[1] == SemanticType::StringView &&
         types[2] == SemanticType::UInt64 && types[3] == SemanticType::UInt64;
}

// Terminal failure identity is separate from message capture and owner policy.
[[nodiscard]] constexpr bool syntaxIntrinsic(IntrinsicKind kind) {
  return kind >= IntrinsicKind::SyntaxSize &&
         kind <= IntrinsicKind::MacroFileSpan;
}

[[nodiscard]] inline bool intrinsicTracksCaller(IntrinsicKind intrinsic) {
  return intrinsic == IntrinsicKind::Panic ||
         intrinsic == IntrinsicKind::FailInactiveValue ||
         intrinsic == IntrinsicKind::FailInactiveError;
}

[[nodiscard]] inline std::optional<DefinedFailureOutcome>
intrinsicTerminalFailureOutcome(IntrinsicKind intrinsic) {
  switch (intrinsic) {
  case IntrinsicKind::Panic:
    return DefinedFailureOutcome{DefinedFailureCode::Panic,
                                 DefinedFailureDetail::ExplicitPanic};
  case IntrinsicKind::FailEmptyOwner:
    return DefinedFailureOutcome{DefinedFailureCode::EmptyOwnerAccess,
                                 DefinedFailureDetail::MemberAccess};
  case IntrinsicKind::FailInactiveValue:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidExpectedAccess,
                                 DefinedFailureDetail::ValueOnError};
  case IntrinsicKind::FailInactiveError:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidExpectedAccess,
                                 DefinedFailureDetail::ErrorOnValue};
  default:
    return std::nullopt;
  }
}

// These checks consume a source-computed condition, not a storage object.
// The declaration-bound intrinsic selects the failure family; neither MIR
// nor a backend needs to inspect a container or rediscover its slot policy.
[[nodiscard]] inline std::optional<DefinedFailureOutcome>
intrinsicBooleanFailureOutcome(IntrinsicKind intrinsic) {
  switch (intrinsic) {
  case IntrinsicKind::RequireAllocation:
    return DefinedFailureOutcome{DefinedFailureCode::AllocationFailure,
                                 DefinedFailureDetail::PrivateStorage};
  case IntrinsicKind::RequireKey:
    return DefinedFailureOutcome{DefinedFailureCode::KeyNotFound,
                                 DefinedFailureDetail::KeyLookup};
  case IntrinsicKind::RequireContainerArgument:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidContainerArgument,
                                 DefinedFailureDetail::ContainerArgument};
  case IntrinsicKind::RequireVacantStorage:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidStorageState,
                                 DefinedFailureDetail::DuplicateConstruction};
  case IntrinsicKind::RequireLiveStorage:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidStorageState,
                                 DefinedFailureDetail::UninitializedAccess};
  case IntrinsicKind::RequireRelocationCapacity:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidStorageState,
                                 DefinedFailureDetail::RelocationCapacity};
  case IntrinsicKind::RequireRelocationSource:
    return DefinedFailureOutcome{DefinedFailureCode::InvalidStorageState,
                                 DefinedFailureDetail::InvalidRelocationSource};
  case IntrinsicKind::RequireRelocationDestination:
    return DefinedFailureOutcome{
        DefinedFailureCode::InvalidStorageState,
        DefinedFailureDetail::OccupiedRelocationDestination};
  default:
    return std::nullopt;
  }
}

[[nodiscard]] constexpr bool simdIntrinsic(IntrinsicKind intrinsic) {
  return intrinsic >= IntrinsicKind::SimdAdd &&
         intrinsic <= IntrinsicKind::SimdLess;
}

[[nodiscard]] constexpr bool simdComparisonIntrinsic(IntrinsicKind intrinsic) {
  return intrinsic == IntrinsicKind::SimdEqual ||
         intrinsic == IntrinsicKind::SimdLess;
}

// A compiler-resolved source call site. These facts are language meaning, not
// a backend spelling: HIR captures them while expanding caller-side defaults,
// MIR preserves and verifies them, and each backend only chooses a concrete
// representation for the already-resolved values.
struct SourceLocationLiteral {
  std::string file;
  std::string function;
  std::uint32_t line = 0;
  std::uint32_t column = 0;

  friend bool operator==(const SourceLocationLiteral &,
                         const SourceLocationLiteral &) = default;
};

struct IntegerArithmeticIntrinsic {
  CheckedIntegerOperation operation = CheckedIntegerOperation::Add;
  IntegerArithmeticMode mode = IntegerArithmeticMode::Wrapping;
};

[[nodiscard]] std::optional<IntegerArithmeticIntrinsic>
integerArithmeticIntrinsic(IntrinsicKind intrinsic);

// These classify selected compiler-owned type declarations from the trusted
// prelude. Source spelling alone never selects one of these capabilities.
enum class CompilerCapabilityTypeKind {
  None,
  UniqueOwner,
  TextView,
  CString,
  OptionalStorage,
  PolymorphicStorage,
  ErasedObject,
  FunctionPointer,
  ThreadHandle,
  AtomicStorage,
  MutexStorage,
  MutexLockToken,
  SharedOwner,
  UninitializedStorage,
  NativeCScalar,
  // Draft RFC 0015: std::task<T> (one frame pointer, move-only, thread
  // confined) and gti_internal::async_waker (copyable frame-header handle).
  AsyncTask,
  AsyncWaker,
  // Async slice 3: gti_internal::async_group, a task group's must-finish
  // token (one registry slot index, move-only, thread confined, no loans).
  AsyncTaskGroup,
};

enum class ProgramEntryKind {
  None,
  NoArguments,
  OwnedArguments,
};

enum class ProgramStorageKind {
  NamespaceGlobal,
  StaticField,
  FunctionLocal,
};

enum class ProgramInitializationStepRole {
  DataOnly,
  Initializer,
};

struct ProgramInitializationStep {
  ProgramInitializationStepId id = 0;
  SourceUnitId sourceUnit = 0;
  ProgramStorageKind kind = ProgramStorageKind::NamespaceGlobal;
  ProgramInitializationStepRole role =
      ProgramInitializationStepRole::Initializer;
  const VariableDecl *declaration = nullptr;
  SymbolId symbol = 0;
  ClassId ownerClass = 0;
  bool requiresActiveCleanup = false;
  bool threadLocal = false;
  FunctionId ownerFunction = 0;
  DefinedFailureOperation ensureFailure;
  SourceSpan declarationSpan;
  std::optional<ConstantValue> dataConstant;

  friend bool operator==(const ProgramInitializationStep &left,
                         const ProgramInitializationStep &right) {
    return left.id == right.id && left.sourceUnit == right.sourceUnit &&
           left.kind == right.kind && left.role == right.role &&
           left.declaration == right.declaration &&
           left.symbol == right.symbol && left.ownerClass == right.ownerClass &&
           left.requiresActiveCleanup == right.requiresActiveCleanup &&
           left.threadLocal == right.threadLocal &&
           left.ownerFunction == right.ownerFunction &&
           left.ensureFailure == right.ensureFailure &&
           left.dataConstant == right.dataConstant &&
           left.declarationSpan.source == right.declarationSpan.source &&
           left.declarationSpan.start == right.declarationSpan.start &&
           left.declarationSpan.end == right.declarationSpan.end &&
           left.declarationSpan.line == right.declarationSpan.line;
  }
};

struct ProgramInitializationPlan {
  std::vector<SourceUnitId> unitOrder;
  std::vector<ProgramInitializationStep> steps;

  [[nodiscard]] const ProgramInitializationStep *
  findStepForSymbol(SymbolId symbol) const;

  friend bool operator==(const ProgramInitializationPlan &,
                         const ProgramInitializationPlan &) = default;
};

struct HostedProgramEntryPlan {
  FunctionId entry = 0;
  ProgramEntryKind kind = ProgramEntryKind::None;
  FunctionId appendFunction = 0;
  ConstructorId vectorConstructor = 0;
  ConstructorId stringConstructor = 0;
  SourceUnitId sourceUnit = 0;
  SourceSpan mainAnchor;
  DefinedFailureOperation validateCount;
  DefinedFailureOperation convertCount;

  friend bool operator==(const HostedProgramEntryPlan &left,
                         const HostedProgramEntryPlan &right) {
    return left.entry == right.entry && left.kind == right.kind &&
           left.appendFunction == right.appendFunction &&
           left.vectorConstructor == right.vectorConstructor &&
           left.stringConstructor == right.stringConstructor &&
           left.sourceUnit == right.sourceUnit &&
           left.mainAnchor.source == right.mainAnchor.source &&
           left.mainAnchor.start == right.mainAnchor.start &&
           left.mainAnchor.end == right.mainAnchor.end &&
           left.mainAnchor.line == right.mainAnchor.line &&
           left.validateCount == right.validateCount &&
           left.convertCount == right.convertCount;
  }
};

enum class BorrowOriginKind {
  None,
  Receiver,
  Argument,
  Global,
};

// One returned reference-bearing path and the exact caller-relative field
// path supplying it. Empty resultFields denotes a reference return itself.
// The semantic declaration owns this contract; HIR/MIR preserve it verbatim
// and verification checks it against executable return and call publications.
struct BorrowedFieldOrigin {
  std::vector<SymbolId> resultFields;
  BorrowOriginKind origin = BorrowOriginKind::None;
  std::size_t parameter = 0;
  // A Global origin's static storage root; sourceFields select within it.
  SymbolId globalRoot = 0;
  std::vector<SymbolId> sourceFields;
  AccessMode access = AccessMode::ReadOnly;
  std::vector<BorrowDependencyCondition> resultConditions;
  std::vector<BorrowDependencyCondition> sourceConditions;

  friend bool operator==(const BorrowedFieldOrigin &,
                         const BorrowedFieldOrigin &) = default;
};

// A complete caller-visible result contract. Origins are declaration-relative
// parameters/receiver projections, never a callee's local places or loan IDs.
// Absence means unknown; an empty dependency list still requires the exact
// typed alternative inventory proved by every reachable normal return.
struct FunctionBorrowDependencySummary {
  std::vector<BorrowedFieldOrigin> dependencies;
  std::vector<BorrowAlternativePath> possibleAlternatives;

  friend bool operator==(const FunctionBorrowDependencySummary &,
                         const FunctionBorrowDependencySummary &) = default;
};

// Context-free result-domain restriction. Each caller independently proves
// supplier availability from its own typed actual-argument facts; this helper
// neither establishes origins nor interprets loans, producers, or signatures.
enum class BorrowSupplierAvailability { Available, Impossible, Unknown };
enum class BorrowResultDomainStatus { Known, Unknown, NoNormalResult };
struct RestrictedBorrowResultDomain {
  BorrowResultDomainStatus status = BorrowResultDomainStatus::Unknown;
  std::vector<BorrowAlternativePath> possibleAlternatives;
  std::vector<std::size_t> dependencies;
};

// Requires an independently validated typed declaration contract. Mappings for
// one result field/guard/access are alternative suppliers (OR), not independent
// prerequisites. An unresolved supplier never becomes an impossible supplier;
// pruning every alternative is not a dependency-free normal result.
[[nodiscard]] RestrictedBorrowResultDomain restrictCompleteBorrowResultDomain(
    const FunctionBorrowDependencySummary &summary,
    std::span<const BorrowSupplierAvailability> suppliers);

// A restored referent's abstract checked field dependency. The unsafe exact-T
// restoration contract certifies these fields belong to the original object;
// every dependency remains bounded by the input opaque reference witness.
struct RestoredBorrowField {
  std::vector<SymbolId> fields;
  SemanticType referenceType = SemanticType::Unknown;

  friend bool operator==(const RestoredBorrowField &,
                         const RestoredBorrowField &) = default;
};

// An exact, domain-independent global/static storage origin. Callers qualify
// this place into their own semantic/HIR/MIR body domain.
struct BorrowOriginPlace {
  SymbolId root = 0;
  std::vector<PlaceProjection> projections;

  [[nodiscard]] bool valid() const { return root != 0; }

  friend bool operator==(const BorrowOriginPlace &,
                         const BorrowOriginPlace &) = default;
};

// A receiver-relative path to private owning storage returned through
// its checked borrow operation. This describes an accessor, not permission to
// consume an arbitrary reference. MIR independently verifies the source body.
struct OwnedPointeeProjection {
  std::vector<SymbolId> fields;
  IntrinsicKind borrowIntrinsic = IntrinsicKind::None;

  friend bool operator==(const OwnedPointeeProjection &,
                         const OwnedPointeeProjection &) = default;
};

// A source-derived precondition for turning an unknown raw input into a
// checked borrow. These are not loans: passing a pointer does not retain it.
// Formal indices survive concrete generic substitution and wrapper calls.
struct RawBorrowContract {
  std::size_t pointerParameter = 0;
  bool pointerReceiver = false;
  std::optional<std::size_t> ownerParameter;
  bool ownerReceiver = false;
  std::vector<PlaceProjection> ownerProjections;
  AccessMode access = AccessMode::ReadOnly;

  friend bool operator==(const RawBorrowContract &,
                         const RawBorrowContract &) = default;
};

// A text field of a formal or of the receiver (L-OWN-02). With `payload`, the
// text payload of the field's payload enum.
struct OwnerlessTextField {
  bool receiver = false;
  std::size_t parameter = 0;
  SymbolId field = 0;
  SymbolId payload = 0;

  friend auto operator<=>(const OwnerlessTextField &,
                          const OwnerlessTextField &) = default;
};

// A by-value text formal that a function returns in a direct text field of a
// fresh result (L-OWN-02): a call's result holds that argument's text there,
// so a dynamic argument publishes its owner at the field.
struct PublishedTextField {
  std::size_t parameter = 0;
  SymbolId field = 0;

  friend auto operator<=>(const PublishedTextField &,
                          const PublishedTextField &) = default;
};

// What a signature's written lifetimes say about storing one input in another
// (RFC 0004). Input 0 is the receiver; others are one more than a parameter's
// index. A destination written without lifetimes has no rows and is
// unconstrained. One written with them has a row for each other input.
struct DeclaredStore {
  std::size_t destination = 0;
  std::size_t source = 0;
  // The source's lifetime is the destination's or outlives it.
  bool permitted = false;
  // A written lifetime grants the permission, so every caller treats the
  // source as stored. A shared type parameter alone only permits the store.
  bool assumed = false;
  // The source is a read-only reference in the destination's lifetime, so the
  // body may store a borrow of what it refers to, as `owner.view()` does.
  bool referent = false;

  friend auto operator<=>(const DeclaredStore &,
                          const DeclaredStore &) = default;
};

// Resolved source optimization requests. They affect code-generation policy,
// never control flow, ownership, failure behavior or the function's ABI.
enum class FunctionInlining { Default, Hint, Never };

struct FunctionCodegenAttributes {
  FunctionInlining inlining = FunctionInlining::Default;
  bool cold = false;

  friend auto operator<=>(const FunctionCodegenAttributes &,
                          const FunctionCodegenAttributes &) = default;
};

struct GenericBody;

struct FunctionInfo {
  FunctionId id = 0;
  SourceUnitId sourceUnit = 0;
  const FunctionDecl *declaration = nullptr;
  // The declaration owns the API; a separate definition owns executable
  // syntax, parameter bindings and definition-site lookup.
  const FunctionDecl *definition = nullptr;
  [[nodiscard]] const FunctionDecl *bodyDeclaration() const {
    return definition != nullptr ? definition : declaration;
  }
  std::string qualifiedName;
  std::vector<std::string> namespaceScope;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  std::size_t requiredParameterCount = 0;
  std::vector<std::size_t> defaultArgumentEffectOwners;
  std::vector<GenericParameterInfo> genericParameters;
  std::vector<AppliedConceptRequirement> requirements;
  bool parameterPack = false;
  ClassId ownerClass = 0;
  bool entryPoint = false;
  ProgramEntryKind entryKind = ProgramEntryKind::None;
  FunctionId entryArgumentAppendFunction = 0;
  bool staticMember = false;
  bool internalLinkage = false;
  bool constexprFunction = false;
  // The body or its selected closure consumes syntax capabilities.
  bool proceduralOnly = false;
  bool requiresUnsafe = false;
  bool neverReturns = false;
  bool tracksCaller = false;
  FunctionCodegenAttributes codegenAttributes;
  bool discardableResult = false;
  bool macroExpansion = false;
  bool threadConfinedCallback = false;
  bool testFunction = false;
  // Draft RFC 0015: `async T f(...)`. returnType is the call type std::task<T>;
  // the body returns asyncResultType() = T.
  bool isAsync = false;
  [[nodiscard]] SemanticType asyncResultType() const {
    return isAsync && returnType.kind == SemanticType::Class &&
                   returnType.arguments.size() == 1
               ? returnType.arguments.front()
               : SemanticType(SemanticType::Unknown);
  }
  // Draft RFC 0015: the scheduler's completion hook, bound by its identity
  // in the standard `std.async` unit. A completing async frame calls it
  // with itself.
  bool asyncCompletion = false;
  CThreadRuntimeOperation cThreadOperation = CThreadRuntimeOperation::None;
  ProcessMemoryRuntimeOperation processMemoryOperation =
      ProcessMemoryRuntimeOperation::None;
  // Derived from resolved calls, after all source bodies have been analyzed.
  bool requiresCThreadRuntime = false;
  std::vector<RawBorrowContract> rawBorrowContracts;
  // Sorted and unique: formals a returned construction or call relays
  // instead of requiring them ownerless.
  std::vector<PublishedTextField> publishedTextFields;
  std::vector<DeclaredStore> declaredStores;
  // Reference parameters, by position, whose referent the result never
  // borrows itself: the result is written in a region the reference's own
  // region is not declared to outlive, so only references the referent
  // stores can supply it, as in `int&<a> pick(Pair<a>& p)` (RFC 0004).
  std::vector<std::size_t> storedOnlyResultParameters;
  // Positive declaration proof for a reference result. Empty sourceFields
  // means the referent itself. Stored paths include their exact alternatives.
  // Independent of the caller's conservative dependency inventory.
  std::vector<BorrowedFieldOrigin> referenceResultSuppliers;
  // The receiver's direct text field that every returned reference to text
  // designates (L-OWN-02): reading the result reads that field.
  std::optional<OwnerlessTextField> returnedTextReference;
  // Every dependent value the function returns views the referent of its
  // read-only reference formal returnBorrowParameter at the path of its one
  // returnBorrowFields mapping (L-OWN-02). A body fact.
  bool dependentTextReturn = false;
  LanguageLinkage linkage = LanguageLinkage::Gti;
  std::string externalSymbol;
  std::optional<std::size_t> cArrayCountParameter;
  bool virtualMethod = false;
  bool pureVirtual = false;
  bool overrideMethod = false;
  IntrinsicKind intrinsic = IntrinsicKind::None;
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  bool explicitReturnBorrowOrigin = false;
  std::size_t returnBorrowParameter = 0;
  AccessMode returnBorrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> returnBorrowParameters;
  std::vector<BorrowedFieldOrigin> returnBorrowFields;
  std::optional<FunctionBorrowDependencySummary> completeReturnBorrow;
  std::optional<BorrowOriginPlace> returnBorrowPlace;
  // Body-proven restoration of a checked referent from the single opaque
  // return-borrow argument. Never inferred from a signature or public name.
  bool restoresReferenceResult = false;
  std::vector<RestoredBorrowField> restoredBorrowFields;
  // The inputs that the task a synchronous function returns may borrow, by
  // declared parameter: a body fact. Without it every borrowing input may.
  struct TaskInputs {
    bool receiver = false;
    std::vector<std::size_t> parameters;
  };
  std::optional<TaskInputs> taskInputs;
  std::optional<OwnedPointeeProjection> ownedPointeeProjection;
  std::vector<FunctionId> virtualRoots;
  std::vector<CallableParameterContract> callableParameters;
  bool compilerPrivate = false;

  // Source contracts use formal declaration indices. Concrete contracts use
  // flattened call indices, including each element of a final value pack.
  [[nodiscard]] std::vector<CallableParameterContract>
  instantiatedCallableParameters(
      const std::vector<SemanticType> &concreteParameters) const;
};

// One semantically selected host export. This is the first point where a
// manifest spelling becomes an exact GTI declaration and signature. Rows are
// canonicalized by public symbol so later phases never repeat name lookup or
// ABI eligibility decisions.
struct SemanticEmbeddingExport {
  FunctionId function = 0;
  std::string qualifiedName;
  std::string symbol;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  SourceSpan requestSource;

  friend bool operator==(const SemanticEmbeddingExport &,
                         const SemanticEmbeddingExport &) = default;
};

struct SemanticEmbeddingPlan {
  std::uint32_t abiVersion = embeddingAbiVersionV1;
  std::vector<SemanticEmbeddingExport> exports;

  friend bool operator==(const SemanticEmbeddingPlan &,
                         const SemanticEmbeddingPlan &) = default;
};

struct LambdaCaptureInfo {
  Token capture;
  Token declaration;
  const Expr *initializer = nullptr;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits{};
  LambdaCaptureMode mode = LambdaCaptureMode::Copy;
  SymbolId sourceSymbol = 0;
  SymbolId bindingSymbol = 0;
  // It holds only text that nothing owns.
  bool ownerlessText = false;
};

// What the check of a lambda's body reads of the function that it is written
// in. A build that finds the same has nothing new to check, wherever the
// lambda now is. What the captures are is part of the lambda's own type.
struct WrittenLambda {
  // Of all that the parser and the macros made of it.
  std::string digest;
  // The names in it.
  std::set<std::string> names;
  // By capture, whether it holds only text that nothing owns.
  std::vector<bool> ownerless;
  // Where it is.
  std::string path;
  std::size_t start = 0, end = 0;
  int line = 0;
  // Where each token of it in that file is. Those of two lambdas with one
  // digest are the same, in order, with other space and comments around them.
  struct Token {
    std::size_t start = 0, size = 0;
    int line = 0;
    bool operator==(const Token &) const = default;
  };
  std::vector<Token> tokens;
  // The lines of the macro calls that made parts of it.
  std::vector<int> callLines;
  // It is written in another lambda.
  bool nested = false;
  bool operator==(const WrittenLambda &) const = default;
};
// Whether code in them that asks for its line finds the same, if the two have
// one digest.
[[nodiscard]] bool sameLines(const WrittenLambda &, const WrittenLambda &);
// What a build found in such a body. See application_functions.h.
struct CheckedLambda;

// Lexical identity independent of the order in which bodies are checked.
// Position is a byte offset in the identified source unit. A constexpr
// iteration adds its one-based copy number.
struct LambdaSite {
  enum Kind { Bracket, MacroBody, MacroArgument, Iteration };
  Kind kind;
  SourceUnitId unit;
  std::size_t position;
  std::size_t copy = 0;
};

struct LambdaInfo;
// Those of a lambda's captures, and then of its inferred parameters.
std::vector<SemanticType> openTypes(const LambdaInfo &);
// The arguments of the generic code that a lambda is written in, as those of
// one instance. Nothing if no code around it is generic.
struct LambdaSurroundings {
  std::vector<SemanticType> types;
  std::vector<CompileTimeValue> values;
  bool operator==(const LambdaSurroundings &) const = default;
};
std::optional<LambdaSurroundings> surroundings(const SemanticType &lambda);

struct LambdaInfo {
  LambdaId id = 0;
  std::vector<LambdaSite> sites;
  // Each additional parameter tuple owns distinct AST keys for its checked
  // body. Only the lexical declaration evaluates the capture list.
  std::shared_ptr<const ExpressionStmt> specialization;
  std::vector<bool> inferredParameters;
  std::optional<SemanticType> environmentType;
  const FunctionDecl *lexicalFunction = nullptr;
  // The constructor around it, whose initializers and body can both have one.
  const ConstructorDecl *lexicalConstructor = nullptr;
  // Where the names in it are looked up, for a closure outside of every
  // function and class: in the initializer of a global or in a default
  // argument. Absent where a type parameter is visible.
  struct Place {
    SourceUnitId sourceUnit = 0;
    std::vector<std::string> namespaceScope;
  };
  std::optional<Place> place;
  const Lambda *declaration = nullptr;
  // The lambda's type in the body that analyzed it. A model records one
  // LambdaInfo per written lambda, but a lambda written in generic code has
  // one type per instance: read the facts of a given lambda type through
  // SemanticVisitor's lambdaInfoFor, never from this record by ID.
  SemanticType type = SemanticType::Unknown;
  ClassId ownerClass = 0;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  std::vector<LambdaCaptureInfo> captures;
  SemanticTypeTraits traits{};
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  // A reference result borrows from exactly one read-only reference
  // parameter, inferred like a free function's summary; captures are never
  // result origins.
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  std::size_t returnBorrowParameter = 0;
  AccessMode returnBorrowAccess = AccessMode::ReadOnly;
  // RFC 0015 question 12: `returnType` is the call's std::task<T>, which
  // borrows the closure at the access `capability` needs (origin Receiver)
  // and each listed parameter at its own access; the body returns T.
  bool async = false;
  std::vector<std::size_t> returnBorrowParameters;
  // Exact concrete instance proven by ordinary body analysis to perform no
  // raw memory/address-arithmetic access. Unknown remains conservative.
  SemanticType rawAccessFreeType = SemanticType::Unknown;
  // A by-value text result that may hold text a copy or move capture
  // provided. Its owner has no name the compiler can track, so a call's
  // result may be used locally but never returned or stored (L-OWN-02).
  bool capturedTextResult = false;
  // For the call record of a lambda that only an instance checks, which has no
  // declaration or captures: how each capture is taken, and whether the written
  // form names a lifetime.
  std::vector<LambdaCaptureMode> captureModes;
  bool writesLifetimes = false;
  // Nothing if another build cannot tell that it has the same lambda.
  std::shared_ptr<const WrittenLambda> written;
  // The last build's check of the body, which stands for one by this build.
  std::shared_ptr<const CheckedLambda> kept;
  // What the check of this one asked for, without one. See BodyAsks.
  std::vector<BodyAsk> asks{};
  // Stand for the written captures of a lambda that is only declared from that
  // build's record, so that each still has a field of its own.
  std::shared_ptr<const std::vector<LambdaCapture>> declaredCaptures;
  // The captures that name the fields of its closure. Nothing if it has
  // neither.
  [[nodiscard]] std::span<const LambdaCapture> captureFields() const;
  // The functions that the body calls which may need the native thread
  // runtime, for the next build.
  std::vector<const FunctionDecl *> threadCallees;
  // Whether a lambda in the body, which was not checked again, needs it.
  bool keepsThreadLambda = false;
  bool rawAccessFree = false;
  bool capturedText = false;
};

// Project the checked instance type. Only the invocation capability comes
// from the lexical lambda record, never its captures or open parameter types.
[[nodiscard]] std::optional<SemanticType>
projectCallableSignature(const SemanticType &subject, const LambdaInfo *lambda);

struct LambdaCaptureLink {
  SymbolId source = 0;
  SymbolId binding = 0;
  LambdaCaptureMode mode = LambdaCaptureMode::Copy;
};

// A class field or payload-enum payload whose written type is
// `std::string_view<static>`: a static text field. Every write into it is
// proved ownerless, so it never holds a local owner's text and a value whose
// text is all in such fields holds no borrowed text (L-OWN-02).
[[nodiscard]] bool staticTextDeclaration(const TypeRef &written,
                                         const SemanticType &resolved);

struct ClassFieldTypeInfo {
  const VariableDecl *declaration = nullptr;
  SemanticType type = SemanticType::Unknown;
  // Written `std::string_view<static>` (staticTextDeclaration).
  bool staticText = false;
};

struct StoredReferenceInfo {
  const VariableDecl *field = nullptr;
  SemanticType type = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
};

struct ClassBaseTypeInfo {
  const BaseSpecifier *syntax = nullptr;
  SemanticType type = SemanticType::Unknown;
  bool interface = false;
};

struct CAbiRecordFieldLayout {
  const VariableDecl *declaration = nullptr;
  SemanticType type = SemanticType::Unknown;
  std::uint64_t offsetBytes = 0;
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;

  friend bool operator==(const CAbiRecordFieldLayout &,
                         const CAbiRecordFieldLayout &) = default;
};

struct CAbiRecordLayout {
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;
  std::vector<CAbiRecordFieldLayout> fields;

  friend bool operator==(const CAbiRecordLayout &,
                         const CAbiRecordLayout &) = default;
};

struct UnionFieldLayout {
  const VariableDecl *declaration = nullptr;
  SemanticType type = SemanticType::Unknown;
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;

  friend bool operator==(const UnionFieldLayout &,
                         const UnionFieldLayout &) = default;
};

struct UnionLayout {
  std::uint64_t sizeBytes = 0;
  std::uint32_t abiAlignmentBytes = 0;
  std::vector<UnionFieldLayout> fields;

  friend bool operator==(const UnionLayout &, const UnionLayout &) = default;
};

// Final member selection, published after inherited-member resolution. The
// target owner may be an instantiated base of the class being described.
struct ClassVirtualDispatch {
  FunctionId root = 0;
  FunctionId target = 0;
  SemanticType targetOwner = SemanticType::Unknown;

  friend bool operator==(const ClassVirtualDispatch &,
                         const ClassVirtualDispatch &) = default;
};

enum class CompileTimeSyntaxKind {
  None,
  Tokens,
  Expression,
  Span,
  Binding,
  DecodedString,
  Source,
  MacroPackage,
  MacroFile
};

// Classify already resolved capabilities. Selection alone does not permit
// a capability to be declared or used in the current execution profile.
[[nodiscard]] constexpr std::optional<ProceduralInputKind>
classifyProceduralInput(CompileTimeSyntaxKind parameter,
                        CompileTimeSyntaxKind result) {
  if (result != CompileTimeSyntaxKind::Expression)
    return std::nullopt;
  switch (parameter) {
  case CompileTimeSyntaxKind::Tokens:
    return ProceduralInputKind::Tokens;
  case CompileTimeSyntaxKind::Source:
    return ProceduralInputKind::Source;
  default:
    return std::nullopt;
  }
}

struct ClassTypeInfo {
  ClassId id = 0;
  SourceUnitId sourceUnit = 0;
  const ClassDecl *declaration = nullptr;
  std::string qualifiedName;
  std::vector<std::string> namespaceScope;
  // Lexical ownership, not an enclosing object or lifetime dependency.
  ClassId enclosingClass = 0;
  // Distinct definitions in one resolved generic class family share a source
  // template name, not object identity. Zero denotes the first definition.
  ClassId definitionFamilyPrimary = 0;
  // An exact specialization is a distinct semantic class identity whose
  // qualified source name and canonical argument key still name this primary.
  // Zero denotes an ordinary (possibly generic) class declaration.
  ClassId exactSpecializationPrimary = 0;
  std::vector<SemanticType> exactTypeArguments;
  std::vector<CompileTimeValue> exactValueArguments;
  std::vector<GenericParameterInfo> genericParameters;
  std::vector<SemanticType> genericArgumentPatterns;
  std::vector<ClassFieldTypeInfo> fields;
  std::vector<ClassFieldTypeInfo> staticFields;
  // Active source declaration order; instance analysis resolves each alias in
  // the exact owner scope before HIR publishes a concrete class catalog.
  std::vector<const TypeAliasDecl *> typeAliases;
  std::optional<StoredReferenceInfo> storedReference;
  bool lifecycleBoundBorrowCarrier = false;
  // Separate trusted lock authority from general dependency retention.
  bool mutexGuardBorrowCarrier = false;
  // `[[unsafe_drop_unobserved]]`: its source destructor reads no borrowed
  // value the object holds; it only destroys what it owns.
  bool unobservedDrop = false;
  ClassKind kind = ClassKind::Class;
  std::vector<ClassBaseTypeInfo> bases;
  std::vector<ClassVirtualDispatch> virtualDispatch;
  bool abstract = false;
  bool polymorphic = false;
  bool cAbiRecord = false;
  bool cOpaqueHandle = false;
  std::optional<CAbiRecordLayout> cAbiLayout;
  std::optional<UnionLayout> unionLayout;
  SemanticTypeTraits traits{};
  ConcurrencyCapabilityPolicy transferPolicy =
      ConcurrencyCapabilityPolicy::Structural;
  ConcurrencyCapabilityPolicy sharePolicy =
      ConcurrencyCapabilityPolicy::Structural;
  std::optional<CapabilityCondition> transferCondition;
  std::optional<CapabilityCondition> shareCondition;
  bool unsafeOwned = false;
  // `[[not_across_await]]`: no value of this class, or of a type that owns
  // one, may be live where an async function suspends.
  bool notAcrossAwait = false;
  bool unsafeDisjoint = false;
  bool compilerPrivate = false;
  // `[[reflect_private]]`: reflected access reaches private instance fields
  // from anywhere, so the representation must not hide them either.
  bool reflectPrivate = false;
  ComputedTypeProjectionKind computedTypeProjection =
      ComputedTypeProjectionKind::None;
  CompilerCapabilityTypeKind compilerCapability =
      CompilerCapabilityTypeKind::None;
  CompileTimeSyntaxKind syntaxKind = CompileTimeSyntaxKind::None;
  // A record containing a syntax capability is confined to the same request.
  bool containsSyntax = false;
};

struct EnumConstant {
  bool negative = false;
  std::uint64_t magnitude = 0;

  friend bool operator==(const EnumConstant &, const EnumConstant &) = default;
};

enum class SwitchCaseKind {
  Integer,
  Character,
  Enumerator,
};

struct SwitchCaseValue {
  SwitchCaseKind kind = SwitchCaseKind::Integer;
  SemanticType type = SemanticType::Unknown;
  EnumConstant value;
  EnumId enumOwner = 0;

  friend bool operator==(const SwitchCaseValue &,
                         const SwitchCaseValue &) = default;
};

struct EnumeratorInfo {
  const EnumeratorDecl *declaration = nullptr;
  EnumConstant value;
  bool explicitValue = false;
  std::size_t variantIndex = 0;
  std::vector<SemanticType> payloadTypes;
  // Stable source declaration identities, distinct across alternatives.
  // Borrow paths use these identities rather than inventing class fields.
  std::vector<SymbolId> payloadSymbols;
  // By payload: written `std::string_view<static>` (staticTextDeclaration).
  std::vector<bool> payloadStaticText;
};

struct EnumTypeInfo {
  EnumId id = 0;
  SourceUnitId sourceUnit = 0;
  const EnumDecl *declaration = nullptr;
  std::string qualifiedName;
  std::vector<std::string> namespaceScope;
  std::vector<GenericParameterInfo> genericParameters;
  SemanticType underlyingType = SemanticType::Int32;
  std::vector<EnumeratorInfo> enumerators;
  bool payload = false;
  bool compilerPrivate = false;
};

struct ResolvedEnumeratorInfo {
  EnumId owner = 0;
  SemanticType type = SemanticType::Unknown;
  const EnumeratorDecl *declaration = nullptr;
  EnumConstant value;
  std::size_t variantIndex = 0;
};

struct ResolvedPayloadConstructionInfo {
  EnumId owner = 0;
  SemanticType type = SemanticType::Unknown;
  const EnumeratorDecl *declaration = nullptr;
  std::size_t variantIndex = 0;
  std::vector<SemanticType> parameterTypes;
  // A dynamic text argument's owner published at its payload (L-OWN-02):
  // each mapping's result field is the payload's symbol. These describe the
  // call, as for a constructor's dependentTextPublication.
  std::vector<BorrowedFieldOrigin> borrowFields;
  bool dependentTextPublication = false;
};

// The pattern selects ownership/borrowing semantics before HIR. A stored
// reference designates an external object; extracting it must never move that
// object or reinterpret the reference as borrowing the carrier's own storage.
enum class PayloadExtractionKind {
  CopyValue,
  MoveValue,
  BorrowValue,
  CopyReference,
  TransferReference,
  ReborrowReference,
};

[[nodiscard]] constexpr bool
isStoredReferenceExtraction(PayloadExtractionKind kind) {
  return kind == PayloadExtractionKind::CopyReference ||
         kind == PayloadExtractionKind::TransferReference ||
         kind == PayloadExtractionKind::ReborrowReference;
}

[[nodiscard]] constexpr bool
isConsumingPayloadExtraction(PayloadExtractionKind kind) {
  return kind == PayloadExtractionKind::MoveValue ||
         kind == PayloadExtractionKind::TransferReference;
}

[[nodiscard]] constexpr bool
isReferencePayloadBinding(PayloadExtractionKind kind) {
  return kind == PayloadExtractionKind::BorrowValue ||
         isStoredReferenceExtraction(kind);
}

struct PayloadBindingInfo {
  const Token *name = nullptr;
  const Expr *source = nullptr;
  BindingInfo binding;
  std::size_t payloadIndex = 0;
  PayloadExtractionKind extractionKind = PayloadExtractionKind::CopyValue;
};

struct ResolvedPayloadPatternInfo {
  EnumId owner = 0;
  SemanticType type = SemanticType::Unknown;
  const EnumeratorDecl *declaration = nullptr;
  std::size_t variantIndex = 0;
  std::vector<PayloadBindingInfo> bindings;
  // The switch consumes its subject (a prvalue or an explicit std::move), so
  // by-value bindings take ownership of their fields by move.
  bool consuming = false;
};

struct TypeAliasInfo {
  TypeAliasId id = 0;
  SourceUnitId sourceUnit = 0;
  const TypeAliasDecl *declaration = nullptr;
  std::string qualifiedName;
  SemanticType type = SemanticType::Unknown;
  bool compilerPrivate = false;
};

enum class SpecialMemberStatus {
  Declared,
  Generated,
  Deleted,
};

enum class ConstructorKind {
  Ordinary,
  Copy,
  Move,
};

struct ConstructorInfo {
  FunctionCodegenAttributes codegenAttributes;
  ConstructorId id = 0;
  ClassId owner = 0;
  const ConstructorDecl *declaration = nullptr;
  ConstructorKind kind = ConstructorKind::Ordinary;
  AccessModifier access = AccessModifier::Public;
  std::vector<GenericParameterInfo> genericParameters;
  std::vector<AppliedConceptRequirement> requirements;
  std::vector<SemanticType> parameterTypes;
  std::size_t requiredParameterCount = 0;
  std::vector<std::size_t> defaultArgumentEffectOwners;
  std::optional<std::size_t> borrowParameter;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  // Distinct formal inputs retained by a composed read-only carrier. Includes
  // the primary borrowParameter when there is more than one input.
  std::vector<std::size_t> borrowParameters;
  // Complete, declaration-relative field/tag dependencies established by
  // checked initializer execution. Empty is a proof, not missing metadata.
  std::optional<FunctionBorrowDependencySummary> completeBorrow;
  // As FunctionInfo::declaredStores; input 0 is the object under
  // construction.
  std::vector<DeclaredStore> declaredStores;
  bool constexprConstructor = false;
  bool requiresUnsafe = false;
  // Declared `implicit`: a declaration may construct from its one argument.
  bool implicitConstruction = false;
  bool compilerPrivate = false;
  bool parameterPack = false;

  // Zero-based formal parameters whose referents the object may retain.
  [[nodiscard]] std::vector<std::size_t>
  declaredReferentParameters(std::size_t parameterCount) const;
};

struct DestructorInfo {
  FunctionCodegenAttributes codegenAttributes;
  ClassId owner = 0;
  const DestructorDecl *declaration = nullptr;
  AccessModifier access = AccessModifier::Public;
};

struct ClassLifecycleInfo {
  ClassId id = 0;
  const ClassDecl *declaration = nullptr;
  std::vector<ConstructorInfo> constructors;
  std::optional<ConstructorInfo> declaredCopyConstructor;
  std::optional<ConstructorInfo> declaredMoveConstructor;
  std::optional<DestructorInfo> declaredDestructor;
  SpecialMemberStatus defaultConstructor = SpecialMemberStatus::Deleted;
  // A state-bearing base and declaration defaults execute in one selected
  // constructor body. This also applies to fieldless derived owners: their
  // base may need a GTI construction schedule rather than native defaulting.
  bool generatedDefaultInitializers = false;
  SpecialMemberStatus copyConstructor = SpecialMemberStatus::Deleted;
  SpecialMemberStatus moveConstructor = SpecialMemberStatus::Deleted;
  SpecialMemberStatus copyAssignment = SpecialMemberStatus::Deleted;
  SpecialMemberStatus moveAssignment = SpecialMemberStatus::Deleted;
  SpecialMemberStatus destructor = SpecialMemberStatus::Generated;
  bool requiresActiveDropState = false;
  // The complete source destructor is inert when this direct pointer field
  // is null. Native storage can encode retirement in that field instead of a
  // separate byte; the logical cleanup obligation remains unchanged.
  std::optional<SymbolId> inactiveDropPointerField;
  SemanticTypeTraits traits{};
  bool polymorphic = false;
};

struct ResolvedConstructionInfo {
  ConstructorId constructor = 0;
  const ConstructorDecl *declaration = nullptr;
  SemanticType constructedType = SemanticType::Unknown;
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  std::vector<AppliedConceptRequirement> requirements;
  std::vector<SemanticType> parameterTypes;
  std::vector<std::size_t> ephemeralBorrowArguments;
  std::vector<const Expr *> defaultArguments;
  // Designated struct construction supplies every field in declaration order,
  // including declaration defaults. These are caller-side MIR inputs.
  std::vector<const Expr *> designatedArguments;
  // Parameter indices in evaluation order. Empty is the identity schedule.
  [[nodiscard]] std::vector<std::size_t>
  designatedEvaluationOrder(const DirectInitializer &initializer) const;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> borrowArguments;
  std::vector<BorrowedFieldOrigin> borrowFields;
  // Contextual construction keeps the source expression as its original
  // argument. Its synthetic result therefore needs distinct complete facts;
  // never overwrite the argument's expression type, place or dependencies.
  std::optional<SemanticBorrowDependencySet> contextualBorrowDependencies;
  // The borrow facts above publish this call's dynamic text arguments into
  // direct text fields. They describe the call, not the constructor, which
  // stores ownerless text at its other call sites.
  bool dependentTextPublication = false;
  bool generatedDefault = false;
  ConstructorKind kind = ConstructorKind::Ordinary;
  // Exact same-type fresh-result initialization names the existing result
  // object. It selects no copy/move constructor and creates no second lifetime.
  bool directInitialization = false;
};

enum class ConstructorInitializerTargetKind {
  Field,
  Base,
};

struct ResolvedConstructorInitializerInfo {
  ConstructorInitializerTargetKind kind =
      ConstructorInitializerTargetKind::Field;
  SemanticType targetType = SemanticType::Unknown;
  SymbolId field = 0;
  ConstructorId constructor = 0;
  const ConstructorDecl *declaration = nullptr;
  std::vector<SemanticType> parameterTypes;
  std::vector<const Expr *> defaultArguments;
  bool storesReference = false;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  bool generatedDefault = false;
  std::optional<std::size_t> ownedParameter;
  // A base initializer whose base stores references: the selected base
  // constructor's own dependency summary, as for an ordinary construction.
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  std::vector<std::size_t> borrowArguments;
};

struct ResolvedClassArguments {
  std::vector<SemanticType> types;
  std::vector<CompileTimeValue> values;
  bool valid = true;
};

enum class CallDispatch {
  Static,
  Virtual,
};

enum class CallReceiverMode {
  None,
  Value,
  ReadOnlyPlace,
  MutablePlace,
  FreshTemporaryRead,
  FreshTemporaryMutable,
  Consuming,
};

struct ResolvedCallInfo {
  FunctionId function = 0;
  const FunctionDecl *declaration = nullptr;
  // A guaranteed structural requirement supplies this open-body signature,
  // not an executable target. Concrete instance analysis must replace it;
  // HIR rejects any call that still carries this marker.
  bool provisionalRequirement = false;
  // A native indirect target is a value with this exact C signature, never
  // a selected GTI function or a callback-adapter declaration.
  std::optional<SemanticType> nativeCalleeType;
  std::optional<CallableBoundary> callableBoundary;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  std::vector<const Expr *> defaultArguments;
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  std::vector<AppliedConceptRequirement> requirements;
  IntrinsicKind intrinsic = IntrinsicKind::None;
  bool neverReturns = false;
  bool noNormalBorrowResult = false;
  bool tracksCaller = false;
  SynchronizationOperation synchronization;
  std::optional<ResolvedThreadTaskEntry> threadTaskEntry;
  // Exact stateless target selected before GTI signature erasure. The
  // signature and concrete target type are retained in typeArguments.
  FunctionId functionPointerFunction = 0;
  LambdaId functionPointerLambda = 0;
  bool restoresReferenceResult = false;
  std::vector<RestoredBorrowField> restoredBorrowFields;
  std::vector<ResolvedScopedThreadTask> scopedThreadTasks;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> borrowArguments;
  std::vector<BorrowedFieldOrigin> borrowFields;
  // The callee returns a dynamic argument in a text field of its fresh result
  // (its publishedTextFields), so the result carries that argument's owner
  // there (L-OWN-02). Its borrow facts describe this call only.
  bool dependentTextPublication = false;
  // The callee's dependentTextReturn: the result views the borrowed
  // argument's text at the borrowFields path.
  bool dependentTextReturn = false;
  // The callee's body was still being analyzed (recursion), so its relays
  // were not final: every text argument of this call must be ownerless.
  bool provisionalTextRelays = false;
  std::optional<BorrowOriginPlace> borrowPlace;
  // The callee's returnedTextReference.
  std::optional<OwnerlessTextField> returnedTextReference;
  CallDispatch dispatch = CallDispatch::Static;
  SemanticType dispatchOwner = SemanticType::Unknown;
  CallReceiverMode receiverMode = CallReceiverMode::None;
  // An immediate invocation keeps the owned field in consuming this.
  bool retainedReceiverProjection = false;
  // Exact owning accessor receiver whose availability is consumed, while its
  // returned pointee is invoked in place. Null for ordinary field forwarding.
  const Expr *retainedReceiverOwner = nullptr;
  // Exact read-only reference parameters that borrow one fresh value only for
  // this invocation. The full expression retains ownership of each value.
  std::vector<std::size_t> ephemeralBorrowArguments;
  std::vector<CallableArgumentBoundary> callableArguments;
  // Trusted builtin-member forwarding normalizes the written receiver into
  // the first ordinary source-function argument. The AST still owns it; all
  // consumers must use resolvedCallArgument/count rather than written indices.
  const ExprPtr *argumentReceiver = nullptr;
  std::vector<std::pair<std::size_t, ResolvedConstructionInfo>>
      checkedArguments;
};

[[nodiscard]] inline bool
validResolvedCallArguments(const Call &call, const ResolvedCallInfo *resolved) {
  if (resolved == nullptr || resolved->argumentReceiver == nullptr)
    return true;
  // An async lambda's loan view passes the closure first.
  if (resolved->argumentReceiver == &call.callee())
    return resolved->function == 0 &&
           resolved->intrinsic == IntrinsicKind::None;
  const auto *member = exprAs<Get>(call.callee().get());
  return member != nullptr && resolved->argumentReceiver == &member->object() &&
         resolved->function != 0 && resolved->declaration != nullptr &&
         resolved->intrinsic == IntrinsicKind::None &&
         resolved->dispatch == CallDispatch::Static &&
         resolved->receiverMode == CallReceiverMode::None;
}

[[nodiscard]] inline std::size_t
resolvedCallArgumentCount(const Call &call, const ResolvedCallInfo *resolved) {
  return validResolvedCallArguments(call, resolved)
             ? call.arguments().size() + (resolved != nullptr &&
                                          resolved->argumentReceiver != nullptr)
             : 0;
}

[[nodiscard]] inline const ExprPtr *
resolvedCallArgument(const Call &call, const ResolvedCallInfo *resolved,
                     std::size_t index) {
  if (!validResolvedCallArguments(call, resolved))
    return nullptr;
  if (resolved != nullptr && resolved->argumentReceiver != nullptr) {
    if (index == 0)
      return resolved->argumentReceiver;
    --index;
  }
  return index < call.arguments().size() ? &call.arguments()[index] : nullptr;
}

// Non-owning argument view shared by effects/provenance queries. Neither
// normalization nor a query copies/reanalyzes a source expression.
class ResolvedCallArguments {
public:
  ResolvedCallArguments() = default;
  ResolvedCallArguments(std::span<const ExprPtr> arguments)
      : written_(arguments) {}
  ResolvedCallArguments(const ExprList &arguments) : written_(arguments) {}
  explicit ResolvedCallArguments(std::vector<const ExprPtr *> ordered)
      : ordered_(std::move(ordered)) {}
  ResolvedCallArguments(const Call &call, const ResolvedCallInfo *resolved)
      : call_(&call), resolved_(resolved) {}
  [[nodiscard]] std::size_t size() const {
    return call_              ? resolvedCallArgumentCount(*call_, resolved_)
           : ordered_.empty() ? written_.size()
                              : ordered_.size();
  }
  [[nodiscard]] const ExprPtr &operator[](std::size_t index) const {
    return call_              ? *resolvedCallArgument(*call_, resolved_, index)
           : ordered_.empty() ? written_[index]
                              : *ordered_[index];
  }

  [[nodiscard]] const ExprPtr *argument(std::size_t index) const {
    return index < size() ? &(*this)[index] : nullptr;
  }

private:
  const Call *call_ = nullptr;
  const ResolvedCallInfo *resolved_ = nullptr;
  std::span<const ExprPtr> written_;
  std::vector<const ExprPtr *> ordered_;
};

// A lexical unsafe raw dereference returned under an explicit declaration
// contract. The owner is a resolved checked input, never inferred from the
// pointer's representation. HIR lowers this to the shared raw-borrow operation.
struct RawReferenceAssertionInfo {
  PlaceKey owner;
  SemanticType ownerReference = SemanticType::Unknown;
};

// Prefix `?` through the standard `std::tryable` protocol concept. The
// operand is evaluated once and
// transported like a by-value argument; `test`, `output` and `residual` are
// ordinary calls of the selected conformance block's has_value, take_value
// and take_residual functions. The residual initializes the enclosing
// callable's return type through `returnConstruction` or `returnConversion`,
// or is that type itself.
struct ResolvedTryablePropagationInfo {
  SemanticType operandType = SemanticType::Unknown;
  SemanticType resultType = SemanticType::Unknown;
  SemanticType residualType = SemanticType::Unknown;
  SemanticType returnType = SemanticType::Unknown;
  // A temporary or `std::move(place)` operand is consumed; a named place is
  // borrowed by the test and copied into the consuming call.
  bool consumesOperand = false;
  ResolvedCallInfo test;
  ResolvedCallInfo output;
  ResolvedCallInfo residual;
  std::optional<ResolvedConstructionInfo> returnConstruction;
  std::optional<ResolvedCallInfo> returnConversion;
  // An async function's residual exit first cancels and waits for every task
  // a local binding or by-value parameter in scope definitely owns (RFC 0015
  // Q4): every `cancel` in this order, then every await. The order is reverse
  // declaration order. Each entry names the binding by its symbol and the
  // selected std::awaitable block's await_cancel, await_suspend and
  // await_resume.
  struct ExitWait {
    SymbolId binding = 0;
    SemanticType taskType = SemanticType::Unknown;
    ResolvedCallInfo cancel;
    ResolvedCallInfo suspend;
    ResolvedCallInfo resume;
  };
  std::vector<ExitWait> exitWaits;
  // The `?` itself, where an exit wait suspends.
  CallerLocationOrigin location;
};

// Prefix `await` through the prelude's `std::awaitable` protocol (draft RFC
// 0015). The operand is evaluated once and owned by the await: a temporary is
// consumed in place, and a named local is moved (`movesLocal`), unlike `?`,
// which copies a named operand. `suspend` borrows the operand with the current
// frame's waker and reports whether the frame must suspend; `resume` consumes
// the operand and produces the result. Both are ordinary calls of the
// selected conformance block's functions.
struct ResolvedAwaitInfo {
  SemanticType operandType = SemanticType::Unknown;
  SemanticType resultType = SemanticType::Unknown;
  bool movesLocal = false;
  ResolvedCallInfo suspend;
  ResolvedCallInfo resume;
  // The `await` itself, or the outermost macro call that wrote it.
  CallerLocationOrigin location;
};

// A concept with a body, as an associated type projection of it prints:
// `Concept<Arguments>::name`.
struct ProtocolConceptSpelling {
  std::string qualifiedName;
  std::vector<std::string> associatedTypes;
  std::size_t parameterCount = 0;
};

// Contextual collection braces select ordinary static GTI functions. The
// compiler owns sequencing/transfer; the selected library owns storage policy.
struct ResolvedCollectionInfo {
  SemanticType type = SemanticType::Unknown;
  SemanticType elementType = SemanticType::Unknown;
  FunctionId initialize = 0;
  FunctionId insert = 0;
};

struct NativeFunctionConversionInfo {
  FunctionId function = 0;
  const FunctionDecl *declaration = nullptr;
  SemanticType type = SemanticType::Unknown;
  CThreadCallbackKind cThreadCallback = CThreadCallbackKind::None;
};

// One context-selected, namespace-scope GTI function item. The semantic type
// carries the same declaration identity and exact signature; this record keeps
// the source expression tied to the selected declaration for HIR and tooling.
struct FunctionItemSelectionInfo {
  FunctionId function = 0;
  const FunctionDecl *declaration = nullptr;
  SemanticType type = SemanticType::Unknown;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
};

// A deliberately bounded comma-pack fold. The frontend retains the one
// declaration selected by the symbolic pattern and, for concrete generic
// instances, every exact element specialization in source-pack order.
// Backends must not reopen overload resolution for these calls.
struct ResolvedPackFoldElement {
  SemanticType elementType = SemanticType::Unknown;
  ResolvedCallInfo call;
};

struct ResolvedPackFoldInfo {
  const Call *pattern = nullptr;
  FunctionId function = 0;
  const FunctionDecl *declaration = nullptr;
  SymbolId packSymbol = 0;
  GenericParameterId packParameter = 0;
  std::size_t packArgument = 0;
  std::vector<SemanticType> fixedArgumentTypes;
  std::vector<ResolvedPackFoldElement> elements;
};

struct ResolvedLambdaCallInfo {
  // The exact type called. Its ID alone names every instance of the lambda.
  SemanticType type = SemanticType::Unknown;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  std::optional<CallableBoundary> boundary;
  // The lambda's result-origin contract, so the call result borrows the
  // argument it names exactly like a function call result.
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  // An async lambda's call: origin Receiver with these parameter suppliers.
  std::vector<std::size_t> borrowArguments;
  // The same call as the loan analysis reads it: a call of a function whose
  // first argument is the closure, by reference at the call's access.
  std::shared_ptr<const ResolvedCallInfo> taskCall;
  bool capturedTextResult = false;
};

struct DeferredCallableCallInfo {
  GenericParameterId genericParameter = 0;
  SemanticType returnType = SemanticType::Void;
  std::vector<SemanticType> parameterTypes;
  AccessMode access = AccessMode::ReadOnly;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  std::optional<CallableBoundary> boundary = CallableBoundary::Confined;
  // A field or local receiver is checked again against its concrete type.
  // It is not a confined parameter or an ownership-transfer boundary.
  SymbolId receiverBinding = 0;
  // A checked owned-storage projection is re-proved during instantiation.
  bool ownedReceiverProjection = false;
  bool inferResultFromInstantiation = false;
  // The argument a reference result proved by a requirement borrows.
  std::optional<std::size_t> borrowArgument;
};

// A checked tree of string literals and trusted text additions. Keep only
// size and factory identity per node, not a quadratic set of copied prefixes.
struct LiteralTextConcatenation {
  FunctionId factory = 0;
  std::size_t size = 0;
};

struct ResolvedOperatorInfo {
  // A trusted primitive adapter passes both binary operands as ordinary
  // arguments to a source function, with no implicit class receiver.
  bool operandArguments = false;
  std::optional<LiteralTextConcatenation> literalText;
  FunctionId function = 0;
  const FunctionDecl *declaration = nullptr;
  CallDispatch dispatch = CallDispatch::Static;
  SemanticType dispatchOwner = SemanticType::Unknown;
  OverloadedOperator kind = OverloadedOperator::Dereference;
  ReceiverMutability receiverMutability = ReceiverMutability::ReadOnly;
  CallReceiverMode receiverMode = CallReceiverMode::None;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  // The exact instance of a generic operand-argument adapter.
  std::vector<SemanticType> typeArguments;
  std::vector<std::size_t> ephemeralBorrowArguments;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> borrowArguments;
  std::vector<BorrowedFieldOrigin> borrowFields;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  std::optional<CallableBoundary> boundary;
  // Exact semantic receiver facts used by overload resolution. Synthetic
  // assignment receivers have no standalone AST occurrence, so downstream
  // lowering must not reconstruct these facts from a declaration symbol.
  ExpressionInfo receiverInfo;
  // The receiver text field or payload that the operator's returned
  // reference designates for this receiver's class (L-OWN-02).
  std::optional<OwnerlessTextField> returnedTextReference;
};

// The receiver of the conversion operator an explicit conversion selected:
// the value of `int(source)`, or the sole argument of `Target(source)`. A
// conversion operator has no parameters.
[[nodiscard]] inline const ExprPtr *
explicitConversionReceiver(const Expr &expression,
                           const ResolvedOperatorInfo &resolved) {
  if (resolved.kind != OverloadedOperator::Conversion &&
      resolved.kind != OverloadedOperator::ContextualBool) {
    return nullptr;
  }
  if (const auto *conversion = exprAs<Conversion>(&expression)) {
    return &conversion->value();
  }
  if (const auto *call = exprAs<Call>(&expression);
      call != nullptr && call->arguments().size() == 1) {
    return &call->arguments().front();
  }
  return nullptr;
}

enum class SemanticBindingKind {
  None,
  GlobalVariable,
  LocalVariable,
  Parameter,
  Field,
  StaticField,
  LambdaCapture,
};

enum class SemanticCompletionKind {
  Unqualified,
  Namespace,
  Enum,
  Member,
};

enum class SemanticCompletionCandidateKind {
  Namespace,
  TypeAlias,
  Class,
  Struct,
  Enum,
  Enumerator,
  Function,
  Method,
  Field,
  GlobalVariable,
  LocalVariable,
  Parameter,
  TypeParameter,
  ValueParameter,
  LifetimeParameter,
};

struct SemanticCompletionCandidateRecord {
  SemanticCompletionCandidateKind kind =
      SemanticCompletionCandidateKind::LocalVariable;
  std::string name;
  std::string qualifiedName;
  std::string detail;
  SemanticType type = SemanticType::Unknown;
  bool mutableBinding = false;
  std::size_t scopeDistance = 0;
  FunctionId function = 0;
  ClassId classType = 0;
  EnumId enumType = 0;
  const TypeAliasDecl *typeAlias = nullptr;
  std::vector<SemanticType> parameterTypes;
  std::vector<AppliedConceptRequirement> requirements;
  bool substitutedCallable = false;
  bool staticMember = false;
  bool threadLocal = false;
  SymbolId symbol = 0;
  bool compilerPrivate = false;
};

struct SemanticCompletionContext {
  SemanticCompletionKind kind = SemanticCompletionKind::Unqualified;
  SourceUnitId sourceUnit = 0;
  SourceSpan replacementRange;
  std::string prefix;
  std::vector<SemanticCompletionCandidateRecord> candidates;
};

enum class SemanticOccurrenceKind {
  Expression,
  Binding,
  Symbol,
  InferredType,
  Function,
  ClassType,
  EnumType,
  TypeAlias,
  Constructor,
  Destructor,
  SelectedCall,
  SelectedConstruction,
};

enum class SymbolKind {
  Namespace,
  NamespaceAlias,
  Concept,
  TypeAlias,
  Class,
  Struct,
  Enum,
  Enumerator,
  Constructor,
  Destructor,
  Function,
  Method,
  Operator,
  Field,
  GlobalVariable,
  LocalVariable,
  Parameter,
  TypeParameter,
  ValueParameter,
  LambdaCapture,
  // A source-only name inside an unevaluated member requirement. It never
  // denotes runtime storage and may have a concept-dependent type.
  RequirementParameter,
  Macro,
  // A `lifetime` binder. Lifetimes are erased before semantic types, so the
  // symbol is syntax-derived navigation identity only.
  LifetimeParameter,
};

enum class OccurrenceRole : std::uint32_t {
  None = 0,
  Declaration = 1U << 0U,
  Definition = 1U << 1U,
  Reference = 1U << 2U,
  Read = 1U << 3U,
  Write = 1U << 4U,
  Call = 1U << 5U,
  TypeUse = 1U << 6U,
};

[[nodiscard]] constexpr OccurrenceRole operator|(OccurrenceRole left,
                                                 OccurrenceRole right) {
  return static_cast<OccurrenceRole>(static_cast<std::uint32_t>(left) |
                                     static_cast<std::uint32_t>(right));
}

constexpr OccurrenceRole &operator|=(OccurrenceRole &left,
                                     OccurrenceRole right) {
  left = left | right;
  return left;
}

[[nodiscard]] constexpr bool hasRole(OccurrenceRole roles,
                                     OccurrenceRole role) {
  return (static_cast<std::uint32_t>(roles) &
          static_cast<std::uint32_t>(role)) != 0;
}

struct SymbolRecord {
  SymbolId id = 0;
  SymbolKind kind = SymbolKind::LocalVariable;
  std::string name;
  std::string qualifiedName;
  SourceUnitId sourceUnit = 0;
  // The expansion id of the declaring token (Token::expansion).
  std::uint32_t expansion = 0;
  SourceSpan nameSpan;
  SourceSpan declarationSpan;
  std::optional<SourceSpan> definitionSpan;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits{};
  AccessModifier access = AccessModifier::Public;
  bool mutableBinding = false;
  bool defaultLibrary = false;
  bool staticMember = false;
  bool threadLocal = false;
  bool internalLinkage = false;
  bool generated = false;
  bool compilerPrivate = false;
  // The generic declaration intentionally has no single concrete type. Each
  // analyzed HIR instance owns the exact inferred type for this local.
  bool instanceDependentType = false;
  std::optional<std::string> documentationMarkdown;
};

// Byte-exact source geometry of one call's argument list, recorded by the
// semantic analyzer from parser tokens so editor signature help never has to
// re-parse punctuation: the delimiters are the '(' and ')' offsets and each
// separator is one argument-separating ',' offset.
struct SemanticCallGeometry {
  std::size_t leftDelimiter = 0;
  std::size_t rightDelimiter = 0;
  std::vector<std::size_t> argumentSeparators;
};

struct SemanticOccurrence {
  SourceUnitId sourceUnit = 0;
  SourceSpan span;
  SemanticOccurrenceKind kind = SemanticOccurrenceKind::Expression;
  SymbolId symbol = 0;
  OccurrenceRole roles = OccurrenceRole::None;
  std::string name;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits{};
  AccessMode access = AccessMode::ReadOnly;
  bool mutableBinding = false;
  SemanticBindingKind bindingKind = SemanticBindingKind::None;
  const FunctionDecl *function = nullptr;
  const ClassDecl *classType = nullptr;
  const EnumDecl *enumType = nullptr;
  const TypeAliasDecl *typeAlias = nullptr;
  const ConceptDecl *conceptDeclaration = nullptr;
  const ConstructorDecl *constructor = nullptr;
  const DestructorDecl *destructor = nullptr;
  OptionalPayload<ResolvedCallInfo> selectedCall;
  OptionalPayload<ResolvedConstructionInfo> selectedConstruction;
  std::optional<SemanticCallGeometry> callGeometry;
  bool staticMember = false;
  bool threadLocal = false;
};

class SemanticDatabase {
public:
  [[nodiscard]] const std::vector<SymbolRecord> &symbols() const;

  // Identity ceiling, including the reserved prefix of an instance delta.
  [[nodiscard]] SymbolId symbolIdentityCeiling() const;

  // An instance delta's own identities are (instanceIdentityFloor(),
  // symbolIdentityCeiling()]; every lower identity belongs to its base.
  [[nodiscard]] SymbolId instanceIdentityFloor() const {
    return baseSymbolCount;
  }

  [[nodiscard]] const SymbolRecord *findSymbol(SymbolId id) const;
  // True when this database assigns `id` to nothing of its own: the identity
  // is above its ceiling or reserved by reserveIdentities for an instance
  // delta.
  [[nodiscard]] bool identityUnassigned(SymbolId id) const;

  [[nodiscard]] std::vector<const SemanticOccurrence *>
  occurrencesForSymbol(SymbolId id) const;

  [[nodiscard]] const std::vector<SemanticOccurrence> &
  occurrences(SourceUnitId sourceUnit) const;

  [[nodiscard]] const SemanticOccurrence *
  findOccurrence(SourceUnitId sourceUnit, std::size_t byteOffset) const;

  [[nodiscard]] const SymbolRecord *findSymbolAt(SourceUnitId sourceUnit,
                                                 std::size_t byteOffset) const;

private:
  friend class SemanticModel;

  struct DeclarationKey {
    SourceUnitId sourceUnit = 0;
    std::size_t start = 0;
    std::size_t end = 0;
    std::string generatedName;
    std::uint32_t expansion = 0;

    friend bool operator==(const DeclarationKey &,
                           const DeclarationKey &) = default;
  };

  struct DeclarationKeyHash {
    std::size_t operator()(const DeclarationKey &key) const {
      std::size_t result = std::hash<std::size_t>{}(key.sourceUnit);
      result ^= std::hash<std::size_t>{}(key.start) + 0x9e3779b9U +
                (result << 6U) + (result >> 2U);
      result ^= std::hash<std::size_t>{}(key.end) + 0x9e3779b9U +
                (result << 6U) + (result >> 2U);
      result ^= std::hash<std::string>{}(key.generatedName) + 0x9e3779b9U +
                (result << 6U) + (result >> 2U);
      result ^= std::hash<std::uint32_t>{}(key.expansion) + 0x9e3779b9U +
                (result << 6U) + (result >> 2U);
      return result;
    }
  };

  static int priority(SemanticOccurrenceKind kind);

  void clear();

  // Turns this database into an instance-analysis delta over baseDatabase:
  // lookups fall back to the base, and new symbol identities continue after
  // the base's so instance records never collide with base SymbolIds.
  void beginInstanceDelta(const SemanticDatabase &baseDatabase,
                          SymbolId reservedIdentityCeiling);

  void rebase(const SemanticDatabase *baseDatabase);

  void reserveIdentities(SymbolId ceiling);

  SymbolId recordSymbol(SymbolRecord symbol);

  void setSymbolDocumentation(SymbolId symbol,
                              std::string documentationMarkdown);

  [[nodiscard]] SymbolId
  symbolForDeclaration(SourceUnitId sourceUnit, const SourceSpan &span,
                       std::string_view generatedName = {},
                       std::uint32_t expansion = 0) const;

  void record(SemanticOccurrence occurrence);

  void setToolingOccurrencesEnabled(bool enabled);

  void finalize();
  void finalize(const std::unordered_set<SourceUnitId> &units);
  static void finalizeUnit(std::vector<SemanticOccurrence> &unitOccurrences);

  std::vector<SymbolRecord> symbolRecords;
  std::unordered_map<DeclarationKey, SymbolId, DeclarationKeyHash>
      symbolsByDeclaration;
  // Snapshot readers share each unit until a writer needs to change it.
  using Occurrences = std::vector<SemanticOccurrence>;
  using UnitOccurrences = std::shared_ptr<Occurrences>;
  static Occurrences &editable(UnitOccurrences &records);
  std::unordered_map<SourceUnitId, UnitOccurrences> occurrencesByUnit;
  // Instance-delta base; see beginInstanceDelta.
  const SemanticDatabase *base = nullptr;
  SymbolId baseSymbolCount = 0;
  // Instance reuse journal (see SemanticModel::beginInstanceReuseJournal):
  // every base identity this delta resolved or read while it was analysed,
  // and, once frozen, the declaration each one denoted in that base.
  [[nodiscard]] SymbolId noteBaseSymbol(SymbolId id) const;
  [[nodiscard]] bool freezeBaseSymbolReads();
  [[nodiscard]] bool
  baseSymbolReadsMatch(const SemanticDatabase &candidate) const;
  mutable std::optional<std::unordered_set<SymbolId>> baseSymbolReads;
  std::vector<std::pair<SymbolId, DeclarationKey>> frozenBaseSymbols;
  // Occurrence recording is editor-tooling work; see
  // SemanticModel::setToolingOccurrencesEnabled.
  bool toolingOccurrences = true;
};

[[nodiscard]] ExpressionInfo
makeExpressionInfo(SemanticType type,
                   ValueCategory category = ValueCategory::Value,
                   AccessMode access = AccessMode::ReadOnly);

[[nodiscard]] BindingInfo
makeBindingInfo(SemanticType type, AccessMode access = AccessMode::ReadOnly);

using TypeSubstitution = std::unordered_map<GenericParameterId, SemanticType>;
using ValueSubstitution =
    std::unordered_map<GenericParameterId, CompileTimeValue>;

struct GenericSubstitution {
  TypeSubstitution types;
  ValueSubstitution values;
};

// One element of an expanded `constexpr for`: the element type the binding
// was initialized with and the analysed copy of `{ binding; body }`.
struct ConstexprForIteration {
  SemanticType element;
  StmtPtr block;
};

struct ConstexprForExpansion {
  std::vector<ConstexprForIteration> iterations;
};

// One `[[ns::name(args)]]` application on a field or class-like declaration,
// evaluated to the constant object its arguments denote. The compiler gives
// it no meaning; libraries read it through <std/meta>.
struct ResolvedDeclarationAttribute {
  ClassId type = 0;
  SemanticType exactType = SemanticType::Unknown;
  ConstantValue value;
  SourceSpan span;
  const DeclarationAttribute *syntax = nullptr;
};

using SemanticDiagnostic = Diagnostic;

struct SemanticSourceUnitSeal {
  SourceUnitId id = 0;
  std::string path;
  std::size_t declarationStart = 0;
  std::size_t declarationCount = 0;
  std::optional<std::string> standardLibraryName;
  std::optional<std::string> packageIdentity;
  std::optional<std::string> packageRelativePath;
  SourceUnitRole role = SourceUnitRole::Application;
  bool entry = false;
  bool prelude = false;
  bool compiledScalarInterface = false;
  // Sorted function-name byte offsets in the admitted, generated facade.
  CompiledDeclarationFacts compiledDeclarations;

  std::string moduleName;
  friend bool operator==(const SemanticSourceUnitSeal &,
                         const SemanticSourceUnitSeal &) = default;
};

struct SemanticSourceDependencySeal {
  SourceUnitId source = 0;
  SourceUnitId target = 0;
  SourceDependencyKind kind = SourceDependencyKind::Import;
  std::string directiveSource;
  std::size_t directiveStart = 0;
  std::size_t directiveEnd = 0;
  int directiveLine = 0;
  std::string includeSpelling;
  std::size_t includeOccurrence = 0;

  friend bool operator==(const SemanticSourceDependencySeal &,
                         const SemanticSourceDependencySeal &) = default;
};

struct SemanticSourceGraphSeal {
  SourceUnitId entry = 0;
  std::vector<SourceUnitId> preludeRoots;
  std::vector<SemanticSourceUnitSeal> units;
  std::vector<SemanticSourceDependencySeal> dependencies;

  friend bool operator==(const SemanticSourceGraphSeal &,
                         const SemanticSourceGraphSeal &) = default;
};

struct SemanticAnalysisSeal {
  std::uint64_t programSnapshot = 0;
  TargetInfo target;
  std::vector<const Stmt *> activeStatements;
  SemanticSourceGraphSeal sourceGraph;
  std::shared_ptr<const LambdaNames> lambdaNames;

  [[nodiscard]] bool matchesTarget(const TargetInfo &candidate) const {
    return target.os == candidate.os && target.vendor == candidate.vendor &&
           target.arch == candidate.arch &&
           target.dataLayout == candidate.dataLayout &&
           target.executionProfile == candidate.executionProfile &&
           target.runtimeCapabilities == candidate.runtimeCapabilities;
  }

  [[nodiscard]] bool matchesProgram(const Program &program,
                                    const TargetInfo &candidate) const;

  friend bool operator==(const SemanticAnalysisSeal &left,
                         const SemanticAnalysisSeal &right) {
    return left.matchesTarget(right.target) &&
           left.programSnapshot == right.programSnapshot &&
           left.activeStatements == right.activeStatements &&
           left.sourceGraph == right.sourceGraph;
  }
};

[[nodiscard]] SemanticAnalysisSeal
makeSemanticAnalysisSeal(const Program &program, const TargetInfo &target,
                         const SourceGraph *sourceGraph = nullptr);

// A call-local terminal fact is distinct from declaration noreturn. Only the
// semantic query that excludes every normal result supplier can issue this
// exact source/selection proof; MIR independently reconstructs the exclusion.
class SemanticNoNormalBorrowResultProof {
public:
  [[nodiscard]] const Call *source() const { return source_; }
  [[nodiscard]] const ResolvedCallInfo &call() const { return call_; }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }

private:
  friend class SemanticModel;
  SemanticNoNormalBorrowResultProof(const Call &source, ResolvedCallInfo call,
                                    std::uint64_t snapshot)
      : source_(&source), call_(std::move(call)), snapshot_(snapshot) {}
  const Call *source_;
  ResolvedCallInfo call_;
  std::uint64_t snapshot_;
};

// Intrinsic execution does not create an ordinary function instance, but its
// selected declaration still owns source contracts. This immutable, AST-free
// witness survives MIR lowering; backends cannot manufacture an annotation.
class FunctionControlContract {
public:
  [[nodiscard]] FunctionId declaration() const { return declaration_; }
  [[nodiscard]] IntrinsicKind intrinsic() const { return intrinsic_; }
  [[nodiscard]] bool neverReturns() const { return neverReturns_; }
  [[nodiscard]] bool tracksCaller() const { return tracksCaller_; }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }
  friend bool operator==(const FunctionControlContract &,
                         const FunctionControlContract &) = default;

private:
  friend class SemanticModel;
  FunctionControlContract(const FunctionInfo &function, std::uint64_t snapshot)
      : declaration_(function.id), intrinsic_(function.intrinsic),
        neverReturns_(function.neverReturns),
        tracksCaller_(function.tracksCaller), snapshot_(snapshot) {}
  FunctionId declaration_;
  IntrinsicKind intrinsic_;
  bool neverReturns_;
  bool tracksCaller_;
  std::uint64_t snapshot_;
};

class SemanticIntrinsicCallContractProof {
public:
  [[nodiscard]] const Call *source() const { return source_; }
  [[nodiscard]] const FunctionControlContract &contract() const {
    return contract_;
  }

private:
  friend class SemanticModel;
  SemanticIntrinsicCallContractProof(const Call &source,
                                     FunctionControlContract contract)
      : source_(&source), contract_(std::move(contract)) {}
  const Call *source_;
  FunctionControlContract contract_;
};

// Caller provenance belongs to the analyzed source occurrence, including one
// first analyzed in a concrete generic body. HIR cannot invent a new origin.
class SemanticCallerLocationProof {
public:
  [[nodiscard]] const Expr *source() const { return source_; }
  [[nodiscard]] const CallerLocationOrigin &origin() const { return origin_; }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }

private:
  friend class SemanticModel;
  SemanticCallerLocationProof(const Expr &source, CallerLocationOrigin origin,
                              std::uint64_t snapshot)
      : source_(&source), origin_(origin), snapshot_(snapshot) {}
  const Expr *source_;
  CallerLocationOrigin origin_;
  std::uint64_t snapshot_;
};

// The text relays a function publishes are part of its callable contract.
// HIR carries the exact concrete semantic signature and set.
class SemanticOwnerlessTextContractProof {
public:
  [[nodiscard]] const FunctionDecl *source() const { return source_; }
  [[nodiscard]] FunctionId function() const { return function_; }
  [[nodiscard]] const std::vector<SemanticType> &parameters() const {
    return parameters_;
  }
  [[nodiscard]] const std::vector<PublishedTextField> &published() const {
    return published_;
  }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }

private:
  friend class SemanticModel;
  SemanticOwnerlessTextContractProof(const FunctionInfo &function,
                                     std::uint64_t snapshot)
      : source_(function.bodyDeclaration()), function_(function.id),
        parameters_(function.parameterTypes),
        published_(function.publishedTextFields), snapshot_(snapshot) {}
  const FunctionDecl *source_;
  FunctionId function_;
  std::vector<SemanticType> parameters_;
  std::vector<PublishedTextField> published_;
  std::uint64_t snapshot_;
};

// Immutable selected-construction provenance. HIR may carry or copy a proof,
// but cannot manufacture one for a different source expression. Concrete
// instance models issue the same proof even when the primary skipped an arm.
class SemanticDirectInitializationProof {
public:
  SemanticDirectInitializationProof(const SemanticDirectInitializationProof &) =
      default;
  SemanticDirectInitializationProof(SemanticDirectInitializationProof &&) =
      default;
  SemanticDirectInitializationProof &
  operator=(const SemanticDirectInitializationProof &) = default;
  SemanticDirectInitializationProof &
  operator=(SemanticDirectInitializationProof &&) = default;

  [[nodiscard]] const Expr *source() const { return source_; }
  [[nodiscard]] const Expr *producer() const { return producer_; }
  [[nodiscard]] const SemanticType &type() const { return type_; }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }

private:
  friend class SemanticModel;
  SemanticDirectInitializationProof(const Expr &source, const Expr &producer,
                                    SemanticType type, std::uint64_t snapshot)
      : source_(&source), producer_(&producer), type_(std::move(type)),
        snapshot_(snapshot) {}

  const Expr *source_;
  const Expr *producer_;
  SemanticType type_;
  std::uint64_t snapshot_;
};

// A bare return has no expression to carry constructor provenance. Keep its
// selected construction bound to that exact statement and semantic snapshot.
class SemanticEmptyReturnConstructionProof {
public:
  [[nodiscard]] const ReturnStmt *source() const { return source_; }
  [[nodiscard]] const ResolvedConstructionInfo &construction() const {
    return construction_;
  }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }
  [[nodiscard]] bool unsafeConstruction() const { return unsafeConstruction_; }
  [[nodiscard]] bool immediateRequired() const { return immediateRequired_; }
  [[nodiscard]] const std::optional<ConstantValue> &immediateValue() const {
    return immediateValue_;
  }

private:
  friend class SemanticModel;
  SemanticEmptyReturnConstructionProof(
      const ReturnStmt &source, ResolvedConstructionInfo construction,
      std::uint64_t snapshot, bool unsafeConstruction, bool immediateRequired,
      std::optional<ConstantValue> immediateValue)
      : source_(&source), construction_(std::move(construction)),
        snapshot_(snapshot), unsafeConstruction_(unsafeConstruction),
        immediateRequired_(immediateRequired),
        immediateValue_(std::move(immediateValue)) {}
  const ReturnStmt *source_;
  ResolvedConstructionInfo construction_;
  std::uint64_t snapshot_;
  bool unsafeConstruction_;
  bool immediateRequired_;
  std::optional<ConstantValue> immediateValue_;
};

// A successful immediate void expression statement has no ConstantValue and
// no runtime expression. Bind its completion to the selected source call and
// the semantic program snapshot before HIR erases it.
class SemanticImmediateVoidCompletionProof {
public:
  [[nodiscard]] const ExpressionStmt *source() const { return source_; }
  [[nodiscard]] const Expr *expression() const { return expression_; }
  [[nodiscard]] FunctionId function() const { return function_; }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }

private:
  friend class SemanticModel;
  SemanticImmediateVoidCompletionProof(const ExpressionStmt &source,
                                       const Expr &expression,
                                       FunctionId function,
                                       std::uint64_t snapshot)
      : source_(&source), expression_(&expression), function_(function),
        snapshot_(snapshot) {}
  const ExpressionStmt *source_;
  const Expr *expression_;
  FunctionId function_;
  std::uint64_t snapshot_;
};

// Immutable, source-bound contextual constructor selection. Concrete models
// may select a destination whose constructor set was unknown in the primary.
class SemanticContextualConstructionProof {
public:
  [[nodiscard]] const Expr *source() const { return source_; }
  [[nodiscard]] const ResolvedConstructionInfo &construction() const {
    return construction_;
  }
  [[nodiscard]] std::uint64_t snapshot() const { return snapshot_; }

private:
  friend class SemanticModel;
  SemanticContextualConstructionProof(const Expr &source,
                                      ResolvedConstructionInfo construction,
                                      std::uint64_t snapshot)
      : source_(&source), construction_(std::move(construction)),
        snapshot_(snapshot) {}
  const Expr *source_;
  ResolvedConstructionInfo construction_;
  std::uint64_t snapshot_;
};

struct SemanticFullExpression {
  std::size_t order = 0;
  const Stmt *statement = nullptr;
  const ConstructorInitializer *constructorInitializer = nullptr;
  std::vector<const Expr *> roots;
};

struct ImplicitReturnMoveInfo {
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  AccessMode borrowAccess = AccessMode::ReadOnly;
};

enum class StaticAssertResult {
  Passed,
  Failed,
  Deferred,
};

// Snapshot-scoped source facts for read-only macro inspection. These pointers
// never escape the owning frontend snapshot or become executable authority.
struct MacroExpansionSite {
  const ExpressionStmt *invocation = nullptr;
  const Stmt *body = nullptr;
  const FunctionDecl *declaration = nullptr;
  const Call *call = nullptr;
  const Expr *expression = nullptr;
};

// These anchors are private to the analyzed syntax lifetime. HIR joins them
// against this exact model before copying pointer-free concrete debug rows.
struct SemanticSourceLocal {
  SourceLocalId id = 0;
  SourceScopeId scope = 0;
  const VariableDecl *variable = nullptr;
  const Parameter *parameter = nullptr;
  SymbolId symbol = 0;
  SemanticType type = SemanticType::Unknown;
  std::string name;
  SourceSpan declaration;
  bool receiver = false;
};

struct SemanticSourceDebugInstance {
  bool concrete = false;
  std::uint8_t kind = 0;
  std::size_t declaration = 0;
  std::vector<SemanticType> classTypes;
  std::vector<CompileTimeValue> classValues;
  std::vector<SemanticType> types;
  std::vector<CompileTimeValue> values;

  friend bool operator==(const SemanticSourceDebugInstance &,
                         const SemanticSourceDebugInstance &) = default;
};

struct SemanticSourceDebugTables {
  SourceDebugBodyKind kind = SourceDebugBodyKind::Function;
  const void *source = nullptr;
  const void *creator = nullptr;
  std::size_t snapshot = 0;
  SemanticSourceDebugInstance instance;
  std::vector<SourceDebugScope> scopes;
  std::vector<SemanticSourceLocal> locals;
  std::unordered_map<const Stmt *, SourceScopeId> statements;
  std::unordered_map<const Expr *, SourceScopeId> expressions;
  struct FrameAnchor {
    SourceScopeId parent = 0;
    const Stmt *statement = nullptr;
    std::size_t ordinal = 0;
  };
  std::vector<FrameAnchor> frameAnchors;
  bool consistent = true;
};

struct SemanticSourceDebugBody {
  SourceDebugBodyKind kind = SourceDebugBodyKind::Function;
  const void *source = nullptr;
  const void *creator = nullptr;
  // Accepted implicit receiver state, independent of descriptive local rows.
  std::optional<SemanticType> receiverType;
  SourceDebugRecord<SemanticSourceDebugTables> facts;
};

struct SemanticSourceDebugModelTables {
  SemanticSourceDebugInstance instance;
  std::vector<SemanticSourceDebugBody> bodies;
};

// Each constant that one analysis worked out, by where it is, and a constexpr
// function that it ran, by its name. Both are a file and a position in it. A
// constant that generated code asks for is where the name of the function
// around it is, or at the start of the file.
struct ConstantUses {
  using Place = std::pair<std::string, std::size_t>;
  std::set<std::pair<Place, Place>> functions;
  // One of them needed a function that was not there yet. How that is reported
  // says in which order the bodies were checked.
  bool outOfOrder = false;
  // The same for a declaration whose line the constant depends on.
  std::set<std::pair<Place, Place>> lines;
};

// What the constant of a reflection query takes from the place of a
// declaration, and not from the declaration itself.
struct DeclarationQuery {
  // The line of the declaration with its name here, a file and a position.
  std::optional<ConstantUses::Place> line;
  // The identity of this type. The constant is only a placeholder for it: see
  // `typeIdentities`.
  std::optional<SemanticType> identity;
  bool operator==(const DeclarationQuery &) const = default;
};

// Private comparison evidence for one freshly analyzed assignment. These are
// exact source places, not a borrow permission, a region scheme, or a durable
// HIR/MIR contract. Canonical region mapping is a separate post-analysis
// inspection through the actual RegionSchemeProvider.
struct ProjectedStorePlace {
  // The receiver would be zero. This first collector requires a parameter.
  std::size_t parameter = 0;
  std::vector<const VariableDecl *> fields;
  std::vector<SemanticType> fieldOwners;
  SemanticType type = SemanticType::Unknown;
};
// Descriptive even for a rejected operation; never an acceptance proof.
struct ProjectedStoreObservation {
  const FunctionDecl *owner = nullptr;
  const Expr *assignment = nullptr;
  const Expr *value = nullptr;
  ProjectedStorePlace destination;
  std::optional<ProjectedStorePlace> source;
};

class SemanticModel {
public:
  // Own observations only: never inherit a base model's evidence for an AST
  // reused in another instance. Not serialized or consumed for acceptance.
  [[nodiscard]] const auto &projectedStoreObservations() const {
    return projectedStores_.rows;
  }

  // General constant layout queries describe native GTI storage. Preserve
  // this requirement even when constant evaluation erases the expression.
  [[nodiscard]] bool requiresNativeObjectLayout() const {
    return nativeObjectLayout_ ||
           (base != nullptr && base->requiresNativeObjectLayout());
  }
  void requireNativeObjectLayout() const { nativeObjectLayout_ = true; }
  // This model's own mark (not its base's), for a discarded attempt to
  // restore.
  [[nodiscard]] bool nativeObjectLayoutMarked() const {
    return nativeObjectLayout_;
  }
  void restoreNativeObjectLayoutMark(bool marked) const {
    nativeObjectLayout_ = marked;
  }
  [[nodiscard]] SourceDebugProfile sourceDebugProfile() const {
    return sourceDebugProfile_;
  }
  [[nodiscard]] const std::vector<SemanticSourceDebugBody> &
  sourceDebugBodies() const {
    static const std::vector<SemanticSourceDebugBody> empty;
    return sourceDebug_.tables ? sourceDebug_.tables->bodies : empty;
  }
  // Deliberately does not inherit a base model's source-body facts. A concrete
  // delta must have collected the body in its own accepted analysis domain.
  [[nodiscard]] const SemanticSourceDebugBody *
  findSourceDebugBody(SourceDebugBodyKind kind, const void *source) const;
  [[nodiscard]] std::vector<std::string> verifySourceDebug() const;

  // Own semantic-generated constructor syntax for the lifetime of every
  // downstream reference; cached parsed source trees remain immutable.
  std::vector<std::shared_ptr<const ConstructorDecl>> designatedConstructors;
  // Source-free empty construction anchors are owned across immutable copies
  // and instance deltas, just like semantic-generated constructor syntax.
  [[nodiscard]] const ExprPtr &
  implicitFieldInitializer(const VariableDecl &field) const;
  [[nodiscard]] const ExprPtr &
  resolvedFieldInitializer(const VariableDecl &field) const;
  void retainImplicitFieldInitializer(const VariableDecl &field);
  // Retains a caller-supplied anchor that outlives this snapshot (see
  // InstanceAnalysisCache::implicitFieldInitializer); it must be a
  // source-free empty construction of `field`.
  void retainImplicitFieldInitializer(const VariableDecl &field,
                                      std::shared_ptr<const ExprPtr> anchor);
  [[nodiscard]] const SemanticAnalysisSeal &analysisSeal() const;

  [[nodiscard]] ExecutionProfile executionProfile() const;

  [[nodiscard]] std::size_t placeSnapshot() const;

  // AST identities remain valid while the analyzed Program is alive.
  [[nodiscard]] const ExpressionInfo *
  findExpression(const Expr &expression) const;

  [[nodiscard]] UnsafeOperationKind
  unsafeOperation(const Expr &expression) const;
  // A call of a C function that needs no `unsafe` but stands in an `unsafe`
  // block. The block answers for the callbacks that C has kept.
  [[nodiscard]] bool vouchedForeignCall(const Expr &expression) const;

  [[nodiscard]] const DefinedFailureOperation *
  findDefinedFailure(const Expr &expression) const;

  [[nodiscard]] const CallerLocationOrigin *
  findCallerLocation(const Expr &expression) const;
  [[nodiscard]] std::optional<SemanticCallerLocationProof>
  callerLocationProof(const Expr &expression) const;
  [[nodiscard]] std::optional<SemanticOwnerlessTextContractProof>
  ownerlessTextContractProof(const FunctionDecl &function) const;
  // For an instance of `function` with these parameters whose recorded contract
  // says that its body publishes these text fields.
  [[nodiscard]] std::optional<SemanticOwnerlessTextContractProof>
  recordedTextContractProof(const FunctionDecl &function,
                            std::vector<SemanticType> parameters,
                            std::vector<PublishedTextField> published) const;
  [[nodiscard]] std::optional<SemanticNoNormalBorrowResultProof>
  noNormalBorrowResultProof(const Call &call) const;
  [[nodiscard]] std::optional<SemanticIntrinsicCallContractProof>
  intrinsicCallContractProof(const Call &call) const;
  [[nodiscard]] std::optional<FunctionControlContract>
  functionControlContract(FunctionId function) const;

  [[nodiscard]] const RawReferenceAssertionInfo *
  findRawReferenceAssertion(const Expr &expression) const;

  [[nodiscard]] const ProgramInitializationPlan &
  programInitializationPlan() const;

  [[nodiscard]] const ProgramInitializationPlan &
  threadLocalInitializationPlan() const;

  [[nodiscard]] const std::optional<HostedProgramEntryPlan> &
  hostedProgramEntryPlan() const;

  [[nodiscard]] ProgramKind programKind() const;

  [[nodiscard]] const std::optional<SemanticEmbeddingPlan> &
  embeddingPlan() const;
  [[nodiscard]] bool hasNativeFunctionConversions() const;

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

  [[nodiscard]] bool
  isProgramConstantSubstitution(const Expr &expression) const;
  [[nodiscard]] const DeclarationQuery *
  findDeclarationQuery(const Expr &expression) const;

  [[nodiscard]] const PlaceKey *findPlace(const Expr &expression) const;

  [[nodiscard]] const OwnershipEvent *
  findOwnershipEvent(const Expr &expression) const;

  [[nodiscard]] const ImplicitReturnMoveInfo *
  findImplicitReturnMove(const Expr &expression) const;

  [[nodiscard]] std::optional<LambdaCaptureMode>
  lambdaCaptureMode(SymbolId symbol) const;

  [[nodiscard]] std::size_t placeSelection(const Expr &expression) const;

  [[nodiscard]] std::size_t ownershipEventCount() const;
  [[nodiscard]] std::span<const Expr *const> ownershipEventExpressions() const {
    return ownershipEventOrder;
  }

  [[nodiscard]] CompilerCapabilityTypeKind
  compilerCapabilityType(const TypeRef &type) const;

  [[nodiscard]] bool isCompilerPrivateType(const SemanticType &type) const;

  [[nodiscard]] bool canPresent(SourceUnitId requester,
                                const SymbolRecord &symbol,
                                const SourceGraph &sourceGraph) const;

  [[nodiscard]] bool canPresent(SourceUnitId requester,
                                const SemanticOccurrence &occurrence,
                                const SourceGraph &sourceGraph) const;

  [[nodiscard]] ExpressionInfo expressionInfo(const Expr &expression) const;

  [[nodiscard]] const SemanticType *findType(const Expr &expression) const;

  [[nodiscard]] std::optional<ConstantValue>
  findConstant(const Expr &expression) const;

  // A completed immediate invocation, including the conversion applied by a
  // declaration, or a required constant scalar conversion. The source operand
  // keeps its own type/constant facts.
  struct ImmediateInvocationInfo {
    ExpressionInfo info;
    ConstantValue value;
  };
  [[nodiscard]] const ImmediateInvocationInfo *
  findImmediateInvocation(const Expr &expression) const;
  void recordImmediateInvocation(const Expr &expression,
                                 ImmediateInvocationInfo value);
  [[nodiscard]] std::optional<SemanticImmediateVoidCompletionProof>
  immediateVoidCompletionProof(const ExpressionStmt &statement) const;
  void recordImmediateVoidCompletion(const ExpressionStmt &statement,
                                     const Expr &expression,
                                     FunctionId function);

  [[nodiscard]] const CompileTimeValue *
  findArrayExtent(const ArrayExtentExpr &extent) const;

  [[nodiscard]] SemanticType typeOf(const Expr &expression) const;

  [[nodiscard]] bool hasType(const Expr &expression) const;

  [[nodiscard]] std::size_t expressionCount() const;

  [[nodiscard]] const std::vector<SemanticFullExpression> &
  fullExpressionsFor(const Stmt &statement) const;

  [[nodiscard]] const std::vector<SemanticFullExpression> &
  fullExpressionsFor(const ConstructorInitializer &initializer) const;

  [[nodiscard]] const std::vector<SemanticFullExpression> &
  fullExpressions() const;

  [[nodiscard]] const BindingInfo *
  findBinding(const VariableDecl &declaration) const;
  // The declaration of a variable, constant or field. Searches every binding:
  // for diagnostics only.
  [[nodiscard]] const VariableDecl *variableDeclaration(SymbolId id) const;

  [[nodiscard]] std::optional<ProgramInitializationStep>
  findConstantProgramStorage(SymbolId symbol) const;

  [[nodiscard]] const BindingInfo *
  findBinding(const Parameter &parameter) const;

  [[nodiscard]] std::size_t bindingCount() const;

  [[nodiscard]] const BindingInfo *findPayloadBinding(const Token &name) const;

  // Null means no complete set has been established. A present empty set
  // is affirmative evidence of no dependencies and shadows an inherited set.
  [[nodiscard]] const SemanticBorrowDependencySet *
  findBorrowDependencySet(const Expr &expression) const;
  [[nodiscard]] std::span<const SemanticLoanDependency>
  findBorrowDependencies(const Expr &expression) const;
  // Constructor inputs for the separately checked closure-loan producer.
  // These are not a complete value fact, even when the input vector is empty.
  [[nodiscard]] std::span<const SemanticLoanDependency>
  findCaptureBorrowDependencies(const Expr &expression) const;

  // A formal pack element whose class stores references: its entry is a
  // carrier of the caller's stored dependencies, not an owned value.
  [[nodiscard]] bool isPackStoredEntry(SymbolId pack, std::size_t index) const;

  [[nodiscard]] std::optional<bool>
  findConstexprBranch(const IfStmt &statement) const;

  // The expansion of a `constexpr for`; nullptr while the primary analysis
  // deferred it to concrete instances or when it was never analysed.
  [[nodiscard]] const ConstexprForExpansion *
  findConstexprForExpansion(const ConstexprForStmt &statement) const;

  // A typed macro call is executed as its checked statement expansion,
  // never as an eager call of the declaration's source-level signature.
  [[nodiscard]] const Stmt *
  findMacroExpansion(const ExpressionStmt &statement) const;
  // HIR keeps source pointers after an instance-analysis delta is destroyed.
  // Retain only a selected expansion's root, not its whole semantic model.
  [[nodiscard]] std::shared_ptr<const Stmt>
  shareMacroExpansion(const ExpressionStmt &statement) const;
  [[nodiscard]] std::shared_ptr<const Stmt>
  shareMacroExpansion(const Call &call) const;
  // Everything that this snapshot made and that a source pointer can name. HIR
  // keeps it after the snapshot is gone. Nothing notices a member that owns
  // made syntax and is missing here, except a crash: in a generic instance or
  // a constructor's initializer list. scripts/debug/made_syntax_sweep.py looks
  // for one.
  [[nodiscard]] std::vector<std::shared_ptr<const void>> madeSyntax() const;
  // Source-level declaration identity without inventing an eager call edge.
  [[nodiscard]] const FunctionDecl *
  findMacroDeclaration(const Call &call) const;
  // Query only a uniquely selected procedural declaration in this snapshot.
  // No fallback based on the written callee, parameter spelling or payload.
  [[nodiscard]] std::optional<ProceduralInputKind>
  proceduralInputKind(const FunctionDecl &declaration) const;
  [[nodiscard]] std::vector<MacroExpansionSite> macroExpansionSites() const;
  [[nodiscard]] const Token *findMacroDefault(const Expr &expression) const;
  // A substituted integer literal keeps the selected macro parameter's type
  // through repeated expansion and concrete reanalysis, without a conversion.
  [[nodiscard]] const SemanticType *
  findMacroIntegerLiteralType(const Expr &expression) const;
  // The declared attributes of a field or class-like declaration; nullptr
  // when none were recorded.
  [[nodiscard]] const std::vector<ResolvedDeclarationAttribute> *
  findDeclarationAttributes(const Stmt &declaration) const;

  // An expression that semantic analysis synthesized to stand for another
  // (reflected field access analysed as the field projection it denotes).
  // Lowering and classification follow the alias; the original keeps its
  // own records for the passes that read the call shape.
  [[nodiscard]] const Expr *findExpressionAlias(const Expr &expression) const;
  // An already checked source evaluation sequenced before the alias. It
  // shares the original full-expression lifetime and is never reanalyzed.
  [[nodiscard]] const Expr *
  findExpressionAliasPrelude(const Expr &expression) const;

  [[nodiscard]] std::optional<StaticAssertResult>
  findStaticAssertResult(const StaticAssertDecl &declaration) const;

  [[nodiscard]] const StructuredBindingInfo *
  findStructuredBinding(const StructuredBindingDecl &declaration) const;

  [[nodiscard]] const ResolvedRangeIterationInfo *
  findRangeIteration(const RangeForStmt &statement) const;

  [[nodiscard]] const FunctionInfo *
  findFunction(const FunctionDecl &declaration) const;

  [[nodiscard]] const FunctionInfo *findFunction(FunctionId id) const;
  // Enters what the callee says about its callable parameters into the call.
  // The analysis does it for every call at its end; code that is lowered
  // earlier, such as a constant, asks for its own copy.
  void finalizeCallableArguments(ResolvedCallInfo &call) const;
  // Declaration records owned by this analysis layer. Inherited preamble
  // records belong to other source files and require no traversal here.
  struct RegisteredSignatures {
    std::vector<const FunctionInfo *> functions;
    std::vector<const TypeAliasInfo *> aliases;
    std::vector<const EnumTypeInfo *> enums;
  };
  [[nodiscard]] RegisteredSignatures
  registeredSignatures(SourceUnitId unit) const;

  // Functions, constructors and destructors of `unit` that have a body and are
  // generic themselves or by their class.
  void collectGenericBodies(SourceUnitId unit,
                            std::vector<GenericBody> &found) const;

  // The trusted async completion hook, when the program declares one.
  [[nodiscard]] const FunctionInfo *asyncCompletionFunction() const {
    for (const auto &[declaration, info] : functions)
      if (info.asyncCompletion)
        return &info;
    return base == nullptr ? nullptr : base->asyncCompletionFunction();
  }

  [[nodiscard]] std::vector<const FunctionInfo *> testFunctions() const {
    std::vector<const FunctionInfo *> result =
        base == nullptr ? std::vector<const FunctionInfo *>{}
                        : base->testFunctions();
    for (const auto &[declaration, info] : functions) {
      if (!info.testFunction)
        continue;
      bool replaced = false;
      for (const FunctionInfo *&existing : result) {
        if (existing->id == info.id) {
          existing = &info;
          replaced = true;
          break;
        }
      }
      if (!replaced)
        result.push_back(&info);
    }
    return result;
  }

  // Primary body facts are required before concrete HIR discovery may use a
  // function definition. Invalid primary analysis never reaches HIR.
  void recordReflectedBody(const FunctionDecl &function,
                           std::shared_ptr<BlockStmt> body) {
    reflectedBodies.insert_or_assign(&function, std::move(body));
  }
  [[nodiscard]] std::shared_ptr<BlockStmt>
  reflectedBody(const FunctionDecl &function) const {
    const auto found = reflectedBodies.find(&function);
    return found == reflectedBodies.end() ? nullptr : found->second;
  }
  // A destructor that an earlier build checked. Only its concrete analyses
  // have facts.
  void recordOmittedDestructorBody(const DestructorDecl &body) {
    omittedDestructorBodies.insert(&body);
  }
  [[nodiscard]] bool omitsDestructorBody(const DestructorDecl &body) const {
    return omittedDestructorBodies.contains(&body);
  }
  // A body whose signature, and the parameter that every return moves out,
  // state all that a caller takes from it (see CheckedBody).
  void recordSignatureBody(const FunctionDecl &body,
                           std::optional<std::size_t> movedParameter) {
    signatureBodies.insert_or_assign(&body, movedParameter);
  }
  // A constructor or destructor body.
  void recordCheckedLifecycle(const Token &name) {
    checkedLifecycles.emplace(name.source.text(), name.position);
  }
  [[nodiscard]] bool checkedLifecycle(const Token &name) const {
    return checkedLifecycles.contains(
        {std::string(name.source.text()), name.position});
  }
  // Each body that this analysis checked and a later build of the unedited
  // source need not, by file and the position of its name.
  // `callables` writes a function's callable parameters.
  using CallablesWriter = std::function<std::optional<std::vector<std::string>>(
      const FunctionInfo &)>;
  [[nodiscard]] std::map<std::string, CheckedBodies>
  checkedBodies(const CallablesWriter &callables) const;
  // The variables that functions declare for as long as the program runs, by
  // file, and one that the last build recorded. Its type is known only if the
  // body is checked.
  [[nodiscard]] std::map<std::string,
                         std::vector<std::pair<SymbolId, DeclaredStatic>>>
  declaredStatics() const;
  void declareRecordedStatic(SourceUnitId unit, const std::string &path,
                             const DeclaredStatic &variable);
  // Whether it is known only from the record.
  [[nodiscard]] bool isRecordedStatic(SymbolId id) const;
  // The function whose body declares a variable that outlives its calls, with
  // its parameter types. Nothing for any other symbol.
  void recordStaticOwner(SymbolId id, std::string function);
  // See CheckedPackageEntries.
  void recordBodyAsks(BodyAsks asks) { bodyAsks_ = std::move(asks); }
  [[nodiscard]] const BodyAsks &bodyAsks() const { return bodyAsks_; }
  [[nodiscard]] std::string_view staticOwner(SymbolId id) const;
  [[nodiscard]] const std::map<SymbolId, DeclaredStatic> &
  recordedStaticRows() const {
    return recordedStatics;
  }
  void recordAnalyzedFunctionBody(const FunctionDecl &body) {
    analyzedFunctionBodies.insert(&body);
  }
  [[nodiscard]] bool hasAnalyzedFunctionBody(const FunctionDecl &body) const {
    return analyzedFunctionBodies.contains(&body) ||
           (lentFunction != nullptr &&
            lentFunction->info.declaration == &body) ||
           (base != nullptr && base->hasAnalyzedFunctionBody(body));
  }
  // An unreachable trusted body may have been checked speculatively while
  // constructing a preamble. Keep its recovery symbols for tooling; only a
  // successfully demanded body may publish them into executable lowering.
  void recordPreambleRecoveryLocal(SymbolId id, const FunctionDecl &body);
  [[nodiscard]] bool isUnreachedPreambleRecoveryLocal(SymbolId id) const;
  // A late demand that could not stay equivalent to in-pass analysis
  // withdraws its bodies, so concrete discovery requests them instead.
  void forgetAnalyzedFunctionBody(const FunctionDecl &body) {
    analyzedFunctionBodies.erase(&body);
    signatureBodies.erase(&body);
  }

  // While a journal is set, every recorded call resolution records its call.
  // Late demand scopes it to finalize exactly the calls one batch recorded.
  std::unordered_set<const Call *> *
  setCallJournal(std::unordered_set<const Call *> *journal) {
    auto *previous = callJournal;
    callJournal = journal;
    return previous;
  }

  // Continues symbol identities above an instance-delta ceiling (late
  // demand), so new base symbols never collide with concrete-only symbols of
  // an existing delta. The skipped identities hold inert placeholder records
  // (source unit 0) that no declaration resolves to.
  void reserveSymbolIdentities(SymbolId ceiling);

  // While a sink is set, every successful function lookup records its identity.
  // Body analysis scopes this side channel; completed snapshots retain no sink.
  std::unordered_set<FunctionId> *
  setFunctionDemandSink(std::unordered_set<FunctionId> *sink) const {
    auto *previous = functionDemandSink;
    functionDemandSink = sink;
    return previous;
  }
  // Whether a lookup through this model can be observed only by its own demand
  // sink. An instance delta can also mark the models it extends, and a reuse
  // journal records many more kinds of read.
  [[nodiscard]] bool onlyDemandObservesReads() const {
    return base == nullptr && !reuseJournal;
  }
  // Function lookups this delta passes on to its base no longer record a
  // demand there: the delta belongs to a staged constant, whose reads are not
  // the enclosing analysis's.
  void silenceBaseDemand() { baseDemandSilenced = true; }

  // A function synthesised over facts this model already holds, together with
  // the one full expression of its body. While it is lent, readers of the
  // model find it as if it were recorded; no table of the model changes.
  struct LentFunction {
    FunctionInfo info;
    const Stmt *statement = nullptr;
    std::vector<SemanticFullExpression> fullExpressions;
  };
  // Lends `function`, or nothing for null, and returns the previous loan.
  const LentFunction *lendFunction(const LentFunction *function) const {
    const auto *previous = lentFunction;
    lentFunction = function;
    return previous;
  }
  // Whether the current sink recorded a lookup of `id`.
  [[nodiscard]] bool functionDemandRecorded(FunctionId id) const {
    return functionDemandSink != nullptr && functionDemandSink->contains(id);
  }

  [[nodiscard]] const LambdaInfo *findLambda(const Lambda &declaration) const;

  [[nodiscard]] const LambdaInfo *findLambda(LambdaId id) const;

  // Every recorded lambda-capture pairing of enclosing source binding and
  // capture target, including base-model records. Copy-snapshot captures
  // couple the two names syntactically, so tooling that rewrites one symbol
  // must consult these links instead of matching spellings.
  [[nodiscard]] std::vector<LambdaCaptureLink> lambdaCaptureLinks() const;

  [[nodiscard]] const ClassTypeInfo *
  findClassType(const ClassDecl &declaration) const;

  [[nodiscard]] const ClassTypeInfo *findClassType(ClassId id) const;
  [[nodiscard]] bool containsProceduralSyntax(const SemanticType &type) const;

  // Whether any class is declared `[[not_across_await]]`.
  [[nodiscard]] bool hasNotAcrossAwaitClass() const {
    for (const auto &[declaration, type] : classTypes)
      if (type.notAcrossAwait)
        return true;
    return base != nullptr && base->hasNotAcrossAwaitClass();
  }

  // Selects a registered full class specialization after recursively
  // resolving concrete nested class arguments. Symbolic generic types retain
  // their primary identity until instance substitution makes them exact.
  [[nodiscard]] SemanticType
  resolveExactClassSpecialization(SemanticType type) const;

  // Every type alias, class, enum and function, in no particular order.
  [[nodiscard]] std::vector<const Stmt *> declarations() const;

  [[nodiscard]] const TypeAliasInfo *
  findTypeAlias(const TypeAliasDecl &declaration) const;

  [[nodiscard]] const EnumTypeInfo *
  findEnumType(const EnumDecl &declaration) const;

  [[nodiscard]] const EnumTypeInfo *findEnumType(EnumId id) const;

  // Exact declaration-owned signatures retained by semantic substitution.
  // Snapshot consumers do not re-run generic substitution or infer it from HIR.
  [[nodiscard]] std::optional<EnumTypeInfo>
  enumTypeFor(const SemanticType &type) const;

  [[nodiscard]] const ResolvedEnumeratorInfo *
  findEnumerator(const QualifiedName &expression) const;

  [[nodiscard]] const SwitchCaseValue *
  findSwitchCase(const Expr &expression) const;

  [[nodiscard]] bool isExhaustiveSwitch(const SwitchStmt &statement) const;

  // A payload-enum switch whose subject is a consumed value owns that value
  // through one hidden subject binding until the selected arm's entry.
  [[nodiscard]] const BindingInfo *
  findConsumedSwitchSubject(const SwitchStmt &statement) const;

  [[nodiscard]] const ResolvedPayloadConstructionInfo *
  findPayloadConstruction(const Call &call) const;

  [[nodiscard]] const ResolvedPayloadPatternInfo *
  findPayloadPattern(const Expr &expression) const;

  [[nodiscard]] const ResolvedCallInfo *findCall(const Call &call) const;
  [[nodiscard]] const ResolvedCollectionInfo *
  findCollection(const ArrayInitializer &initializer) const;
  [[nodiscard]] const ProtocolConceptSpelling *
  findProtocolConcept(ConceptId id) const;
  [[nodiscard]] const ResolvedTryablePropagationInfo *
  findTryablePropagation(const Unary &propagation) const;
  [[nodiscard]] const ResolvedAwaitInfo *findAwait(const Unary &await) const;

  [[nodiscard]] const NativeFunctionConversionInfo *
  findNativeFunctionConversion(const Expr &expression) const;

  [[nodiscard]] const FunctionItemSelectionInfo *
  findFunctionItemSelection(const Expr &expression) const;

  [[nodiscard]] const ResolvedPackFoldInfo *
  findPackFold(const PackFold &fold) const;

  [[nodiscard]] const ResolvedLambdaCallInfo *
  findLambdaCall(const Call &call) const;

  [[nodiscard]] const DeferredCallableCallInfo *
  findDeferredCallableCall(const Call &call) const;

  [[nodiscard]] const ResolvedOperatorInfo *
  findOperator(const Expr &expression) const;

  [[nodiscard]] const ResolvedOperatorInfo *
  findProjectionOperator(const Expr &expression) const;

  // The conversion operator applied to an expression's value where its context
  // requires another type: a condition's operator bool, or the implicit
  // conversion of a declaration initializer to the declared type.
  [[nodiscard]] const ResolvedOperatorInfo *
  findContextualConversion(const Expr &expression) const;

  // Whether this model, not a base, records the expression's conversion.
  [[nodiscard]] bool recordsContextualConversion(const Expr &expression) const;

  [[nodiscard]] bool isContextualIntegerOperand(const Expr &expression) const;

  [[nodiscard]] const ClassLifecycleInfo *
  findClassLifecycle(const ClassDecl &declaration) const;

  [[nodiscard]] const ResolvedConstructionInfo *
  findConstruction(const Expr &expression) const;

  [[nodiscard]] bool hasResolvedConstructionAt(const SourceSpan &site) const;

  // A fresh class result is a newly produced object, not a value-category
  // transfer from an existing place (notably the Move intrinsic).
  [[nodiscard]] bool isFreshClassResult(const Expr &expression) const;
  // A comma expression with no selected operator.
  [[nodiscard]] const Binary *builtinComma(const Expr &expression) const;
  // A class value grouping or comma, or a selected fresh-result construction
  // wrapper.
  [[nodiscard]] const Expr *
  directInitializationSource(const Expr &expression) const;

  [[nodiscard]] std::optional<SemanticDirectInitializationProof>
  directInitializationProof(const Expr &expression) const;

  [[nodiscard]] const ResolvedConstructionInfo *
  findArrayElementConstruction(const ArrayInitializer &initializer) const;

  // The construction that consumes a declaration initializer whose own type
  // differs from the declared class type. The initializer keeps every record
  // of its own; this selected constructor takes it as the sole argument.
  [[nodiscard]] const ResolvedConstructionInfo *
  findContextualConstruction(const Expr &initializer) const;

  [[nodiscard]] std::optional<SemanticContextualConstructionProof>
  contextualConstructionProof(const Expr &initializer) const;

  // Whether this model, not a base, records the initializer's construction.
  [[nodiscard]] bool
  recordsContextualConstruction(const Expr &initializer) const;

  // The initializer token a contextual construction reports and locates at.
  [[nodiscard]] std::optional<Token>
  contextualConstructionSite(const Expr &initializer) const;

  [[nodiscard]] std::optional<SemanticEmptyReturnConstructionProof>
  emptyReturnConstructionProof(const ReturnStmt &statement) const;
  void recordEmptyReturnConstruction(
      const ReturnStmt &statement, ResolvedConstructionInfo info,
      bool unsafeConstruction, bool immediateRequired,
      std::optional<ConstantValue> immediateValue = std::nullopt);

  [[nodiscard]] const ResolvedConstructorInitializerInfo *
  findConstructorInitializer(const ConstructorInitializer &initializer) const;

  [[nodiscard]] SymbolId findResolvedSymbol(const Expr &expression) const;

  [[nodiscard]] std::size_t functionCount() const;

  // Query after successful semantic analysis. Entry selection remains the
  // compiler's resolved function fact, not a driver/editor spelling heuristic.
  [[nodiscard]] std::optional<Diagnostic>
  executableEntryDiagnostic(SourceUnitId entryUnit,
                            const std::string &entryPath,
                            bool ignoreGenerated = false) const;

  [[nodiscard]] std::size_t lambdaCount() const;

  [[nodiscard]] std::size_t resolvedCallCount() const;

  [[nodiscard]] std::size_t classLifecycleCount() const;

  [[nodiscard]] std::size_t resolvedConstructionCount() const;

  [[nodiscard]] const SemanticDatabase &database() const;

  [[nodiscard]] const std::optional<SemanticCompletionContext> &
  completionContext() const;

  [[nodiscard]] const GenericParameterInfo *
  findGenericParameter(GenericParameterId id) const;

  [[nodiscard]] const ConstructorInfo *
  findConstructor(const ConstructorDecl &declaration) const;

  [[nodiscard]] const DestructorInfo *
  findDestructor(const DestructorDecl &declaration) const;

private:
  friend class SemanticVisitor;
  friend struct SemanticModelTestAccess;
  std::vector<ForeignStorageInfo> foreignStorage_;

  struct PendingCallableForwarding {
    const FunctionDecl *source = nullptr;
    std::size_t sourceParameterIndex = 0;
    GenericParameterId sourceGenericParameter = 0;
    SemanticType sourceType = SemanticType::Unknown;
    AccessMode sourceAccess = AccessMode::ReadOnly;
    const Call *call = nullptr;
    FunctionId target = 0;
    std::size_t targetParameterIndex = 0;
  };

  void clear();

  void setExecutionProfile(ExecutionProfile profile);

  void setSourceDebugProfile(SourceDebugProfile profile);

  void setPlaceSnapshot(std::size_t snapshot);

  void setAnalysisSeal(SemanticAnalysisSeal seal);

  void setProgramInitializationPlan(ProgramInitializationPlan plan);

  void setThreadLocalInitializationPlan(ProgramInitializationPlan plan);

  void setHostedProgramEntryPlan(std::optional<HostedProgramEntryPlan> plan);

  void setProgramKind(ProgramKind kind);

  void setEmbeddingPlan(std::optional<SemanticEmbeddingPlan> plan);

  void recordProgramConstantSubstitution(const Expr &expression);
  void recordDeclarationQuery(const Expr &expression, DeclarationQuery query);
  void clearProgramConstantSubstitution(const Expr &expression);

  // Turns this model into an instance-analysis delta over baseModel: reads
  // fall back to the base while writes stay local, so concrete instance
  // reanalysis records only what it produces instead of copying the whole
  // program's model. Borrow dependency tables deliberately do not fall back -
  // instance analysis derives its own.
  void beginInstanceDelta(const SemanticModel &baseModel,
                          SymbolId reservedIdentityCeiling = 0);

  // Speculative expression analysis stays in the caller's body: keep its
  // pack entries locally instead of restarting them as an instance does.
  // Other facts are read through the immutable base; all writes stay local.
  void beginSpeculativeDelta(const SemanticModel &baseModel);

  // Re-points an instance delta at a relocated base (the analyzer restores
  // its model after each instance analysis; the delta must follow it).
  void rebase(const SemanticModel *baseModel);

  // ---- Instance reuse (InstanceAnalysisCache) -----------------------------
  // A delta that may be reused by a later snapshot journals what it read from
  // its base: base symbol and lambda identities (the body-local ones are
  // assigned in analysis order, so another snapshot can number them
  // differently) and any base-owned synthesized syntax (designated
  // constructors, implicit field initializers, constexpr-for expansions,
  // expression aliases), which another snapshot recreates at new addresses.
  void beginInstanceReuseJournal();
  // Stops journaling (the analysis handed to HIR keeps reading its base).
  void endInstanceReuseJournal();
  // Resolves the journal against the base the delta was analysed over and
  // detaches the delta from it. False when the delta cannot be reused.
  [[nodiscard]] bool freezeInstanceReuseJournal();
  // Whether every journaled base identity denotes the same declaration in
  // `candidate` as in the base the delta was analysed over.
  [[nodiscard]] bool
  instanceReuseJournalMatches(const SemanticModel &candidate) const;
  // Points a reused delta at another snapshot's base and adopts that base's
  // request-wide facts, exactly as beginInstanceDelta would have.
  void rebaseReusedInstance(const SemanticModel &baseModel);
  [[nodiscard]] std::size_t estimatedInstanceBytes() const;
  void noteBaseLambda(const LambdaInfo *lambda) const;
  void noteBaseSyntheticSyntax(bool used) const;
  // Marks every synthesized syntax object this model holds now (generated
  // constructors, constexpr-for expansions, expression aliases, implicit
  // field-initializer anchors) as shared across snapshots: an analysis
  // resumed from a preamble holds the preamble's objects, which every other
  // analysis resumed from it holds too, so a delta that read them stays
  // reusable (see SemanticPreamble).
  void markSyntheticSyntaxStable();
  [[nodiscard]] bool baseStableSyntheticSyntax(const void *object) const;
  void noteConstruction(const ConstructorDecl *declaration);
  [[nodiscard]] bool
  baseOwnsGeneratedConstructor(const ConstructorDecl *declaration) const;

  // Copies a base function record into the delta so record mutators can
  // update it locally. Returns the local entry, or functions.end() when the
  // declaration is unknown to both the delta and the base.
  [[nodiscard]] std::unordered_map<const FunctionDecl *, FunctionInfo>::iterator
  materializeFunction(const FunctionDecl &declaration);

  void record(const Expr &expression, ExpressionInfo info);

  static bool
  appendFullExpression(std::vector<SemanticFullExpression> &expressions,
                       const SemanticFullExpression &expression);

  void recordFullExpression(const Stmt &statement, const ExprPtr &root);
  void recordFullExpression(const Stmt &statement, const Expr &root);

  void recordFullExpression(const ConstructorInitializer &initializer);

  void recordConstant(const Expr &expression, ConstantValue value);

  void recordVouchedForeignCall(const Expr &expression, bool vouched);
  void recordUnsafeOperation(const Expr &expression,
                             UnsafeOperationKind operation);

  void recordDefinedFailure(const Expr &expression,
                            DefinedFailureOperation operation);

  void recordCallerLocation(const Expr &expression,
                            CallerLocationOrigin origin);

  void recordRawReferenceAssertion(const Expr &expression,
                                   RawReferenceAssertionInfo info);

  void recordPlace(const Expr &expression, PlaceKey place);

  void recordOwnershipEvent(const Expr &expression, OwnershipEvent event);

  void recordImplicitReturnMove(const Expr &expression,
                                ImplicitReturnMoveInfo info);

  void recordLambdaCaptureMode(SymbolId symbol, LambdaCaptureMode mode);

  void markOwnershipEventsUnreachableFrom(std::size_t first);

  void recordPlaceSelection(const Expr &expression, std::size_t selection);

  void record(const ArrayExtentExpr &extent, CompileTimeValue value);

  void record(const VariableDecl &declaration, BindingInfo info);
  void recordForeignStorage(ForeignStorageInfo info) {
    const auto found = std::find_if(
        foreignStorage_.begin(), foreignStorage_.end(),
        [&](const auto &storage) { return storage.symbol == info.symbol; });
    if (found == foreignStorage_.end())
      foreignStorage_.push_back(std::move(info));
    else
      *found = std::move(info);
  }

  void record(const Parameter &parameter, BindingInfo info);

  void recordPayloadBinding(const Token &name, BindingInfo info);

  void recordPackStoredEntry(SymbolId pack, std::size_t index);
  void
  recordBorrowDependencies(const Expr &expression,
                           std::vector<SemanticLoanDependency> dependencies);
  void recordBorrowDependencySet(const Expr &expression,
                                 SemanticBorrowDependencySet dependencies);
  // Explicitly unknown in this analysis, including when a base snapshot had
  // a fact for the same syntax in a different concrete instance.
  void clearBorrowDependencySet(const Expr &expression);
  void recordCaptureBorrowDependencies(
      const Expr &expression, std::vector<SemanticLoanDependency> dependencies);

  void recordConstexprBranch(const IfStmt &statement,
                             std::optional<bool> thenBranch);

  void
  recordConstexprForExpansion(const ConstexprForStmt &statement,
                              std::optional<ConstexprForExpansion> expansion);
  void recordMacroExpansion(const ExpressionStmt &statement, StmtPtr body,
                            const FunctionDecl &declaration);
  void recordMacroExpansion(const Call &call, StmtPtr body,
                            const FunctionDecl &declaration);
  void recordMacroDeclaration(const Call &call,
                              const FunctionDecl &declaration);
  void recordMacroDefault(const Expr &expression, Token caller);
  void recordMacroIntegerLiteralType(const Expr &expression, SemanticType type);
  void recordDeclarationAttributes(
      const Stmt &declaration,
      std::vector<ResolvedDeclarationAttribute> attributes);

  const Expr &recordExpressionAlias(const Expr &expression,
                                    std::shared_ptr<const Expr> alias,
                                    const Expr *prelude = nullptr);

  void recordStaticAssertResult(const StaticAssertDecl &declaration,
                                StaticAssertResult result);

  void clearBorrowDependencies();

  void record(const StructuredBindingDecl &declaration,
              StructuredBindingInfo info);

  void record(const RangeForStmt &statement, ResolvedRangeIterationInfo info);

  void recordExplicitMove(const VariableDecl &declaration);

  void recordExplicitMove(const Parameter &parameter);

  void record(const FunctionDecl &declaration, FunctionInfo info);
  void bindFunctionDefinition(const FunctionDecl &declaration,
                              const FunctionDecl &definition);

  void record(const Lambda &declaration, LambdaInfo info);
  // Callable type discovery carries no analyzed executable body. Only ID
  // lookup sees these shapes; AST lookup requires ordinary lambda analysis.
  void recordLambdaTypeDiscovery(LambdaInfo info);
  // One of a function that this build does not check, from its record.
  void declareLambda(LambdaInfo info);

  void recordClassType(const ClassDecl &declaration, ClassTypeInfo info);
  void classifySyntaxRecords();

  void
  recordExactClassSpecialization(ClassId primary, ClassId specialization,
                                 std::vector<SemanticType> typeArguments,
                                 std::vector<CompileTimeValue> valueArguments);

  void record(const TypeAliasDecl &declaration, TypeAliasInfo info);

  void recordEnumType(const EnumDecl &declaration, EnumTypeInfo info);

  void recordEnumInstanceType(SemanticType type, EnumTypeInfo info);
  [[nodiscard]] std::vector<SemanticType> recordedEnumInstances() const;

  void record(const QualifiedName &expression, ResolvedEnumeratorInfo info);

  void recordSwitchCase(const Expr &expression, SwitchCaseValue value);

  void recordExhaustiveSwitch(const SwitchStmt &statement);

  void recordConsumedSwitchSubject(const SwitchStmt &statement,
                                   BindingInfo subject);

  void recordPayloadConstruction(const Call &call,
                                 ResolvedPayloadConstructionInfo info);

  void recordPayloadPattern(const Expr &expression,
                            ResolvedPayloadPatternInfo info);

  void record(const Call &call, ResolvedCallInfo info);
  void recordCollection(const ArrayInitializer &initializer,
                        ResolvedCollectionInfo info);
  void recordProtocolConcept(ConceptId id, ProtocolConceptSpelling spelling);
  void recordTryablePropagation(const Unary &propagation,
                                ResolvedTryablePropagationInfo info);
  void recordAwait(const Unary &await, ResolvedAwaitInfo info);

  void recordNativeFunctionConversion(const Expr &expression,
                                      NativeFunctionConversionInfo info);

  void recordFunctionItemSelection(const Expr &expression,
                                   FunctionItemSelectionInfo info);

  // Concrete instance analysis may replace a declaration-time call with a
  // different expression kind. Keep that replacement from falling through
  // to the superseded call record in the base model.
  void suppressInheritedCall(const Call &call);

  void record(const PackFold &fold, ResolvedPackFoldInfo info);

  void recordLambdaCall(const Call &call, ResolvedLambdaCallInfo info);

  void recordDeferredCallableCall(const Call &call,
                                  DeferredCallableCallInfo info);

  void recordCallableRequirement(const FunctionDecl &declaration,
                                 CallableParameterContract requirement);

  void recordCallableForwarding(const FunctionDecl &source,
                                std::size_t sourceParameterIndex,
                                GenericParameterId sourceGenericParameter,
                                SemanticType sourceType,
                                AccessMode sourceAccess, const Call &call,
                                FunctionId target,
                                std::size_t targetParameterIndex);

  void recordOperator(const Expr &expression, ResolvedOperatorInfo info);

  // Concrete instance analysis may replace a declaration-time symbolic
  // operator with a built-in operation. Prevent that expression from falling
  // through to the superseded operator row in the base semantic model.
  void suppressInheritedOperator(const Expr &expression);

  void recordProjectionOperator(const Expr &expression,
                                ResolvedOperatorInfo info);

  void recordContextualConversion(const Expr &expression,
                                  ResolvedOperatorInfo info);

  void forgetContextualConversion(const Expr &expression);

  void recordContextualIntegerOperand(const Expr &expression);

  void record(const ClassDecl &declaration, ClassLifecycleInfo info);

  void record(const Expr &expression, ResolvedConstructionInfo info);

  void recordArrayElementConstruction(const ArrayInitializer &initializer,
                                      ResolvedConstructionInfo info);

  void recordContextualConstruction(const Expr &initializer,
                                    ResolvedConstructionInfo info, Token site);

  void forgetContextualConstruction(const Expr &initializer);

  void record(const ConstructorInitializer &initializer,
              ResolvedConstructorInitializerInfo info);

  void recordResolvedSymbol(const Expr &expression, SymbolId symbol);

  void recordCompilerCapabilityType(const TypeRef &type,
                                    CompilerCapabilityTypeKind kind);

  SymbolId recordSymbol(SymbolRecord symbol);

  void setSymbolDocumentation(SymbolId symbol,
                              std::string documentationMarkdown);

  [[nodiscard]] SymbolId
  symbolForDeclaration(SourceUnitId sourceUnit, const SourceSpan &span,
                       std::string_view generatedName = {},
                       std::uint32_t expansion = 0) const;

  // AST copies made by compile-time expansion. They are referenced by HIR
  // and by instance-analysis deltas, so the model that outlives both owns
  // them.
  void
  adoptExpansionArena(std::vector<StmtPtr> statements,
                      std::vector<std::shared_ptr<const Expr>> expressions);

  void recordOccurrence(SemanticOccurrence occurrence);

  // Occurrences answer editor position queries (hover, definition, semantic
  // tokens) and are consumed only by language queries and the LSP. Symbols
  // stay recorded either way because HIR and the emitter resolve member
  // identity through them. A compile-only consumer disables occurrences so
  // analysis does not build, sort, and retain a table nothing will read.
  void setToolingOccurrencesEnabled(bool enabled);

  void recordCompletion(SemanticCompletionContext context);

  void finalizeOccurrences();
  // One late-demand batch: only the units whose occurrences it extended.
  void finalizeOccurrences(const std::unordered_set<SourceUnitId> &units);
  [[nodiscard]] std::unordered_map<SourceUnitId, std::size_t>
  occurrenceCounts() const;

  void finalizeCallableArguments();
  // One late-demand batch: the calls it recorded and the occurrences of the
  // units it extended.
  void finalizeCallableArguments(const std::unordered_set<const Call *> &calls,
                                 const std::unordered_set<SourceUnitId> &units);

  void finalizeCallableForwardings();

  [[nodiscard]] const FunctionDecl &
  canonicalFunctionDeclaration(const FunctionDecl &declaration) const;

  // A preamble owns the syntax of its checked expressions. Share its
  // immutable facts across resumptions and keep later writes local, including
  // replacements of a prefix fact. Instance-delta lookup remains separate.
  template <typename T> class ExpressionFacts {
    using Table = std::unordered_map<const Expr *, T>;
    std::shared_ptr<const Table> prefix;
    Table local;
    std::size_t replacements = 0;

  public:
    void freeze() {
      if (!prefix && !local.empty()) {
        auto frozen = std::make_shared<Table>();
        frozen->swap(local);
        prefix = std::move(frozen);
      }
    }
    void clear() {
      prefix.reset();
      local.clear();
      replacements = 0;
    }
    const T *lookup(const Expr *key) const {
      if (const auto it = local.find(key); it != local.end())
        return &it->second;
      if (prefix) {
        if (const auto it = prefix->find(key); it != prefix->end())
          return &it->second;
      }
      return nullptr;
    }
    std::size_t size() const {
      return local.size() + (prefix ? prefix->size() : 0) - replacements;
    }
    void record(const Expr *key, T value) {
      if (local.insert_or_assign(key, std::move(value)).second && prefix &&
          prefix->contains(key))
        ++replacements;
    }
  };

  // Only the visitor that observed an assignment owns its AST evidence.
  // Worker copies and preamble copies must start with no observations.
  struct RequestStores {
    std::unordered_map<const Expr *, ProjectedStoreObservation> rows;
    RequestStores() = default;
    RequestStores(const RequestStores &) {}
    RequestStores &operator=(const RequestStores &other) {
      if (this != &other)
        rows.clear();
      return *this;
    }
    RequestStores(RequestStores &&) = default;
    RequestStores &operator=(RequestStores &&) = default;
  } projectedStores_;
  ExpressionFacts<ExpressionInfo> expressions;
  std::unordered_map<const Stmt *, std::vector<SemanticFullExpression>>
      statementFullExpressions;
  std::unordered_map<const ConstructorInitializer *,
                     std::vector<SemanticFullExpression>>
      constructorFullExpressions;
  std::vector<SemanticFullExpression> fullExpressionOrder;
  SemanticAnalysisSeal semanticAnalysisSeal;
  ExpressionFacts<ConstantValue> constants;
  std::unordered_map<const Expr *, ImmediateInvocationInfo>
      immediateInvocations;
  struct ImmediateVoidCompletion {
    const Expr *expression = nullptr;
    FunctionId function = 0;
  };
  std::unordered_map<const ExpressionStmt *, ImmediateVoidCompletion>
      immediateVoidCompletions;
  std::unordered_map<const Expr *, UnsafeOperationKind> unsafeOperations;
  std::unordered_map<const Expr *, bool> vouchedForeignCalls;
  std::unordered_map<const Expr *, DefinedFailureOperation> definedFailures;
  std::unordered_map<const Expr *, CallerLocationOrigin> callerLocations;
  ProgramInitializationPlan programInitialization;
  ProgramInitializationPlan threadLocalInitialization;
  std::optional<HostedProgramEntryPlan> hostedProgramEntry;
  ProgramKind programKind_ = ProgramKind::Executable;
  std::optional<SemanticEmbeddingPlan> embeddingPlan_;
  std::unordered_set<const Expr *> programConstantSubstitutions;
  std::unordered_map<const Expr *, DeclarationQuery> declarationQueries;
  ExpressionFacts<PlaceKey> places;
  ExpressionFacts<OwnershipEvent> ownershipEvents;
  std::unordered_map<const Expr *, ImplicitReturnMoveInfo> implicitReturnMoves;
  std::unordered_map<SymbolId, LambdaCaptureMode> lambdaCaptureModes;
  std::vector<const Expr *> ownershipEventOrder;
  std::unordered_map<const Expr *, std::size_t> placeSelections;
  std::unordered_map<const TypeRef *, CompilerCapabilityTypeKind>
      compilerCapabilityTypes;
  std::unordered_map<const ArrayExtentExpr *, CompileTimeValue> arrayExtents;
  std::unordered_map<const VariableDecl *, BindingInfo> variableBindings;
  std::unordered_map<const Parameter *, BindingInfo> parameterBindings;
  std::unordered_map<const Token *, BindingInfo> payloadBindings;
  std::vector<std::pair<SymbolId, std::size_t>> packStoredEntries;
  std::unordered_map<const Expr *, std::optional<SemanticBorrowDependencySet>>
      expressionBorrowDependencies;
  std::unordered_map<const Expr *, std::vector<SemanticLoanDependency>>
      captureBorrowDependencies;
  // nullopt is an explicitly deferred primary selection, not a false branch.
  std::unordered_map<const IfStmt *, std::optional<bool>> constexprBranches;
  std::unordered_map<const ConstexprForStmt *,
                     std::optional<ConstexprForExpansion>>
      constexprForExpansions;
  // Each concrete function instance owns its checked, specialized body.
  std::unordered_map<const FunctionDecl *, std::shared_ptr<BlockStmt>>
      reflectedBodies;
  // Whatever owns made syntax, here or below, belongs in madeSyntax().
  std::unordered_map<const ExpressionStmt *, StmtPtr> macroExpansions;
  std::unordered_map<const Call *, StmtPtr> macroValueExpansions;
  std::unordered_map<const Call *, const FunctionDecl *> macroValueDeclarations;
  std::unordered_map<const ExpressionStmt *, const FunctionDecl *>
      macroDeclarations;
  std::unordered_map<const Expr *, Token> macroDefaults;
  std::unordered_map<const Expr *, SemanticType> macroIntegerLiteralTypes;
  std::unordered_map<const Stmt *, std::vector<ResolvedDeclarationAttribute>>
      declarationAttributes;
  struct ExpressionAlias {
    std::shared_ptr<const Expr> expression;
    const Expr *prelude = nullptr;
  };
  std::unordered_map<const Expr *, ExpressionAlias> expressionAliases;
  std::vector<StmtPtr> expansionArena;
  std::vector<std::shared_ptr<const Expr>> expressionArena;
  std::unordered_map<const StaticAssertDecl *, StaticAssertResult>
      staticAssertResults;
  std::unordered_map<const StructuredBindingDecl *, StructuredBindingInfo>
      structuredBindings;
  std::unordered_map<const RangeForStmt *, ResolvedRangeIterationInfo>
      rangeIterations;
  std::unordered_map<const FunctionDecl *, FunctionInfo> functions;
  std::unordered_map<const FunctionDecl *, const FunctionDecl *>
      functionDeclarations;
  std::unordered_map<FunctionId, const FunctionDecl *> functionsById;
  std::unordered_map<const Lambda *, LambdaInfo> lambdas;
  std::unordered_map<LambdaId, const Lambda *> lambdasById;
  std::unordered_map<LambdaId, LambdaInfo> lambdaTypeDiscoveries;
  std::unordered_map<const ClassDecl *, ClassTypeInfo> classTypes;
  std::unordered_map<ClassId, const ClassDecl *> classTypesById;
  struct ExactClassSpecializationRecord {
    ClassId primary = 0;
    ClassId specialization = 0;
    std::vector<SemanticType> typeArguments;
    std::vector<CompileTimeValue> valueArguments;
  };
  std::vector<ExactClassSpecializationRecord> exactClassSpecializations;
  std::unordered_map<const TypeAliasDecl *, TypeAliasInfo> typeAliases;
  std::unordered_map<const EnumDecl *, EnumTypeInfo> enumTypes;
  std::vector<std::pair<SemanticType, EnumTypeInfo>> enumInstanceTypes;
  std::unordered_map<EnumId, const EnumDecl *> enumTypesById;
  std::unordered_map<const QualifiedName *, ResolvedEnumeratorInfo> enumerators;
  std::unordered_map<const Expr *, SwitchCaseValue> switchCases;
  std::unordered_set<const SwitchStmt *> exhaustiveSwitches;
  std::unordered_map<const SwitchStmt *, BindingInfo> consumedSwitchSubjects;
  std::unordered_map<const Call *, ResolvedPayloadConstructionInfo>
      payloadConstructions;
  std::unordered_map<const Expr *, ResolvedPayloadPatternInfo> payloadPatterns;
  std::unordered_map<const Call *, ResolvedCallInfo> calls;
  std::unordered_map<const Expr *, RawReferenceAssertionInfo>
      rawReferenceAssertions;
  std::unordered_map<const Expr *, NativeFunctionConversionInfo>
      nativeFunctionConversions;
  std::unordered_map<const Expr *, FunctionItemSelectionInfo>
      functionItemSelections;
  std::unordered_set<const Call *> suppressedInheritedCalls;
  std::unordered_map<const PackFold *, ResolvedPackFoldInfo> packFolds;
  std::unordered_map<const Call *, ResolvedLambdaCallInfo> lambdaCalls;
  std::unordered_map<const Call *, DeferredCallableCallInfo>
      deferredCallableCalls;
  std::vector<PendingCallableForwarding> pendingCallableForwardings;
  std::unordered_map<const Expr *, ResolvedOperatorInfo> operators;
  std::unordered_set<const Expr *> suppressedInheritedOperators;
  std::unordered_map<const Expr *, ResolvedOperatorInfo> projectionOperators;
  std::unordered_map<const Expr *, ResolvedOperatorInfo> contextualConversions;
  std::unordered_set<const Expr *> contextualIntegerOperands;
  std::unordered_map<const ClassDecl *, ClassLifecycleInfo> classLifecycles;
  // Keep identities, never pointers into a lifecycle's replaceable vectors.
  // A copied model must return its own concrete constructor facts.
  std::unordered_map<const ConstructorDecl *, const ClassDecl *>
      constructorOwners;
  mutable bool nativeObjectLayout_ = false;
  std::unordered_map<const VariableDecl *, std::shared_ptr<const ExprPtr>>
      implicitFieldInitializers;
  std::unordered_map<const Expr *, ResolvedConstructionInfo> constructions;
  std::unordered_map<const ArrayInitializer *, ResolvedCollectionInfo>
      collections;
  std::unordered_map<ConceptId, ProtocolConceptSpelling> protocolConcepts;
  std::unordered_map<const Unary *, ResolvedTryablePropagationInfo>
      tryablePropagations;
  std::unordered_map<const Unary *, ResolvedAwaitInfo> awaits;
  std::unordered_map<const ArrayInitializer *, ResolvedConstructionInfo>
      arrayElementConstructions;
  std::unordered_map<const Expr *, ResolvedConstructionInfo>
      contextualConstructions;
  std::unordered_map<const Expr *, Token> contextualConstructionSites;
  struct EmptyReturnConstruction {
    ResolvedConstructionInfo construction;
    bool unsafeConstruction = false;
    bool immediateRequired = false;
    std::optional<ConstantValue> immediateValue;
  };
  std::unordered_map<const ReturnStmt *, EmptyReturnConstruction>
      emptyReturnConstructions;
  std::unordered_map<const ConstructorInitializer *,
                     ResolvedConstructorInitializerInfo>
      constructorInitializers;
  std::unordered_map<const Expr *, SymbolId> resolvedSymbols;
  SemanticDatabase semanticDatabase;
  std::optional<SemanticCompletionContext> completion;
  SourceDebugProfile sourceDebugProfile_ = SourceDebugProfile::None;
  SourceDebugRecord<SemanticSourceDebugModelTables> sourceDebug_;
  ExecutionProfile executionProfile_ = ExecutionProfile::SingleThreaded;
  std::size_t placeSnapshot_ = 0;
  bool speculativeDelta = false;
  // Instance-delta base; see beginInstanceDelta.
  const SemanticModel *base = nullptr;
  std::unordered_set<const FunctionDecl *> analyzedFunctionBodies;
  std::unordered_map<const FunctionDecl *, std::optional<std::size_t>>
      signatureBodies;
  std::set<std::pair<std::string, std::size_t>> checkedLifecycles;
  std::unordered_set<const DestructorDecl *> omittedDestructorBodies;
  std::unordered_map<SymbolId, const FunctionDecl *> preambleRecoveryLocals;
  std::map<SymbolId, DeclaredStatic> recordedStatics;
  std::map<SymbolId, std::string> staticOwners;
  BodyAsks bodyAsks_;
  mutable std::unordered_set<FunctionId> *functionDemandSink = nullptr;
  mutable const LentFunction *lentFunction = nullptr;
  bool baseDemandSilenced = false;
  // findFunction, recording a demand only if `demand`.
  [[nodiscard]] const FunctionInfo *
  lookupFunction(const FunctionDecl &declaration, bool demand) const;
  [[nodiscard]] const FunctionInfo *lookupFunction(FunctionId id,
                                                   bool demand) const;
  std::unordered_set<const Call *> *callJournal = nullptr;
  struct InstanceReuseJournal {
    std::unordered_set<LambdaId> lambdas;
    std::unordered_set<const VariableDecl *> sharedAnchors;
    bool baseSyntheticSyntax = false;
  };
  mutable std::optional<InstanceReuseJournal> reuseJournal;
  std::vector<std::pair<LambdaId, const Lambda *>> frozenBaseLambdas;
  std::vector<std::pair<const VariableDecl *, std::shared_ptr<const ExprPtr>>>
      frozenBaseAnchors;
  // Fields whose implicit initializer anchor outlives this snapshot.
  std::unordered_set<const VariableDecl *> sharedImplicitFieldInitializers;
  // Synthesized syntax shared across snapshots; see markSyntheticSyntaxStable.
  std::unordered_set<const void *> stableSyntheticSyntax;
  [[nodiscard]] const std::shared_ptr<const ExprPtr> *
  findImplicitFieldInitializer(const VariableDecl &field,
                               bool *shared = nullptr) const;
};

class SemanticTypePrinter {
public:
  using GenericParameterLookup =
      std::function<const GenericParameterInfo *(GenericParameterId)>;
  // Rewrites the qualified name of one printed class or enum type.
  using NominalDecorator =
      std::function<std::string(const SemanticType &, std::string)>;
  explicit SemanticTypePrinter(const SemanticModel &semantics,
                               const NominalDecorator *decorator = nullptr);

  [[nodiscard]] std::string print(const SemanticType &type) const;
  // Registration may supply declaration-owned parameters not yet published
  // in the completed model. The lookup only supplies spelling and is not kept.
  [[nodiscard]] std::string print(const SemanticType &type,
                                  const GenericParameterLookup &lookup) const;

private:
  const SemanticModel &semantics;
  const NominalDecorator *decorator;
};

struct SemanticInstanceAnalysis {
  SemanticModel model;
  std::vector<SemanticDiagnostic> diagnostics;

  [[nodiscard]] bool valid() const { return !hasErrorDiagnostics(diagnostics); }
};

// Shared semantic substitution kernel. Consumers preserve declaration-bound
// parameter identities; an optional semantic catalog resolves exact nominal
// specializations after substitution, including nested type arguments.
[[nodiscard]] SemanticType
substituteSemanticType(const SemanticType &type,
                       const GenericSubstitution &substitution,
                       const SemanticModel *model = nullptr);

} // namespace lang
