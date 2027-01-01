#pragma once

#include "gti/ast.h"
#include "gti/class_type_index.h"
#include "gti/concurrency.h"
#include "gti/diagnostic.h"
#include "gti/hir_instance_index.h"
#include "gti/implementation_facts.h"
#include "gti/optional_payload.h"
#include "gti/region_relations.h"
#include "gti/semantic_model.h"
#include "gti/target.h"
#include <map>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {
namespace mir_detail {
struct StagedProgramIdentity;
}

class SemanticInstanceProvider;

using HirValueId = std::size_t;
using HirBindingId = std::size_t;
using HirStatementId = std::size_t;
using HirClassInstanceId = std::size_t;
using HirFunctionInstanceId = std::size_t;
using HirConstructorInstanceId = std::size_t;
using HirDestructorInstanceId = std::size_t;
using HirLambdaId = std::size_t;
using HirFullExpressionId = std::size_t;
using HirDropObligationId = std::size_t;
using HirNativeCallbackAdapterId = std::size_t;
using HirThreadTaskAdapterId = std::size_t;

enum class HirDropObligationKind {
  Binding,
  Value,
};

struct HirDropType {
  SemanticType type = SemanticType::Unknown;
  std::optional<HirClassInstanceId> classInstance;
  std::optional<HirLambdaId> lambdaInstance;
  std::optional<HirDestructorInstanceId> destructor;
  bool requiresActiveCleanup = false;
};

struct HirDropObligation {
  HirDropObligationId id = 0;
  std::size_t constructionOrder = 0;
  HirDropObligationKind kind = HirDropObligationKind::Value;
  HirBindingId binding = 0;
  // Concrete pack bindings retain one lexical obligation per owning element.
  std::optional<std::size_t> packElement;
  HirValueId value = 0;
  HirFullExpressionId fullExpression = 0;
  HirDropType dropType;
  bool initiallyActive = false;
};

struct HirFullExpression {
  HirFullExpressionId id = 0;
  HirStatementId statement = 0;
  std::size_t constructorInitializer = 0;
  std::vector<HirValueId> roots;
};

enum class HirValueKind {
  Assignment,
  ArrayInitializer,
  Binary,
  Call,
  Conditional,
  ScopedResult,
  Move,
  NativeCallback,
  FunctionItem,
  Conversion,
  DirectInitializer,
  DereferenceSet,
  PlaceSet,
  Propagation,
  MemberAccess,
  Grouping,
  Index,
  IndexSet,
  Lambda,
  LayoutQuery,
  Literal,
  Logical,
  PackFold,
  // A read-only place selected from one exact concrete parameter pack.
  // This is a typed expansion projection, not source-level pack indexing.
  PackElement,
  PackExpansion,
  PayloadConstruction,
  PayloadExtraction,
  Postfix,
  QualifiedName,
  This,
  MemberSet,
  Unary,
  Variable,
  // Prefix `await` (draft RFC 0015); its steps are in `HirValue::await`.
  Await,
  // The current async frame's waker, the await_suspend argument. Only an
  // await plan in an async instance references one.
  AsyncCurrentWaker,
};

enum class HirStatementKind {
  Block,
  CompileTimeBranch,
  DoWhile,
  Empty,
  Expression,
  For,
  RangeFor,
  If,
  Break,
  Continue,
  Return,
  Switch,
  StructuredBinding,
  Variable,
  While,
};

struct HirBinding {
  HirBindingId id = 0;
  const VariableDecl *variable = nullptr;
  const Parameter *parameter = nullptr;
  const Token *payloadPattern = nullptr;
  const StructuredBindingDecl *structuredSource = nullptr;
  // The hidden owner of a consumed payload-enum switch subject. It holds the
  // enum from the end of the subject's full expression to the selected arm's
  // entry, where the arm's by-value bindings take its fields or it is dropped.
  const SwitchStmt *switchSubject = nullptr;
  BindingInfo info;
  std::optional<HirDropObligationId> dropObligation;
};

enum class HirCallInputKind {
  Value,
  CopyValue,
  MoveValue,
  ReadBorrow,
  MutableBorrow,
  ReadTemporaryBorrow,
  MutableTemporaryBorrow,
  // An exact fresh borrowed-state carrier moved into one ordinary call or
  // constructor parameter. This is not an escaping transfer: MIR verifies
  // the producer, retained owner loan, lifetime slot, and unique consumer.
  MoveBorrowedTemporary,
  // Once access to an owned field of consuming this; cleanup stays in this.
  RetainedReceiver,
};

struct HirCallReceiver {
  HirValueId value = 0;
  HirCallInputKind kind = HirCallInputKind::Value;
  SemanticType type = SemanticType::Unknown;
};

struct HirCallArgument {
  std::size_t parameterIndex = 0;
  HirValueId value = 0;
  SemanticType parameterType = SemanticType::Unknown;
  HirCallInputKind kind = HirCallInputKind::Value;
  bool defaultArgument = false;
};

struct HirCallPlan {
  std::optional<HirCallReceiver> receiver;
  std::vector<HirCallArgument> arguments;
  // Only a reordered designated constructor has a non-identity schedule.
  // The arguments themselves remain indexed by the constructor signature.
  std::vector<std::size_t> designatedOrder;
};

struct HirPackFoldElement {
  SemanticType elementType = SemanticType::Unknown;
  HirFunctionInstanceId functionTarget = 0;
  std::vector<SemanticType> parameterTypes;
  HirValueId call = 0;
};

struct HirPackExpansionElement {
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits;
  HirCallInputKind kind = HirCallInputKind::Value;
};

// Prefix `?` through `std::tryable`. Every step is an ordinary call of the
// selected conformance block's function, in the operand's full expression.
// `test` borrows the operand; `output` and `residual` each consume it on
// their own path. A temporary is consumed in place, an explicitly moved place
// through a move of that place (`movedPlace`), and a named place by copy.
// `residualReturn` constructs the enclosing return value from the residual;
// zero means the residual is that value itself.
//
// `exitWaits` runs on the residual path of an async function after the `?`
// expression's temporaries end and before its scopes are left (RFC 0015 Q4):
// first one await_cancel call per task binding semantics selected, then one
// source-less await of each binding's move, both in that reverse declaration
// order. Each is the root of its own full expression, so an await's result
// is destroyed at once. They are not operands of the propagation.
struct HirPropagationPlan {
  HirValueId operand = 0;
  HirValueId movedPlace = 0;
  HirValueId test = 0;
  HirValueId output = 0;
  HirValueId residual = 0;
  HirValueId residualReturn = 0;
  bool consumesOperand = false;
  std::vector<HirValueId> exitWaits;
};

// Prefix `await` through `std::awaitable` (draft RFC 0015). The operand is
// owned by the await: a temporary in place, or a named local through its move
// (`movedPlace`). `suspend` borrows it with the frame's `waker` and reports
// whether the frame must suspend; `resume` consumes it with the frame's
// `resumeWaker`, a second read of the frame's identity on the join path, and
// is the await's result. Both are ordinary calls of the selected block.
struct HirAwaitPlan {
  HirValueId operand = 0;
  HirValueId movedPlace = 0;
  HirValueId waker = 0;
  HirValueId suspend = 0;
  HirValueId resumeWaker = 0;
  HirValueId resume = 0;
  // Where a failure report says the frame waits: the `await`, or the `?`
  // whose exit generated this wait.
  CallerLocationOrigin location;
};

// An owned observation for the incremental caller index. The AST for a
// concrete generic instance may be gone by the time the driver saves HIR.
struct HirWrittenUse {
  std::string lexeme;
  TokenSourceName source;
  std::size_t position = 0;
  std::size_t callPosition = 0;
  int callLine = 0;
  bool functionItemParameter = false;
};

struct HirValue {
  HirValueId id = 0;
  HirValueKind kind = HirValueKind::Literal;
  const Expr *source = nullptr;
  OptionalPayload<HirWrittenUse> writtenUse;
  ExpressionInfo info;
  UnsafeOperationKind unsafeOperation = UnsafeOperationKind::None;
  // See SemanticModel::vouchedForeignCall.
  bool vouchedForeignCall = false;
  SymbolId symbol = 0;
  std::vector<HirValueId> operands;
  // A semantic result region executes statements at this expression's
  // position. Its returns publish this value, not the enclosing function.
  std::optional<HirStatementId> regionBody;
  // Caller-expanded declaration defaults, in exact operand-suffix order.
  // Retained even when a concrete pack prevents a fixed-arity call plan.
  std::vector<HirValueId> defaultArguments;
  std::vector<SemanticType> parameterTypes;
  std::optional<TokenKind> operation;
  std::optional<Literal> literal;
  std::optional<ConstantValue> constant;
  bool programConstantSubstitution = false;
  OptionalPayload<DeclarationQuery> declarationQuery;
  IntrinsicKind intrinsic = IntrinsicKind::None;
  OptionalPayload<SemanticIntrinsicCallContractProof>
      intrinsicCallContractProof;
  // A runtime representation query names a type, never an object or loan.
  OptionalPayload<SemanticType> objectLayoutType;
  // Checked source control-flow contracts, retained independently of the
  // backend's private status-returning failure convention.
  bool neverReturns = false;
  std::shared_ptr<const SemanticNoNormalBorrowResultProof>
      noNormalBorrowResultProof;
  bool tracksCaller = false;
  std::optional<CallerLocationOrigin> callerLocation;
  OptionalPayload<SemanticCallerLocationProof> callerLocationProof;
  OptionalPayload<SourceLocationLiteral> sourceLocation;
  SynchronizationOperation synchronization;
  DefinedFailureOperation definedFailure;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowArgument = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  // Exact argument origins retained for composed owner-dependent values.
  std::vector<std::size_t> borrowArguments;
  std::vector<BorrowedFieldOrigin> borrowFields;
  // The borrow facts above are this construction's dynamic text arguments
  // published into direct text fields, not its constructor's summary.
  bool dependentTextPublication = false;
  // A call analyzed while its callee's text relays were still being derived
  // (recursion): each of its text arguments must be ownerless (L-OWN-02).
  bool provisionalTextRelays = false;
  bool restoresReferenceResult = false;
  std::vector<RestoredBorrowField> restoredBorrowFields;
  std::optional<BorrowOriginPlace> borrowPlace;
  // Presence is part of the proof: an empty complete set differs from missing
  // semantic evidence. Origin places are body-qualified; structural paths are
  // declaration identities and must not be retagged.
  std::optional<SemanticBorrowDependencySet> borrowDependencies;
  // Exact closure-construction inputs, consumed by its existing checked loan
  // producer; not a complete result dependency set.
  std::vector<SemanticLoanDependency> captureBorrowDependencies;
  bool storedReferenceAccess = false;
  bool retainedReceiverProjection = false;
  std::optional<HirValueId> retainedReceiverOwner;
  CallDispatch dispatch = CallDispatch::Static;
  SemanticType dispatchOwner = SemanticType::Unknown;
  std::optional<HirValueId> receiver;
  OptionalPayload<HirCallPlan> callPlan;
  OptionalPayload<HirPropagationPlan> propagation;
  OptionalPayload<HirAwaitPlan> await;
  // Evaluations that must complete in order before this value begins, such
  // as a comma's left operand. Their results are discarded; they share the
  // enclosing full-expression lifetime, not a nested scope.
  std::vector<HirValueId> sequencedInputs;
  SymbolId packFoldSymbol = 0;
  GenericParameterId packFoldParameter = 0;
  FunctionId packFoldFunction = 0;
  std::size_t packFoldArgument = 0;
  std::vector<HirPackFoldElement> packFoldElements;
  std::optional<std::size_t> packElement;
  std::vector<HirPackExpansionElement> packExpansionElements;
  std::optional<HirFunctionInstanceId> functionTarget;
  std::optional<HirFunctionInstanceId> functionPointerFunctionTarget;
  std::optional<HirLambdaId> functionPointerLambdaTarget;
  OptionalPayload<SemanticType> nativeCalleeType;
  std::optional<HirNativeCallbackAdapterId> nativeCallbackAdapter;
  std::optional<HirThreadTaskAdapterId> threadTaskAdapter;
  std::vector<HirThreadTaskAdapterId> scopedThreadTasks;
  std::optional<HirConstructorInstanceId> constructorTarget;
  ConstructorKind constructorKind = ConstructorKind::Ordinary;
  // Semantics resolved a full-field construction; stage all inputs before
  // publishing fields, with ordinary constructor argument failure cleanup.
  bool designatedConstruction = false;
  std::optional<HirLambdaId> lambdaTarget;
  std::vector<CallableArgumentBoundary> callableArguments;
  std::optional<CallableBoundary> callableBoundary;
  std::optional<CallableInvocationCapability> callableInvocation;
  std::optional<EnumId> enumOwner;
  std::optional<EnumConstant> enumValue;
  std::optional<std::size_t> enumVariant;
  std::optional<std::size_t> payloadIndex;
  std::optional<PayloadExtractionKind> payloadExtractionKind;
  std::optional<PlaceKey> place;
  OptionalPayload<OwnershipEvent> ownership;
  HirFullExpressionId fullExpression = 0;
  std::optional<HirDropObligationId> dropObligation;
};

struct HirSwitchLabel {
  const SwitchLabel *source = nullptr;
  bool isDefault = false;
  std::optional<HirValueId> value;
  std::optional<SwitchCaseValue> constant;
};

struct HirSwitchArm {
  std::vector<HirSwitchLabel> labels;
  struct PayloadBinding {
    HirBindingId binding = 0;
    HirValueId value = 0;
  };
  std::vector<PayloadBinding> payloadBindings;
  std::vector<HirStatementId> statements;
};

enum class HirStructuredBindingProjectionKind {
  Field,
  ArrayElement,
};

struct HirStructuredBindingElement {
  HirBindingId binding = 0;
  HirStructuredBindingProjectionKind projection =
      HirStructuredBindingProjectionKind::Field;
  SymbolId field = 0;
  std::optional<HirValueId> index;
};

struct HirRangeIteration {
  std::shared_ptr<const RangeForStmt> consumingLowering;
  RangeIterationStrategy strategy = RangeIterationStrategy::Structural;
  SemanticType rangeType = SemanticType::Unknown;
  SemanticType iteratorType = SemanticType::Unknown;
  SemanticType sentinelType = SemanticType::Unknown;
  SemanticType elementType = SemanticType::Unknown;
  AccessMode elementAccess = AccessMode::ReadOnly;
  HirBindingId owner = 0;
  HirBindingId rangeCarrier = 0;
  HirBindingId iterator = 0;
  HirBindingId sentinel = 0;
  HirBindingId element = 0;
  HirBindingId elementOwner = 0;
  HirStatementId elementOwnerStatement = 0;
  HirValueId source = 0;
  HirValueId begin = 0;
  HirValueId end = 0;
  HirValueId comparison = 0;
  HirValueId elementAccessValue = 0;
  HirValueId increment = 0;
  HirStatementId coreLoop = 0;
  FunctionId beginFunction = 0;
  FunctionId endFunction = 0;
  FunctionId compareFunction = 0;
  FunctionId dereferenceFunction = 0;
  FunctionId incrementFunction = 0;
  std::uint64_t arrayLength = 0;
  bool ownsRangeTemporary = false;
  bool nonBorrowingEndpoint = false;
  bool materializesElementValue = false;
  bool elementBorrowsCursorRegions = false;
  bool disjointElements = false;

  friend bool operator==(const HirRangeIteration &,
                         const HirRangeIteration &) = default;
};

struct HirStatement {
  HirStatementId id = 0;
  HirStatementKind kind = HirStatementKind::Empty;
  const Stmt *source = nullptr;
  bool unsafeBlock = false;
  std::optional<HirBindingId> binding;
  std::optional<HirValueId> value;
  HirValueId resultRegion = 0;
  std::optional<HirValueId> condition;
  std::optional<HirValueId> increment;
  std::optional<HirStatementId> initializer;
  std::optional<HirStatementId> body;
  std::optional<HirStatementId> elseBranch;
  std::vector<HirStatementId> statements;
  std::vector<HirSwitchArm> switchArms;
  bool exhaustiveSwitch = false;
  bool conditionalPattern = false;
  std::vector<HirStructuredBindingElement> structuredBindings;
  std::shared_ptr<const HirRangeIteration> rangeIteration;
};

// Non-executing source wrappers share their producer's value and lifetime.
// Keep their exact source/type witness rather than inventing an Identity value
// with a second object/drop obligation.
struct HirDirectInitialization {
  const Expr *source = nullptr;
  const Expr *producer = nullptr;
  HirValueId value = 0;
  SemanticType type = SemanticType::Unknown;
  // Source-bound selected construction from the concrete semantic model.
  // Grouping needs no construction proof; ordinary invocation cannot get one.
  std::optional<SemanticDirectInitializationProof> constructionProof;
};

// A declaration initializer whose own type differs from its declared class
// type, consumed by the constructor semantics selected for it. `value` is that
// source-less construction; its first operand is the initializer's own value.
struct HirContextualConstruction {
  const Expr *source = nullptr;
  HirValueId value = 0;
  std::optional<SemanticContextualConstructionProof> constructionProof;
};

struct HirEmptyReturnConstruction {
  const ReturnStmt *source = nullptr;
  HirValueId value = 0;
  std::optional<SemanticEmptyReturnConstructionProof> constructionProof;
};

struct HirImmediateVoidCompletion {
  const ExpressionStmt *source = nullptr;
  std::optional<SemanticImmediateVoidCompletionProof> completionProof;
};

struct HirSourceLocal {
  SourceLocalId id = 0;
  SourceScopeId scope = 0;
  HirBindingId binding = 0;
  SymbolId symbol = 0;
  SemanticType type = SemanticType::Unknown;
  std::string name;
  SourceSpan declaration;
  bool parameter = false;
  bool receiver = false;

  friend bool operator==(const HirSourceLocal &,
                         const HirSourceLocal &) = default;
};

struct HirInitializerSourceDebug {
  std::size_t id = 0;
  const VariableDecl *declaration = nullptr;
  std::vector<HirValueId> roots;
  std::vector<HirSourceLocal> locals;
  std::vector<SourceDebugAnchor> statements;
  std::vector<SourceDebugAnchor> values;

  [[nodiscard]] const SemanticSourceDebugTables &sourceFacts() const {
    return acceptedSource_;
  }

private:
  friend class HirLowerer;
  SemanticSourceDebugTables acceptedSource_;
};

struct HirSourceDebugTables {
  PlaceDomain domain;
  std::vector<HirSourceLocal> locals;
  std::vector<SourceDebugAnchor> statements;
  std::vector<SourceDebugAnchor> values;
  // Region-local IDs are qualified by the deterministic region ID. MIR
  // flattens them only after verifying the exact initializer roots.
  std::vector<HirInitializerSourceDebug> initializers;

  [[nodiscard]] const SemanticSourceDebugTables &sourceFacts() const {
    return acceptedSource_;
  }

private:
  friend class HirLowerer;
  // Exact accepted concrete semantic facts, copied before the temporary
  // instance model is released. Public HIR rows cannot rewrite this witness.
  SemanticSourceDebugTables acceptedSource_;
};

struct HirBody {
  PlaceDomain placeDomain;
  SourceDebugRecord<HirSourceDebugTables> sourceDebug;
  std::vector<HirBinding> bindings;
  std::vector<HirFullExpression> fullExpressions;
  std::vector<HirDropObligation> dropObligations;
  std::vector<HirValue> values;
  std::vector<HirDirectInitialization> directInitializations;
  std::vector<HirContextualConstruction> contextualConstructions;
  std::vector<HirEmptyReturnConstruction> emptyReturnConstructions;
  std::vector<HirImmediateVoidCompletion> immediateVoidCompletions;
  // Source expressions that semantics aliased to another expression (a
  // reflected field access and the projection it denotes): the source shares
  // the aliased expression's value without a value of its own.
  struct SourceAlias {
    const Expr *source = nullptr;
    HirValueId value = 0;
  };
  std::vector<SourceAlias> sourceAliases;
  std::vector<HirStatement> statements;
  std::vector<HirStatementId> roots;

  [[nodiscard]] const HirValue *findValue(HirValueId id) const;

  [[nodiscard]] const HirValue *valueForSource(const Expr &source) const;

  // The value a declaration initializer supplies to its binding or field:
  // its contextual construction when one consumes it, else its own value.
  [[nodiscard]] const HirValue *
  initializerValueForSource(const Expr &source) const;

  [[nodiscard]] const HirStatement *findStatement(HirStatementId id) const;

  [[nodiscard]] const HirDropObligation *
  findDropObligation(HirDropObligationId id) const {
    return id == 0 || id > dropObligations.size() ? nullptr
                                                  : &dropObligations[id - 1];
  }
};

// One declaration with independent storage and initialization in each attached
// thread. The initializer is executable HIR, separate from eager program
// initialization, and returns the exact stored value into its lifetime slot.
struct HirThreadLocalStorage {
  SymbolId symbol = 0;
  SourceUnitId sourceUnit = 0;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits;
  AccessMode access = AccessMode::ReadOnly;
  const VariableDecl *source = nullptr;
  bool requiresActiveCleanup = false;
  std::optional<Literal> dataInitializer;
  DefinedFailureOperation ensureFailure;
  HirBody initializer;
};

// Exact executable inventory reached from initializer values, including only
// statement subgraphs entered through ScopedResult values. Shared by HIR
// verification and lowering of program-storage initialization schedules.
struct HirInitializerReachability {
  bool complete = true;
  std::unordered_set<HirValueId> values;
  std::unordered_set<HirStatementId> statements;
  std::unordered_set<HirBindingId> bindings;
};

[[nodiscard]] HirInitializerReachability
hirInitializerReachability(const HirBody &body,
                           const std::vector<HirValueId> &roots);
// Independent root groups share one immutable body index, avoiding a full
// module-inventory rebuild for every program-storage initializer.
[[nodiscard]] std::vector<HirInitializerReachability>
hirInitializerReachabilityBatch(
    const HirBody &body,
    const std::vector<std::vector<HirValueId>> &rootGroups);

struct HirLambda {
  HirLambdaId id = 0;
  // Secondary signatures use the lexical closure's one capture environment.
  std::optional<HirLambdaId> environment;
  LambdaId declaration = 0;
  const Lambda *source = nullptr;
  SemanticType type = SemanticType::Unknown;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  std::vector<HirBindingId> parameterBindings;
  std::vector<LambdaCaptureInfo> captures;
  CallableInvocationCapability capability = CallableInvocationCapability::Read;
  std::vector<bool> captureRequiresActiveCleanup;
  SemanticTypeTraits traits{};
  // Semantics' structural decision: the environment keeps a borrow until it
  // is destroyed only when a capture is itself such a carrier.
  bool lifecycleBoundBorrowCarrier = false;
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  std::size_t returnBorrowParameter = 0;
  AccessMode returnBorrowAccess = AccessMode::ReadOnly;
  // An async lambda (RFC 0015 question 12). `returnType` is the call's
  // std::task<T>, whose loans are the closure (origin Receiver) and
  // `returnBorrowParameters`; the body returns asyncResultType = T.
  bool async = false;
  SemanticType asyncResultType = SemanticType::Unknown;
  std::optional<HirFunctionInstanceId> asyncCompletionTarget;
  std::vector<std::size_t> returnBorrowParameters;
  HirBody body;
  // The application's previous build checked and compiled the same lambda.
  bool bodyOmitted = false;
  // A digest of its code, wherever that is written. See `LambdaNames`.
  std::uint64_t code = 0;
};

struct HirEnumerator {
  const EnumeratorDecl *source = nullptr;
  EnumConstant value;
  std::size_t variantIndex = 0;
  std::vector<SemanticType> payloadTypes;
  std::vector<SymbolId> payloadSymbols;
  std::vector<bool> payloadRequiresActiveCleanup;
  // By payload: written `std::string_view<static>` (L-OWN-02).
  std::vector<bool> payloadStaticText;
};

struct HirEnum {
  EnumId declaration = 0;
  SemanticType type = SemanticType::Unknown;
  SourceUnitId sourceUnit = 0;
  const EnumDecl *source = nullptr;
  std::string qualifiedName;
  SemanticType underlyingType = SemanticType::Int32;
  std::vector<HirEnumerator> enumerators;
  SemanticTypeTraits traits{};
  bool requiresActiveCleanup = false;
  bool payload = false;
};

struct HirClassField {
  const VariableDecl *declaration = nullptr;
  HirBindingId binding = 0;
  std::optional<HirValueId> initializer;
  BindingInfo info;
  bool requiresActiveCleanup = false;
  // Written `std::string_view<static>`: holds only ownerless text (L-OWN-02).
  bool staticText = false;
};

struct HirBaseInstance {
  HirClassInstanceId instance = 0;
  SemanticType type = SemanticType::Unknown;
  bool interface = false;

  friend bool operator==(const HirBaseInstance &,
                         const HirBaseInstance &) = default;
};

struct HirClassTypeAlias {
  TypeAliasId declaration = 0;
  const TypeAliasDecl *source = nullptr;
  SemanticType type = SemanticType::Unknown;
};

// Concrete semantic dispatch selection. Paths contain successive direct base
// identities, excluding the complete owner; an empty path selects that owner.
// No native offsets or physical call convention belong in this record.
struct HirVirtualDispatch {
  HirFunctionInstanceId root = 0;
  HirFunctionInstanceId target = 0;
  HirClassInstanceId rootOwner = 0;
  HirClassInstanceId targetOwner = 0;
  std::vector<HirClassInstanceId> rootPath;
  std::vector<HirClassInstanceId> targetPath;

  friend bool operator==(const HirVirtualDispatch &,
                         const HirVirtualDispatch &) = default;
};

struct HirClassInstance {
  HirClassInstanceId id = 0;
  SourceUnitId sourceUnit = 0;
  ClassId declaration = 0;
  const ClassDecl *source = nullptr;
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  std::optional<SourceSpan> instantiationSite;
  SemanticType type = SemanticType::Unknown;
  SemanticTypeTraits traits;
  CompilerCapabilityTypeKind compilerCapability =
      CompilerCapabilityTypeKind::None;
  CompileTimeSyntaxKind syntaxKind = CompileTimeSyntaxKind::None;
  bool lifecycleBoundBorrowCarrier = false;
  bool mutexGuardBorrowCarrier = false;
  // The source destructor is declared [[unsafe_drop_unobserved]].
  bool unobservedDrop = false;
  ConcurrencyCapabilityPolicy transferPolicy =
      ConcurrencyCapabilityPolicy::Structural;
  ConcurrencyCapabilityPolicy sharePolicy =
      ConcurrencyCapabilityPolicy::Structural;
  std::optional<CapabilityCondition> transferCondition;
  std::optional<CapabilityCondition> shareCondition;
  ClassKind kind = ClassKind::Class;
  std::vector<HirBaseInstance> bases;
  std::vector<HirVirtualDispatch> virtualDispatch;
  bool abstract = false;
  bool polymorphic = false;
  bool cAbiRecord = false;
  bool cOpaqueHandle = false;
  std::optional<CAbiRecordLayout> cAbiLayout;
  std::optional<UnionLayout> unionLayout;
  SpecialMemberStatus defaultConstructor = SpecialMemberStatus::Deleted;
  bool generatedDefaultRequiresSchedule = false;
  SpecialMemberStatus copyConstructor = SpecialMemberStatus::Deleted;
  SpecialMemberStatus moveConstructor = SpecialMemberStatus::Deleted;
  SpecialMemberStatus copyAssignment = SpecialMemberStatus::Deleted;
  SpecialMemberStatus moveAssignment = SpecialMemberStatus::Deleted;
  SpecialMemberStatus destructorStatus = SpecialMemberStatus::Generated;
  std::vector<HirClassField> fields;
  std::vector<HirClassTypeAlias> typeAliases;
  HirBody fieldInitializers;
  std::vector<HirClassField> staticFields;
  HirBody staticFieldInitializers;
  std::optional<HirDestructorInstanceId> destructor;
  bool requiresActiveDropState = false;
  std::optional<SymbolId> inactiveDropPointerField;
  bool requiresActiveCleanup = false;
};

struct HirCallableSignature {
  const Call *source = nullptr;
  SemanticType returnType = SemanticType::Void;
  std::vector<SemanticType> parameterTypes;
  CallableInvocationCapability requiredCapability =
      CallableInvocationCapability::Read;
  std::optional<CallableInvocationCapability> selectedCapability;
  std::optional<HirFunctionInstanceId> functionTarget;
  std::optional<HirLambdaId> lambdaTarget;
  std::optional<SemanticType> nativeCalleeType;
};

struct HirCallableForwarding {
  const Call *source = nullptr;
  std::size_t parameterIndex = 0;
  std::optional<HirFunctionInstanceId> functionTarget;
};

struct HirCallableParameter {
  std::size_t parameterIndex = 0;
  SemanticType callableType = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  CallableBoundary boundary = CallableBoundary::Confined;
  std::optional<CallableOwnedTransport> ownedTransport;
  std::vector<HirCallableSignature> signatures;
  std::vector<HirCallableForwarding> forwardings;
  // For a function whose body this program omits: whether the callable is used
  // at most once, here or where it is forwarded.
  bool once = false;
};

struct HirFunctionInstance {
  HirFunctionInstanceId id = 0;
  SourceUnitId sourceUnit = 0;
  FunctionId declaration = 0;
  const FunctionDecl *source = nullptr;
  std::optional<HirClassInstanceId> owner;
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  std::vector<PublishedTextField> publishedTextFields;
  std::vector<DeclaredStore> declaredStores;
  // FunctionInfo::storedOnlyResultParameters.
  std::vector<std::size_t> storedOnlyResultParameters;
  // Positive declaration proof for a reference result. Empty sourceFields
  // means the referent itself. Stored paths include their exact alternatives.
  // Independent of the caller's conservative dependency inventory.
  std::vector<BorrowedFieldOrigin> referenceResultSuppliers;
  // FunctionInfo::dependentTextReturn.
  bool dependentTextReturn = false;
  std::optional<SemanticOwnerlessTextContractProof> ownerlessTextContractProof;
  std::vector<HirBindingId> parameterBindings;
  ProgramEntryKind entryKind = ProgramEntryKind::None;
  std::optional<HirFunctionInstanceId> entryArgumentAppendTarget;
  BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
  // Preserve the source constraint separately from inferred return facts.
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
  // Draft RFC 0015: returnType is the call type std::task<T>; the body's
  // return statements produce asyncResultType = T.
  bool async = false;
  SemanticType asyncResultType = SemanticType::Unknown;
  // The scheduler's completion hook (FunctionInfo::asyncCompletion), when the
  // program declares one: every completing frame calls it with itself.
  std::optional<HirFunctionInstanceId> asyncCompletionTarget;
  HirBody body;
  // HIR omitted this library-only instance's body (see
  // `HirLoweringScope::omitLibraryOnlyBodies`): `body` holds only the
  // parameter bindings, the signature facts above are recorded as usual, and
  // MIR lowers the instance as a signature-only declaration.
  bool bodyOmitted = false;
  std::optional<SourceSpan> instantiationSite;
  bool staticMember = false;
  // Signature facts of the declaration, kept when `source` is null because
  // the body is unavailable to constant evaluation: a call to the instance
  // still names its receiver access and operator.
  ReceiverMutability receiverMutability = ReceiverMutability::ReadOnly;
  std::optional<OverloadedOperator> overloadedOperator;
  bool internalLinkage = false;
  bool constexprFunction = false;
  bool proceduralFunction = false;
  bool requiresUnsafe = false;
  bool neverReturns = false;
  bool tracksCaller = false;
  FunctionCodegenAttributes codegenAttributes;
  CThreadRuntimeOperation cThreadOperation = CThreadRuntimeOperation::None;
  bool threadConfinedCallback = false;
  // Async slice 3: parameters named by [[unborrowed(...)]], ascending; each
  // call's argument there carries no loan (MIR re-checks semantics).
  std::vector<std::size_t> unborrowedParameters;
  ProcessMemoryRuntimeOperation processMemoryOperation =
      ProcessMemoryRuntimeOperation::None;
  LanguageLinkage linkage = LanguageLinkage::Gti;
  std::string externalSymbol;
  std::optional<std::size_t> cArrayCountParameter;
  bool virtualMethod = false;
  bool pureVirtual = false;
  bool overrideMethod = false;
  std::vector<FunctionId> virtualRoots;
  std::vector<HirCallableParameter> callableParameters;
};

struct HirNativeCallbackAdapter {
  HirNativeCallbackAdapterId id = 0;
  HirFunctionInstanceId target = 0;
  SemanticType type = SemanticType::Unknown;
  CThreadCallbackKind cThreadCallback = CThreadCallbackKind::None;
};

struct HirThreadTaskAdapter {
  HirThreadTaskAdapterId id = 0;
  SemanticType taskType = SemanticType::Unknown;
  HirValueId spawnValue = 0;
  std::optional<HirFunctionInstanceId> functionTarget;
  std::optional<HirLambdaId> lambdaTarget;
  CallableInvocationCapability targetInvocation =
      CallableInvocationCapability::Read;
  CallableInvocationCapability invocation = CallableInvocationCapability::Once;
  // A scoped adapter is rooted at one operand of a synchronous join-all call.
  // Ordinary spawn adapters must not carry these borrowed-place dependencies.
  bool scoped = false;
  std::size_t scopeArgument = 0;
  std::vector<SemanticLoanDependency> scopeDependencies;

  friend bool operator==(const HirThreadTaskAdapter &,
                         const HirThreadTaskAdapter &) = default;
};

struct HirConstructorInitializer {
  const ConstructorInitializer *source = nullptr;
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
};

struct HirConstructorInstance {
  FunctionCodegenAttributes codegenAttributes;
  HirConstructorInstanceId id = 0;
  SourceUnitId sourceUnit = 0;
  ConstructorId declaration = 0;
  const ConstructorDecl *source = nullptr;
  // Structural default construction with an explicit, selected base or
  // declaration-field initializer schedule.
  // Such instances have no source constructor declaration.
  bool generatedDefault = false;
  bool constexprConstructor = false;
  bool requiresUnsafe = false;
  HirClassInstanceId owner = 0;
  std::vector<SemanticType> typeArguments;
  std::vector<CompileTimeValue> valueArguments;
  std::vector<SemanticType> parameterTypes;
  std::vector<HirBindingId> parameterBindings;
  BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
  std::size_t borrowParameter = 0;
  AccessMode borrowAccess = AccessMode::ReadOnly;
  std::vector<std::size_t> borrowParameters;
  std::optional<FunctionBorrowDependencySummary> completeBorrow;
  // Input 0 is the object under construction.
  std::vector<DeclaredStore> declaredStores;
  std::vector<HirConstructorInitializer> initializers;
  std::vector<HirValueId> initializerValues;
  HirBody body;
  // As for `HirFunctionInstance::bodyOmitted`; `initializers` stay empty and
  // `completeBorrow` is the constructor's signature contract.
  bool bodyOmitted = false;
  std::optional<SourceSpan> instantiationSite;
};

struct HirDestructorInstance {
  FunctionCodegenAttributes codegenAttributes;
  HirDestructorInstanceId id = 0;
  SourceUnitId sourceUnit = 0;
  const DestructorDecl *source = nullptr;
  HirClassInstanceId owner = 0;
  HirBody body;
  // As for `HirFunctionInstance::bodyOmitted`.
  bool bodyOmitted = false;
};

struct HirProgramInitializationStep {
  ProgramInitializationStepId id = 0;
  SourceUnitId sourceUnit = 0;
  ProgramStorageKind kind = ProgramStorageKind::NamespaceGlobal;
  ProgramInitializationStepRole role =
      ProgramInitializationStepRole::Initializer;
  const VariableDecl *source = nullptr;
  SymbolId symbol = 0;
  HirClassInstanceId ownerClass = 0;
  bool requiresActiveCleanup = false;
  HirBindingId binding = 0;
  std::optional<HirValueId> initializer;
  HirStatementId statement = 0;
  std::optional<ConstantValue> dataConstant;
};

struct HirProgramInitializationPlan {
  std::vector<SourceUnitId> unitOrder;
  std::vector<HirProgramInitializationStep> steps;

  [[nodiscard]] const HirProgramInitializationStep *
  findStepForSymbol(SymbolId symbol) const {
    const auto found =
        std::find_if(steps.begin(), steps.end(), [symbol](const auto &step) {
          return step.symbol == symbol;
        });
    return found == steps.end() ? nullptr : &*found;
  }
};

struct HirHostedProgramEntryPlan {
  FunctionId semanticEntry = 0;
  FunctionId semanticAppendFunction = 0;
  ConstructorId semanticVectorConstructor = 0;
  ConstructorId semanticStringConstructor = 0;
  HirFunctionInstanceId entry = 0;
  HirFunctionInstanceId appendFunction = 0;
  HirConstructorInstanceId vectorConstructor = 0;
  HirConstructorInstanceId stringConstructor = 0;
  ProgramEntryKind kind = ProgramEntryKind::None;
  SourceUnitId sourceUnit = 0;
  SourceSpan mainAnchor;
  DefinedFailureOperation validateCount;
  DefinedFailureOperation convertCount;
};

// Executable-root authority for a library snapshot. The semantic declaration
// and its one concrete HIR function instance are both retained so MIR and
// lowered-program verification can prove that wrapper planning never reopens
// name lookup.
struct HirEmbeddingExport {
  FunctionId semanticFunction = 0;
  HirFunctionInstanceId function = 0;
  std::string qualifiedName;
  std::string symbol;
  SemanticType returnType = SemanticType::Unknown;
  std::vector<SemanticType> parameterTypes;
  SourceSpan requestSource;

  friend bool operator==(const HirEmbeddingExport &,
                         const HirEmbeddingExport &) = default;
};

struct HirEmbeddingPlan {
  std::uint32_t abiVersion = embeddingAbiVersionV1;
  std::vector<HirEmbeddingExport> exports;

  friend bool operator==(const HirEmbeddingPlan &,
                         const HirEmbeddingPlan &) = default;
};

enum class MirProjectionKind;
// What a definition that is not lowered here does with program storage, or
// with a part of it. Without a symbol, it may be any.
struct HirStorageAccess {
  struct Part {
    MirProjectionKind kind;
    SymbolId field = 0;
    std::optional<std::uint64_t> constantIndex = {};

    friend bool operator==(const Part &, const Part &) = default;
  };
  SymbolId symbol = 0;
  AccessMode access = AccessMode::Mutable;
  std::vector<Part> parts = {};
  bool destructiveTransfer = false;
  // No access of its own: whatever a call through a pointer can access.
  bool throughPointer = false;
  // No access of its own: whatever the initializer of this thread-local storage
  // accesses, if the storage may be new.
  bool initializer = false;

  friend bool operator==(const HirStorageAccess &,
                         const HirStorageAccess &) = default;
};

struct HirPackageEntry {
  std::shared_ptr<const struct CheckedPackageEntries> record;
  std::vector<HirStorageAccess> storage;
  std::string retention;
  // Empty if the record has no row for the entry.
  std::optional<RegionRelations> relations = {};
  // The names that the package's object and its users give the storage.
  std::map<SymbolId, std::string> storageNames = {};
  // Whether a call of the recorded definition can raise a defined failure.
  bool mayRaise = true;
};
class HirProgram {
public:
  [[nodiscard]] const auto &packageEntries() const { return packageEntries_; }
  [[nodiscard]] const auto &packageConstructors() const {
    return packageConstructors_;
  }
  [[nodiscard]] const auto &packageDestructors() const {
    return packageDestructors_;
  }
  [[nodiscard]] const auto &packageLambdas() const { return packageLambdas_; }
  // What semantics found in a lambda whose check a later build can keep. The
  // semantic model has it for one instance of the code around the lambda.
  [[nodiscard]] const LambdaInfo *lambdaCheck(HirLambdaId id) const {
    const auto found = lambdaChecks_.find(id);
    return found == lambdaChecks_.end() ? nullptr : found->second.get();
  }
  [[nodiscard]] bool requiresNativeObjectLayout() const {
    return nativeObjectLayout_;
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
  // Implementations of a dynamic view that an edited application's omitted
  // code may create although this program has no instance of them: per view,
  // persistent class shape and what the checks take from it.
  struct HiddenImplementations {
    std::map<HirClassInstanceId, ImplementationSet> views;
    // Whether these are all that there are.
    bool known = false;
    // What destroying the implementations of each of those views runs.
    struct Cleanup {
      // Whether the rest is all of it.
      bool known = true;
      // The destructors that this program has, and what the others do.
      std::set<HirDestructorInstanceId> destructors;
      std::set<std::string> records;
      // The views of this program that an implementation destroys in turn.
      std::set<HirClassInstanceId> views;
      bool operator==(const Cleanup &) const = default;
    };
    std::map<HirClassInstanceId, Cleanup> cleanups;
    bool operator==(const HiddenImplementations &) const = default;
  };
  [[nodiscard]] const HiddenImplementations &hiddenImplementations() const {
    return hiddenImplementations_;
  }
  void setHiddenImplementations(HiddenImplementations hidden) {
    hiddenImplementations_ = std::move(hidden);
  }
  // The functions and lambdas whose address an edited application's omitted
  // code takes: a call through a pointer may reach each.
  struct AssumedPointerTargets {
    std::set<HirFunctionInstanceId> functions;
    std::set<HirLambdaId> lambdas;
    // Some of them are not in this program, which only knows the storage that
    // they use.
    bool omitted = false;
    std::vector<HirStorageAccess> storage;
    friend bool operator==(const AssumedPointerTargets &,
                           const AssumedPointerTargets &) = default;
    [[nodiscard]] bool empty() const {
      return functions.empty() && lambdas.empty() && !omitted;
    }
  };
  [[nodiscard]] const AssumedPointerTargets &assumedPointerTargets() const {
    return assumedPointerTargets_;
  }
  void setAssumedPointerTargets(AssumedPointerTargets targets) {
    assumedPointerTargets_ = std::move(targets);
  }

  // The static and thread-local variables of functions that an edited
  // application omits. A record of what omitted code uses can name them.
  struct OmittedStatic {
    SymbolId symbol = 0;
    bool text = false;
    // What its initializer uses, for a thread-local one.
    std::optional<std::vector<HirStorageAccess>> initializer;
    friend bool operator==(const OmittedStatic &,
                           const OmittedStatic &) = default;
  };
  [[nodiscard]] const std::vector<OmittedStatic> &omittedStatics() const {
    return omittedStatics_;
  }
  void setOmittedStatics(std::vector<OmittedStatic> statics) {
    omittedStatics_ = std::move(statics);
  }

  [[nodiscard]] SourceDebugProfile sourceDebugProfile() const {
    return sourceDebugProfile_;
  }

  [[nodiscard]] ExecutionProfile executionProfile() const {
    return executionProfile_;
  }

  [[nodiscard]] ProgramKind programKind() const { return programKind_; }

  [[nodiscard]] const SemanticAnalysisSeal &analysisSeal() const {
    return semanticAnalysisSeal;
  }

  [[nodiscard]] const std::vector<HirClassInstance> &classInstances() const {
    return classes;
  }

  [[nodiscard]] std::vector<HirClassInstance>::const_iterator
  findClassByType(const SemanticType &type) const {
    return classesByType_.find(classes, type);
  }

  [[nodiscard]] const std::vector<HirEnum> &enumDeclarations() const {
    return enums;
  }

  // Semantic declarations created only by concrete body analysis (for example
  // locals in a selected dependent constexpr arm), with request-wide IDs.
  [[nodiscard]] const std::vector<SymbolRecord> &instanceSymbols() const {
    return concreteSymbols;
  }

  [[nodiscard]] const std::vector<HirFunctionInstance> &
  functionInstances() const {
    return functions;
  }

  [[nodiscard]] const std::vector<HirNativeCallbackAdapter> &
  nativeCallbackAdapters() const {
    return nativeCallbacks;
  }

  [[nodiscard]] const std::vector<HirThreadTaskAdapter> &
  threadTaskAdapters() const {
    return threadTasks;
  }

  [[nodiscard]] const std::vector<HirConstructorInstance> &
  constructorInstances() const {
    return constructors;
  }

  [[nodiscard]] const std::vector<HirDestructorInstance> &
  destructorInstances() const {
    return destructors;
  }

  [[nodiscard]] const std::vector<HirLambda> &lambdaInstances() const {
    return lambdas;
  }

  [[nodiscard]] const HirBody &module() const { return moduleBody; }

  [[nodiscard]] const std::vector<HirThreadLocalStorage> &
  threadLocalStorage() const {
    return threadLocalStorage_;
  }

  [[nodiscard]] const HirProgramInitializationPlan &
  programInitializationPlan() const {
    return programInitialization;
  }

  [[nodiscard]] const std::optional<HirHostedProgramEntryPlan> &
  hostedProgramEntryPlan() const {
    return hostedProgramEntry;
  }

  [[nodiscard]] const std::optional<HirEmbeddingPlan> &embeddingPlan() const {
    return embeddingPlan_;
  }

  [[nodiscard]] std::size_t valueCount() const;

  [[nodiscard]] std::size_t statementCount() const;

  [[nodiscard]] const HirFunctionInstance *
  findFunctionInstance(HirFunctionInstanceId id) const {
    return id == 0 || id > functions.size() ? nullptr : &functions[id - 1];
  }

  [[nodiscard]] const HirNativeCallbackAdapter *
  findNativeCallbackAdapter(HirNativeCallbackAdapterId id) const {
    return id == 0 || id > nativeCallbacks.size() ? nullptr
                                                  : &nativeCallbacks[id - 1];
  }

  [[nodiscard]] const HirThreadTaskAdapter *
  findThreadTaskAdapter(HirThreadTaskAdapterId id) const {
    return id == 0 || id > threadTasks.size() ? nullptr : &threadTasks[id - 1];
  }

  [[nodiscard]] const HirConstructorInstance *
  findConstructorInstance(HirConstructorInstanceId id) const {
    return id == 0 || id > constructors.size() ? nullptr
                                               : &constructors[id - 1];
  }

  [[nodiscard]] const HirDestructorInstance *
  findDestructorInstance(HirDestructorInstanceId id) const {
    return id == 0 || id > destructors.size() ? nullptr : &destructors[id - 1];
  }

  [[nodiscard]] const HirLambda *findLambda(HirLambdaId id) const {
    return id == 0 || id > lambdas.size() ? nullptr : &lambdas[id - 1];
  }

  [[nodiscard]] const std::vector<HirValueId> &
  valueIdsForSource(const Expr &source) const;

  // Everything that a source pointer of this program can name beside the
  // parsed files: the syntax that its instances' analyses made. Those
  // analyses and the HirLowerer may die before MIR lowering.
  [[nodiscard]] const std::vector<std::shared_ptr<const void>> &
  sourceStatementOwners() const {
    return sourceStatementOwners_;
  }

private:
  std::vector<ForeignStorageInfo> foreignStorage_;
  friend struct mir_detail::StagedProgramIdentity;
  std::vector<std::shared_ptr<const void>> sourceStatementOwners_;
  friend class HirLowerer;

  bool nativeObjectLayout_ = false;
  bool valid_ = true;
  SourceDebugProfile sourceDebugProfile_ = SourceDebugProfile::None;
  ExecutionProfile executionProfile_ = ExecutionProfile::SingleThreaded;
  ProgramKind programKind_ = ProgramKind::Executable;
  SemanticAnalysisSeal semanticAnalysisSeal;
  std::vector<HirEnum> enums;
  std::vector<SymbolRecord> concreteSymbols;
  std::vector<HirClassInstance> classes;
  ClassTypeIndex classesByType_;
  // Installed only during executable discovery. These object receipts are
  // never serialized as staged HIR or inherited by editor omissions.
  std::unordered_map<HirFunctionInstanceId, HirPackageEntry> packageEntries_;
  std::unordered_map<HirConstructorInstanceId, HirPackageEntry>
      packageConstructors_;
  std::unordered_map<HirDestructorInstanceId, HirPackageEntry>
      packageDestructors_;
  std::unordered_map<HirLambdaId, HirPackageEntry> packageLambdas_;
  std::unordered_map<HirLambdaId, std::shared_ptr<const LambdaInfo>>
      lambdaChecks_;
  HiddenImplementations hiddenImplementations_;
  AssumedPointerTargets assumedPointerTargets_;
  std::vector<OmittedStatic> omittedStatics_;
  std::vector<HirFunctionInstance> functions;
  std::vector<HirNativeCallbackAdapter> nativeCallbacks;
  std::vector<HirThreadTaskAdapter> threadTasks;
  std::vector<HirConstructorInstance> constructors;
  std::vector<HirDestructorInstance> destructors;
  std::vector<HirLambda> lambdas;
  HirProgramInitializationPlan programInitialization;
  std::optional<HirHostedProgramEntryPlan> hostedProgramEntry;
  std::optional<HirEmbeddingPlan> embeddingPlan_;
  HirBody moduleBody;
  std::vector<HirThreadLocalStorage> threadLocalStorage_;
  std::unordered_map<const Expr *, std::vector<HirValueId>> sourceValueIds;
};

// A structural default has no constructor declaration: its verified field
// schedule is owned by a written class source in this same HIR snapshot.
[[nodiscard]] bool
sourceOwnedGeneratedDefaultConstructor(const HirProgram &,
                                       const HirConstructorInstance &);

// Also a constructor generated from the fields of a written class, whose
// lowered body is present.
[[nodiscard]] bool
sourceOwnedGeneratedConstructor(const HirProgram &,
                                const HirConstructorInstance &);

struct HirProgramPlanVerificationResult {
  std::vector<std::string> errors;

  [[nodiscard]] bool valid() const { return errors.empty(); }
};

[[nodiscard]] HirProgramPlanVerificationResult
verifyHirSourceDebug(const SemanticModel &semantics, const HirProgram &program);

[[nodiscard]] HirProgramPlanVerificationResult
verifyHirProgramPlans(const SemanticModel &semantics,
                      const HirProgram &program);

// Snapshot-local inputs to a demand certificate. Resolve instance and root
// identities against the same HIR and semantic snapshot before persisting.
struct HirDemandTrace {
  enum class Kind {
    Root,
    Class,
    Function,
    Constructor,
    Destructor,
    Lambda,
    Enum
  };
  enum class Phase { Executable, Diagnostic };
  struct Node {
    Kind kind;
    std::size_t id;
    friend auto operator<=>(const Node &, const Node &) = default;
  };
  struct Root {
    enum class Kind {
      Program,
      ModuleStorage,
      Declaration,
      EditedDeclaration,
      // Instances that an edit redoes without what asked for them.
      Requested,
    };
    Kind kind;
    // Required for declaration roots. Byte ranges are snapshot-local.
    std::optional<SourceSpan> source;
    Phase phase;
  };
  struct Edge {
    Node from;
    Node to;
    Phase phase;
    friend auto operator<=>(const Edge &, const Edge &) = default;
  };
  // Bounds a trace's roots, edges and nodes together. It guards memory and is
  // far beyond real programs.
  static constexpr std::size_t maxRows = 16'000'000;
  std::vector<Root> roots;
  // Each demand once. How often lowering repeats one depends on the order in
  // which it discovers instances, not only on the program.
  std::vector<Edge> edges;
  // These nodes have no directly attributable written body in this trace.
  // Other nodes still need independent source and binding authentication.
  std::vector<Node> unresolvedOwners;
  // A diagnostic phase includes executable edges. Closed means the trace
  // reconciles with its selected HIR, even if that HIR omits source bodies.
  bool closed = false;
  // Closed and produced without omitted application roots or package gaps.
  // Individual unresolved owners still require independent authentication.
  bool complete = false;
};

// The instances that constants were evaluated from during one analysis. A
// program need not use them otherwise.
class HirConstantInstances {
public:
  struct Instance {
    // A class stands for the initializers of its fields.
    std::variant<const FunctionDecl *, const ConstructorDecl *,
                 const DestructorDecl *, const ClassDecl *>
        source;
    SemanticType owner = SemanticType::Unknown;
    std::vector<SemanticType> types;
    std::vector<CompileTimeValue> values;
    // What the call that asks for the instance would say.
    SemanticType returnType = SemanticType::Unknown;
    std::vector<SemanticType> parameterTypes;
    BorrowOriginKind borrowOrigin = BorrowOriginKind::None;
    std::size_t borrowParameter = 0;
    AccessMode borrowAccess = AccessMode::ReadOnly;
    std::vector<std::size_t> borrowParameters;

    [[nodiscard]] bool sameBody(const Instance &other) const {
      return source == other.source && owner == other.owner &&
             types == other.types && values == other.values;
    }
  };
  // `entry` stands for an expression of its own and is not in the source.
  // `generic` says that the constant is in a body whose own parameters are
  // open.
  void note(const HirProgram &constant, const FunctionDecl *entry,
            bool generic = false);
  [[nodiscard]] const std::vector<Instance> &all() const { return noted; }
  // Those that `program` does not have, or has without their code.
  [[nodiscard]] std::vector<Instance>
  missingFrom(const HirProgram &program) const;

private:
  static std::vector<Instance> written(const HirProgram &program);
  std::vector<Instance> noted;
};

struct HirLoweringResult {
  HirProgram program;
  // The prefix of `program` reachable from its program roots when that prefix
  // is smaller and verifies. Executable lowering uses it; `program` keeps every
  // concrete instance, whose analysis reported the program's diagnostics.
  std::optional<HirProgram> reachable;
  // The prefix through `HirLoweringScope::borrowCheckedDeclarations` when it
  // is smaller than `program` and verifies: what the MIR borrow checker must
  // see when unreferenced library declarations need not reach MIR.
  std::optional<HirProgram> borrowChecked;
  // `program` with the bodies that `HirLoweringScope::inspectsApart` adds, for
  // an inspection. Nothing of it is in `program`, whose instances have the same
  // numbers here.
  std::optional<HirProgram> inspected;
  // Why `inspected` could not be made, though it would differ.
  std::string inspectionGap;
  // How many of the provider's diagnostics are not from making it.
  std::optional<std::size_t> ownDiagnostics;
  std::optional<HirDemandTrace> demands;
  // The functions and constructors that a record stands for, but whose bodies
  // a caller had checked.
  std::vector<HirFunctionInstanceId> recheckedFunctions;
  std::vector<HirConstructorInstanceId> recheckedConstructors;
  // The trace was requested but exceeded its row limit.
  bool demandsTooLarge = false;
  std::vector<Diagnostic> diagnostics;

  // Discovery stopped at these unchecked primary bodies. This is not usable
  // HIR: the frontend must obtain their semantic facts and lower again.
  std::vector<const FunctionDecl *> requiredSemanticBodies;
  // Function, constructor and destructor instances whose bodies were omitted
  // under `HirLoweringScope::omitLibraryOnlyBodies`.
  std::size_t omittedInstanceBodies = 0;
  // Constant lowering only: a construct of a well-formed closure that the
  // staged constant profile excludes, and why. Contexts with no compatibility
  // evaluator report it as the reason compile-time evaluation failed.
  struct ConstantRejection {
    Token location;
    std::string reason;
  };
  std::optional<ConstantRejection> constantRejection;
  // Constant lowering only: a construction that takes a field's default while
  // that same default is lowered, on no condition. Running it never ends.
  std::optional<Token> endlessDefault;

  [[nodiscard]] bool valid() const {
    return requiredSemanticBodies.empty() &&
           !hasErrorDiagnostics(diagnostics) && program.valid();
  }
};

// Which declarations seed whole-program lowering. By default every
// declaration is seeded and the result keeps every concrete instance. With
// `reachablePrefix`, discovery starts from the program roots and the result
// also carries the prefix reachable from them for executable lowering. With
// `entryDeclarations`, a half-open index range into the program's top-level
// declarations (one source unit's own declarations), only the program roots
// and that range are seeded and nothing else is lowered: the result holds what
// the unit's code reaches, and its diagnostics cover only those instances.
// With `reachablePrefix` and `completeDeclarations`, half-open ranges of
// top-level declarations, only those ranges are lowered completely after the
// prefix closes. Any other declaration is lowered only if the prefix reaches
// it, so its concrete-instance diagnostics are reported only then.
// With `omitLibraryOnlyBodies`, a function, constructor or destructor
// instance is library-only when its declaration belongs to one of
// `trustedUnits` and every class and function argument names only classes
// and enums of those units (no lambda, function item, open parameter or
// symbolic value). Such an instance is still analysed, so the diagnostics its
// own analysis reports are kept, but its body is not lowered: instances that
// only its body would request are not discovered and a primary body only it
// needs is not demanded. The instance is marked `bodyOmitted` and keeps its
// parameter bindings, so MIR lowers it as a signature-only declaration. The
// LSP sets it because it never reads HIR bodies.
class HirExpressionCache;
struct HirLoweringScope {
  std::size_t errorLimit = 0;
  bool reachablePrefix = false;
  std::optional<std::pair<std::size_t, std::size_t>> entryDeclarations;
  std::optional<std::vector<std::pair<std::size_t, std::size_t>>>
      completeDeclarations;
  // With a reachable prefix and every declaration lowered completely, these
  // declaration ranges are lowered first, so `HirLoweringResult::
  // borrowChecked` holds the reachable instances and theirs without the
  // remaining ones.
  std::optional<std::vector<std::pair<std::size_t, std::size_t>>>
      borrowCheckedDeclarations;
  bool omitLibraryOnlyBodies = false;
  std::vector<SourceUnitId> trustedUnits;
  // Diagnostic paths of compiler-trusted units. An error inside a generic
  // instance located in one of them is reported at the first request from
  // other code, with the library location kept as related information.
  std::vector<std::string> trustedSources;
  HirExpressionCache *expressionCache = nullptr;
  class LoweringReuse *reuse = nullptr;
  const class SourceGraph *packageGraph = nullptr;
  // Those of packages that were checked by themselves, also if this program
  // takes their functions from source.
  std::vector<SourceUnitId> verifiedUnits;
  // A package's whole-symbol storage access overlapped a loan. Lower these
  // definitions from source to verify their actual projected accesses.
  const std::unordered_set<const FunctionDecl *> *packageSources = nullptr;
  // More of them, each by its file and place in it.
  const std::set<std::pair<std::string, std::size_t>> *packageSourcePlaces =
      nullptr;
  // Lower every constructor that a package could export, as every function
  // is. Other lowering waits for a construction.
  bool packageConstructors = false;
  // Constant lowering only: keep the signature of a constructor that is not
  // constexpr, as of such a function, instead of refusing all code that names
  // it. And lower every class and lambda that the code names. Only for a caller
  // that judges the whole program, and whose evaluator stops where it reaches
  // what it can't run.
  bool constantSignatures = false;
  // Lower for inspection what only the compiler runs or nothing calls: each
  // constructor of a non-generic class, including those a package cannot
  // export, consteval functions, macros and what they call, and what the
  // provider's `constantInstances` names. It is lowered after everything else
  // into `inspected`, with nothing left behind in `program`, the diagnostics
  // or a cache. `beforeInspected` runs first, so that the caller can tell what
  // the provider reports from then on.
  bool inspectsApart = false;
  std::function<void()> beforeInspected;
  // Drops an error that the analysis of an instance found, as
  // FrontendOptions::overlook does for the others.
  std::function<bool(const Diagnostic &)> overlook;
  bool recordWrittenUses = false;
  // Seed a reachable prefix with what native code can enter or must publish,
  // and nothing for the signatures and types that only declarations name.
  bool executableRootsOnly = false;
  bool recordDemands = false;
  std::size_t demandRowLimit = HirDemandTrace::maxRows;
};

class HirLowerer {
public:
  explicit HirLowerer(TargetInfo target = TargetInfo::host(),
                      HirLoweringScope scope = {});
  HirLowerer(TargetInfo target, bool reachablePrefix)
      : HirLowerer(std::move(target),
                   HirLoweringScope{.reachablePrefix = reachablePrefix}) {}
  ~HirLowerer();

  HirLowerer(const HirLowerer &) = delete;
  HirLowerer &operator=(const HirLowerer &) = delete;
  HirLowerer(HirLowerer &&) noexcept;
  HirLowerer &operator=(HirLowerer &&) noexcept;

  // The base semantic snapshot is immutable. Concrete discovery receives only
  // the narrow reanalysis capability, never the full analyzer facade.
  [[nodiscard]] HirLoweringResult
  lower(const Program &source, const SemanticModel &semantics,
        SemanticInstanceProvider &instanceProvider);

  // Editor-only projection of one rechecked definition and its called bodies.
  // The old declaration keeps its identity; only its parsed block is replaced.
  [[nodiscard]] HirLoweringResult
  lowerEditedFunction(const SemanticModel &model,
                      SemanticInstanceProvider &provider, FunctionId root,
                      const BlockStmt &changed);

  // Staged execution only: lower a completed function/method/constructor root
  // and its closure without publishing whole-program initialization or entry.
  // The result deliberately has no whole-program analysis seal and cannot
  // cross the normal LoweredProgram/backend boundary.
  [[nodiscard]] HirLoweringResult lowerConstantFunction(
      const SemanticModel &semantics,
      SemanticInstanceProvider &instanceProvider, FunctionId root,
      const std::vector<FunctionId> &completedFunctions,
      const GenericSubstitution &substitution = {},
      const std::vector<ConstructorId> &completedConstructors = {},
      const Expr *expressionRoot = nullptr,
      std::span<const SymbolId> storageDependencies = {},
      const SourceGraph *producerGraph = nullptr);

  [[nodiscard]] HirLoweringResult lowerConstantConstructor(
      const SemanticModel &semantics,
      SemanticInstanceProvider &instanceProvider,
      const ResolvedConstructionInfo &root,
      const std::vector<FunctionId> &completedFunctions,
      const std::vector<ConstructorId> &completedConstructors,
      std::span<const SymbolId> storageDependencies = {});

private:
  class Impl;
  std::unique_ptr<Impl> impl;
};

} // namespace lang
