#pragma once

#include "gti/ast.h"
#include "gti/checked_integer.h"
#include "gti/concurrency.h"
#include "gti/constant_evaluator.h"
#include "gti/diagnostic.h"
#include "gti/failure.h"
#include "gti/generic_constraint.h"
#include "gti/source_graph.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {

struct FrontendWorkMetrics;

// Optional diagnostics about programmer-owned unsafe obligations. This policy
// never changes typing, checked loans, MIR verification, or runtime semantics.
enum class RawPointerAuditMode { Off, Warn, Strict };

// Semantic type projections retained in declaration metadata when their
// arguments are still open. They describe types, never runtime operations.
enum class ComputedTypeProjectionKind {
  None,
  CallableReturn,
  CallableSignature
};

// When one semantic check analyses compiler-trusted (prelude and
// standard-library) function bodies. `Complete` analyses every body in
// lexical order. `Deferred` analyses every trusted body after the application
// bodies, in reverse lexical order; it is a test mode that proves analysis
// results do not depend on body order. Registration, declaration facts and
// finalization are the same in every mode. `Reachable` visits deferred trusted
// bodies only when analysed code consults their records, transitively. Entry,
// application and package bodies, constexpr definitions and virtual methods
// remain complete. It is a per-snapshot demand policy, not cached semantics.
enum class TrustedBodyAnalysis { Complete, Deferred, Reachable };

[[nodiscard]] constexpr std::optional<RawPointerAuditMode>
parseRawPointerAuditMode(std::string_view name) {
  if (name == "off")
    return RawPointerAuditMode::Off;
  if (name == "warn")
    return RawPointerAuditMode::Warn;
  if (name == "strict")
    return RawPointerAuditMode::Strict;
  return std::nullopt;
}

[[nodiscard]] constexpr std::string_view
rawPointerAuditModeName(RawPointerAuditMode mode) {
  switch (mode) {
  case RawPointerAuditMode::Off:
    return "off";
  case RawPointerAuditMode::Warn:
    return "warn";
  case RawPointerAuditMode::Strict:
    return "strict";
  }
  return "off";
}

using ClassId = std::size_t;
using ConceptId = std::size_t;
using ConstructorId = std::size_t;
using EnumId = std::size_t;
using GenericParameterId = std::size_t;
using FunctionId = std::size_t;
using LambdaId = std::size_t;
using ProgramInitializationStepId = std::size_t;
using SymbolId = std::size_t;
using TypeAliasId = std::size_t;

struct PlaceDomain {
  std::size_t snapshot = 0;
  std::size_t body = 0;
  std::size_t revision = 0;

  friend bool operator==(const PlaceDomain &, const PlaceDomain &) = default;
};

[[nodiscard]] std::size_t acquirePlaceSnapshotIdentity();

enum class PlaceProjectionKind {
  Field,
  ConstantIndex,
  DynamicIndex,
  Dereference,
};

struct PlaceProjection {
  PlaceProjectionKind kind = PlaceProjectionKind::Field;
  SymbolId field = 0;
  std::uint64_t index = 0;
  std::size_t selection = 0;

  friend bool operator==(const PlaceProjection &,
                         const PlaceProjection &) = default;
};

struct PlaceKey {
  PlaceDomain domain;
  SymbolId root = 0;
  bool receiver = false;
  std::vector<PlaceProjection> projections;

  [[nodiscard]] bool valid() const { return root != 0 || receiver; }

  friend bool operator==(const PlaceKey &, const PlaceKey &) = default;
};

enum class PlaceRelation {
  Equal,
  LeftStrictPrefix,
  RightStrictPrefix,
  Disjoint,
  MayAlias,
};

struct PlaceRelationResult {
  PlaceRelation relation = PlaceRelation::MayAlias;
  bool compatibleDomain = true;
};

// Whether a field is a member of a union. All members of a union are the same
// memory, so paths that part at one still overlap.
using UnionMemberQuery = std::function<bool(SymbolId)>;

// Without a query, two fields of one object are always disjoint. That is right
// for ownership states, which the passive members of a union do not have.
[[nodiscard]] PlaceRelationResult
placeRelation(const PlaceKey &left, const PlaceKey &right,
              const UnionMemberQuery &unionMember = {});

[[nodiscard]] bool placesMayOverlap(const PlaceKey &left, const PlaceKey &right,
                                    const UnionMemberQuery &unionMember);

enum class OwnershipState : std::uint8_t {
  Uninitialized = 1U << 0U,
  Available = 1U << 1U,
  Moved = 1U << 2U,
};

struct OwnershipStateSet {
  std::uint8_t bits = static_cast<std::uint8_t>(OwnershipState::Available);

  static const OwnershipStateSet Uninitialized;
  static const OwnershipStateSet Available;
  static const OwnershipStateSet Moved;
  static const OwnershipStateSet MaybeMoved;

  [[nodiscard]] constexpr bool definitely(OwnershipState state) const {
    return bits == static_cast<std::uint8_t>(state);
  }

  [[nodiscard]] constexpr bool contains(OwnershipState state) const {
    return (bits & static_cast<std::uint8_t>(state)) != 0;
  }

  friend constexpr OwnershipStateSet operator|(OwnershipStateSet left,
                                               OwnershipStateSet right) {
    return {.bits = static_cast<std::uint8_t>(left.bits | right.bits)};
  }

  friend bool operator==(OwnershipStateSet, OwnershipStateSet) = default;
};

inline constexpr OwnershipStateSet OwnershipStateSet::Uninitialized{
    .bits = static_cast<std::uint8_t>(OwnershipState::Uninitialized)};
inline constexpr OwnershipStateSet OwnershipStateSet::Available{
    .bits = static_cast<std::uint8_t>(OwnershipState::Available)};
inline constexpr OwnershipStateSet OwnershipStateSet::Moved{
    .bits = static_cast<std::uint8_t>(OwnershipState::Moved)};
inline constexpr OwnershipStateSet OwnershipStateSet::MaybeMoved{
    .bits = static_cast<std::uint8_t>(OwnershipState::Available) |
            static_cast<std::uint8_t>(OwnershipState::Moved)};

enum class OwnershipEventKind {
  Read,
  Move,
  Reinitialize,
  DropBoundary,
  ConsumeReceiver,
};

struct OwnershipEvent {
  OwnershipEventKind kind = OwnershipEventKind::Read;
  PlaceKey place;
  OwnershipStateSet before = OwnershipStateSet::Available;
  OwnershipStateSet after = OwnershipStateSet::Available;
  bool reachable = true;

  friend bool operator==(const OwnershipEvent &,
                         const OwnershipEvent &) = default;
};

struct SemanticType;

struct GenericValueExpression {
  enum Kind {
    UInt64,
    Parameter,
    Binary,
  };

  Kind kind = UInt64;
  Token token;
  std::uint64_t value = 0;
  GenericParameterId parameterId = 0;
  std::shared_ptr<const GenericValueExpression> left;
  std::shared_ptr<const GenericValueExpression> right;

  friend bool operator==(const GenericValueExpression &a,
                         const GenericValueExpression &b) {
    const auto equal = [](const auto &x, const auto &y) {
      return (!x && !y) || (x && y && *x == *y);
    };
    return a.kind == b.kind && a.value == b.value &&
           a.parameterId == b.parameterId &&
           (a.kind != Binary || a.token.kind == b.token.kind) &&
           equal(a.left, b.left) && equal(a.right, b.right);
  }
};

struct GenericParameterInfo {
  GenericParameterId id = 0;
  Token name;
  bool pack = false;
  bool value = false;
  GenericConstraintSet constraints = 0;
  std::optional<NamePath> constraintName;
  ConceptId conceptId = 0;
  std::shared_ptr<const SemanticType> defaultType;
  std::shared_ptr<const GenericValueExpression> defaultValue;
  // Semantics-resolved projection from the public class argument list.
  // Empty denotes an ordinary positional parameter. For a pack, the final
  // component selects the start of a tail, including an empty tail.
  std::vector<std::size_t> typeArgumentPath;
};

struct CompileTimeValue {
  enum Kind {
    Unknown,
    UInt64,
    Parameter,
  };

  [[nodiscard]] static CompileTimeValue uint64(std::uint64_t value) {
    return CompileTimeValue{.kind = UInt64, .value = value};
  }

  [[nodiscard]] static CompileTimeValue
  parameter(GenericParameterId parameterId) {
    return CompileTimeValue{.kind = Parameter, .parameterId = parameterId};
  }

  friend bool operator==(const CompileTimeValue &a, const CompileTimeValue &b) {
    return a.kind == b.kind && a.value == b.value &&
           a.parameterId == b.parameterId &&
           ((!a.expression && !b.expression) ||
            (a.expression && b.expression && *a.expression == *b.expression));
  }

  Kind kind = Unknown;
  std::uint64_t value = 0;
  GenericParameterId parameterId = 0;
  // Share the declaration-bound owned representation used by generic defaults.
  std::shared_ptr<const GenericValueExpression> expression;
};

[[nodiscard]] CompileTimeValue substituteCompileTimeValue(
    const CompileTimeValue &value,
    const std::unordered_map<GenericParameterId, CompileTimeValue>
        &substitution);

enum class ArrayExtentEvaluationError {
  None,
  NonLiteral,
  Overflow,
  Underflow,
  ZeroDivisor,
};

struct ArrayExtentEvaluation {
  std::optional<std::uint64_t> value;
  ArrayExtentEvaluationError error = ArrayExtentEvaluationError::None;
  const Token *token = nullptr;
};

[[nodiscard]] ArrayExtentEvaluation
evaluateArrayExtent(const ArrayExtentExpr &expression);

enum class ValueCategory {
  Value,
  Place,
};

enum class AccessMode {
  ReadOnly,
  Mutable,
};

enum class OwnershipKind {
  Value,
  Borrowed,
  Unique,
  Shared,
};

enum class DropKind {
  Trivial,
  Lexical,
};

enum class ConcurrencyCapabilityPolicy : std::uint8_t {
  Structural,
  Denied,
  Required,
  UnsafeAsserted,
  UnsafeConditional,
};

struct ConcurrencyCapabilities {
  bool transferCapable = false;
  bool shareCapable = false;
};

// Only lambdas in a generic context carry enclosing arguments. Keep these
// off the common type representation and share the immutable argument lists
// when a type is copied between semantic analysis, HIR and MIR.
struct LambdaEnclosingArguments {
  std::vector<SemanticType> classTypes;
  std::vector<SemanticType> functionTypes;
  std::vector<CompileTimeValue> classValues;
  std::vector<CompileTimeValue> functionValues;

  friend bool operator==(const LambdaEnclosingArguments &,
                         const LambdaEnclosingArguments &);
};

class LambdaTypeContext {
public:
  LambdaTypeContext() = default;
  explicit LambdaTypeContext(LambdaEnclosingArguments arguments);

  [[nodiscard]] const LambdaEnclosingArguments &arguments() const;
  template <class Transform> void transform(Transform transform);

  friend bool operator==(const LambdaTypeContext &a,
                         const LambdaTypeContext &b);

private:
  std::shared_ptr<const LambdaEnclosingArguments> storage;
};

// The argument types of one type. Copies share one immutable list, so copying a
// type or comparing two copies costs the same however deep it is. A list that
// handed out mutable access to its elements is copied instead.
class SemanticTypeList {
public:
  using Items = std::vector<SemanticType>;
  using value_type = SemanticType;
  using size_type = std::size_t;
  using iterator = Items::iterator;
  using const_iterator = Items::const_iterator;

  SemanticTypeList() = default;
  SemanticTypeList(Items items);
  SemanticTypeList(std::initializer_list<SemanticType> items);
  template <class Iterator> SemanticTypeList(Iterator first, Iterator last);
  SemanticTypeList(const SemanticTypeList &other);
  SemanticTypeList(SemanticTypeList &&other) noexcept = default;
  SemanticTypeList &operator=(const SemanticTypeList &other);
  SemanticTypeList &operator=(SemanticTypeList &&other) noexcept;

  operator const Items &() const { return items(); }
  [[nodiscard]] const Items &items() const;
  [[nodiscard]] bool empty() const;
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] const_iterator begin() const;
  [[nodiscard]] const_iterator end() const;
  [[nodiscard]] const SemanticType &operator[](std::size_t index) const;
  [[nodiscard]] const SemanticType &at(std::size_t index) const;
  [[nodiscard]] const SemanticType &front() const;
  [[nodiscard]] const SemanticType &back() const;
  [[nodiscard]] const SemanticType *data() const;

  [[nodiscard]] iterator begin();
  [[nodiscard]] iterator end();
  [[nodiscard]] SemanticType &operator[](std::size_t index);
  [[nodiscard]] SemanticType &at(std::size_t index);
  [[nodiscard]] SemanticType &front();
  [[nodiscard]] SemanticType &back();
  [[nodiscard]] SemanticType *data();

  void push_back(SemanticType type);
  SemanticType &emplace_back(SemanticType type);
  template <class Iterator>
  void insert(const_iterator where, Iterator first, Iterator last);
  template <class Iterator> void assign(Iterator first, Iterator last);
  void reserve(std::size_t count);
  void resize(std::size_t count);
  void clear() { storage.reset(); }

  friend bool operator==(const SemanticTypeList &a, const SemanticTypeList &b);

private:
  struct Storage;
  // The elements, unshared.
  Items &own();
  Items &expose();
  std::shared_ptr<Storage> storage;
};

struct SemanticType {
  enum Kind {
    Unknown,
    Void,
    Int8,
    Int16,
    Int32,
    Int64,
    UInt8,
    UInt16,
    UInt32,
    UInt64,
    Float,
    Double,
    Bool,
    Char,
    StringView,
    CString,
    NullPtr,
    RawPointer,
    Array,
    Class,
    Enum,
    Reference,
    UniqueOwner,
    SharedPointer,
    TypeParameter,
    TypePack,
    TypeName,
    Function,
    FunctionItem,
    NativeFunction,
    Lambda,
    FunctionSignature,
  };

  SemanticType(Kind kind = Unknown) : kind(kind) {}
  SemanticType(Kind kind, std::vector<SemanticType> arguments)
      : kind(kind), arguments(std::move(arguments)) {}

  [[nodiscard]] static std::optional<SemanticType>
  nativeCScalarType(NativeCScalarKind requested, const TargetInfo &target) {
    const auto info = target.nativeCScalar(requested);
    if (!info) {
      return std::nullopt;
    }
    SemanticType type;
    switch (info->valueKind) {
    case TargetScalarKind::Bool:
      type.kind = Bool;
      break;
    case TargetScalarKind::Int8:
      type.kind = Int8;
      break;
    case TargetScalarKind::Int16:
      type.kind = Int16;
      break;
    case TargetScalarKind::Int32:
      type.kind = Int32;
      break;
    case TargetScalarKind::Int64:
      type.kind = Int64;
      break;
    case TargetScalarKind::UInt8:
      type.kind = UInt8;
      break;
    case TargetScalarKind::UInt16:
      type.kind = UInt16;
      break;
    case TargetScalarKind::UInt32:
      type.kind = UInt32;
      break;
    case TargetScalarKind::UInt64:
      type.kind = UInt64;
      break;
    case TargetScalarKind::Float32:
      type.kind = Float;
      break;
    case TargetScalarKind::Float64:
      type.kind = Double;
      break;
    default:
      return std::nullopt;
    }
    if (target.fixedCScalarIdentity(info->valueKind) != info->declarationKind) {
      type.nativeCScalar = info->declarationKind;
    }
    return type;
  }

  [[nodiscard]] static SemanticType
  classType(ClassId id, std::vector<SemanticType> arguments = {},
            std::vector<CompileTimeValue> valueArguments = {}) {
    SemanticType type(Class, std::move(arguments));
    type.classId = id;
    type.valueArguments = std::move(valueArguments);
    return type;
  }

  [[nodiscard]] static SemanticType typeParameter(GenericParameterId id) {
    SemanticType type(TypeParameter);
    type.genericParameterId = id;
    return type;
  }

  [[nodiscard]] static SemanticType functionSignature(
      SemanticType result, std::vector<SemanticType> parameters,
      ReceiverMutability receiver = ReceiverMutability::ReadOnly) {
    parameters.insert(parameters.begin(), std::move(result));
    SemanticType type(FunctionSignature, std::move(parameters));
    type.signatureReceiver = receiver;
    return type;
  }

  [[nodiscard]] static SemanticType
  enumType(EnumId id, std::vector<SemanticType> arguments = {},
           std::vector<CompileTimeValue> valueArguments = {}) {
    SemanticType type(Enum, std::move(arguments));
    type.enumId = id;
    type.valueArguments = std::move(valueArguments);
    return type;
  }

  [[nodiscard]] static SemanticType typePack(GenericParameterId id) {
    SemanticType type(TypePack);
    type.genericParameterId = id;
    return type;
  }

  [[nodiscard]] static SemanticType
  concreteTypePack(GenericParameterId id, std::vector<SemanticType> elements) {
    SemanticType type(TypePack, std::move(elements));
    type.genericParameterId = id;
    type.concretePack = true;
    return type;
  }

  // Canonical argument lists contain expanded concrete elements, retaining
  // only symbolic packs until their declaration parameters are substituted.
  static void appendExpandedArgument(std::vector<SemanticType> &arguments,
                                     SemanticType argument) {
    if (argument.kind == TypePack && argument.concretePack) {
      for (SemanticType &element : argument.arguments) {
        appendExpandedArgument(arguments, std::move(element));
      }
    } else {
      arguments.emplace_back(std::move(argument));
    }
  }

  [[nodiscard]] static SemanticType typeName(ClassId id) {
    SemanticType type(TypeName);
    type.classId = id;
    return type;
  }

  [[nodiscard]] static SemanticType
  functionItemType(FunctionId id, SemanticType returnType,
                   std::span<const SemanticType> parameterTypes) {
    SemanticType type(FunctionItem);
    type.functionId = id;
    type.arguments.reserve(parameterTypes.size() + 1);
    type.arguments.emplace_back(std::move(returnType));
    type.arguments.insert(type.arguments.end(), parameterTypes.begin(),
                          parameterTypes.end());
    return type;
  }

  [[nodiscard]] bool hasFunctionItemShape() const {
    return kind == FunctionItem && functionId != 0 && !arguments.empty();
  }

  [[nodiscard]] const SemanticType *functionItemReturnType() const {
    return hasFunctionItemShape() ? &arguments.front() : nullptr;
  }

  [[nodiscard]] std::span<const SemanticType>
  functionItemParameterTypes() const {
    return hasFunctionItemShape()
               ? std::span<const SemanticType>(arguments).subspan(1)
               : std::span<const SemanticType>{};
  }

  [[nodiscard]] static SemanticType
  nativeFunctionType(SemanticType returnType,
                     std::span<const SemanticType> parameterTypes) {
    SemanticType type(NativeFunction);
    type.arguments.reserve(parameterTypes.size() + 1);
    type.arguments.emplace_back(std::move(returnType));
    type.arguments.insert(type.arguments.end(), parameterTypes.begin(),
                          parameterTypes.end());
    return type;
  }

  [[nodiscard]] bool hasNativeFunctionShape() const {
    return kind == NativeFunction && !arguments.empty();
  }

  // The existing scalar/owner null-initialization conversions. UniqueOwner
  // remains an ownership-assignment rule, not an ordinary value conversion.
  [[nodiscard]] bool acceptsNullInitialization() const {
    return kind == CString || hasNativeFunctionShape() ||
           ((kind == RawPointer || kind == UniqueOwner) &&
            arguments.size() == 1);
  }

  [[nodiscard]] bool hasCThreadEntryShape() const {
    return kind == NativeFunction && arguments.size() == 2 &&
           arguments[0] == SemanticType::Int32 &&
           arguments[1] == rawPointerTo(SemanticType::Void);
  }

  [[nodiscard]] CThreadCallbackKind cThreadCallbackKind() const {
    if (hasCThreadEntryShape()) {
      return CThreadCallbackKind::ThreadEntry;
    }
    if (kind == NativeFunction && arguments.size() == 1 &&
        arguments[0] == SemanticType::Void) {
      return CThreadCallbackKind::OnceInitializer;
    }
    return CThreadCallbackKind::None;
  }

  [[nodiscard]] const SemanticType *nativeFunctionReturnType() const {
    return hasNativeFunctionShape() ? &arguments.front() : nullptr;
  }

  [[nodiscard]] std::span<const SemanticType>
  nativeFunctionParameterTypes() const {
    return hasNativeFunctionShape()
               ? std::span<const SemanticType>(arguments).subspan(1)
               : std::span<const SemanticType>{};
  }

  [[nodiscard]] static SemanticType
  lambdaType(LambdaId id, SemanticType returnType,
             std::span<const SemanticType> parameterTypes,
             std::span<const SemanticType> captureTypes,
             std::span<const SemanticType> classTypeArguments = {},
             std::span<const SemanticType> functionTypeArguments = {},
             std::span<const CompileTimeValue> classValueArguments = {},
             std::span<const CompileTimeValue> functionValueArguments = {}) {
    SemanticType type(Lambda);
    type.lambdaId = id;
    type.lambdaParameterCount = parameterTypes.size();
    type.lambdaCaptureCount = captureTypes.size();
    type.arguments.reserve(1 + parameterTypes.size() + captureTypes.size());
    type.arguments.emplace_back(std::move(returnType));
    type.arguments.insert(type.arguments.end(), parameterTypes.begin(),
                          parameterTypes.end());
    type.arguments.insert(type.arguments.end(), captureTypes.begin(),
                          captureTypes.end());
    if (!classTypeArguments.empty() || !functionTypeArguments.empty() ||
        !classValueArguments.empty() || !functionValueArguments.empty()) {
      type.lambdaContext = LambdaTypeContext({
          .classTypes = {classTypeArguments.begin(), classTypeArguments.end()},
          .functionTypes = {functionTypeArguments.begin(),
                            functionTypeArguments.end()},
          .classValues = {classValueArguments.begin(),
                          classValueArguments.end()},
          .functionValues = {functionValueArguments.begin(),
                             functionValueArguments.end()},
      });
    }
    return type;
  }

  [[nodiscard]] bool hasLambdaShape() const {
    return kind == Lambda && !arguments.empty() &&
           lambdaParameterCount <= arguments.size() - 1 &&
           lambdaCaptureCount == arguments.size() - 1 - lambdaParameterCount;
  }

  [[nodiscard]] const SemanticType *lambdaReturnType() const {
    return hasLambdaShape() ? &arguments.front() : nullptr;
  }

  [[nodiscard]] const SemanticType *callableReturnType() const {
    if (const auto *result = lambdaReturnType())
      return result;
    if (const auto *result = functionItemReturnType())
      return result;
    if (const auto *result = nativeFunctionReturnType())
      return result;
    return kind == FunctionSignature && !arguments.empty() ? &arguments.front()
                                                           : nullptr;
  }

  [[nodiscard]] std::span<const SemanticType> lambdaParameterTypes() const {
    return hasLambdaShape() ? std::span<const SemanticType>(arguments).subspan(
                                  1, lambdaParameterCount)
                            : std::span<const SemanticType>{};
  }

  [[nodiscard]] std::span<const SemanticType> lambdaCaptureTypes() const {
    return hasLambdaShape() ? std::span<const SemanticType>(arguments).subspan(
                                  1 + lambdaParameterCount, lambdaCaptureCount)
                            : std::span<const SemanticType>{};
  }

  [[nodiscard]] std::span<const SemanticType> lambdaClassTypeArguments() const {
    return lambdaContext.arguments().classTypes;
  }

  [[nodiscard]] std::span<const SemanticType>
  lambdaFunctionTypeArguments() const {
    return lambdaContext.arguments().functionTypes;
  }

  [[nodiscard]] std::span<const CompileTimeValue>
  lambdaClassValueArguments() const {
    return lambdaContext.arguments().classValues;
  }

  [[nodiscard]] std::span<const CompileTimeValue>
  lambdaFunctionValueArguments() const {
    return lambdaContext.arguments().functionValues;
  }

  [[nodiscard]] static SemanticType arrayOf(SemanticType element,
                                            std::uint64_t length) {
    SemanticType type(Array, {std::move(element)});
    type.arrayLength = length;
    return type;
  }

  [[nodiscard]] static SemanticType arrayOf(SemanticType element,
                                            CompileTimeValue length) {
    SemanticType type(Array, {std::move(element)});
    if (length.kind == CompileTimeValue::UInt64) {
      type.arrayLength = length.value;
    } else if (length.kind == CompileTimeValue::Parameter) {
      type.arrayLengthParameterId = length.parameterId;
    }
    return type;
  }

  [[nodiscard]] static SemanticType
  referenceTo(SemanticType referent, AccessMode access = AccessMode::ReadOnly) {
    SemanticType type(Reference, {std::move(referent)});
    type.referenceAccess = access;
    return type;
  }

  [[nodiscard]] static SemanticType
  rawPointerTo(SemanticType pointee, AccessMode access = AccessMode::Mutable) {
    SemanticType type(RawPointer, {std::move(pointee)});
    type.pointerAccess = access;
    return type;
  }

  [[nodiscard]] static SemanticType uniqueOwnerOf(SemanticType pointee) {
    return SemanticType(UniqueOwner, {std::move(pointee)});
  }

  [[nodiscard]] static SemanticType sharedPointerTo(SemanticType pointee) {
    return SemanticType(SharedPointer, {std::move(pointee)});
  }

  friend bool operator==(const SemanticType &, const SemanticType &) = default;

  // Equality compares the members in this order, so the cheap ones come first.
  Kind kind;
  NativeCScalarKind nativeCScalar = NativeCScalarKind::None;
  ClassId classId = 0;
  EnumId enumId = 0;
  GenericParameterId genericParameterId = 0;
  FunctionId functionId = 0;
  LambdaId lambdaId = 0;
  std::uint64_t lambdaParameterCount = 0;
  std::uint64_t lambdaCaptureCount = 0;
  std::uint64_t arrayLength = 0;
  GenericParameterId arrayLengthParameterId = 0;
  AccessMode referenceAccess = AccessMode::ReadOnly;
  AccessMode pointerAccess = AccessMode::Mutable;
  ReceiverMutability signatureReceiver = ReceiverMutability::ReadOnly;
  bool concretePack = false;
  // An associated type projection `Concept<X>::name` whose argument X is
  // still open: an opaque TypeParameter with no parameter identity, the
  // concept and the member's position, and X as its only argument. It is
  // reduced to the conformance block's type once X becomes concrete.
  ConceptId projectionConcept = 0;
  std::uint32_t projectionMember = 0;
  SemanticTypeList arguments;
  std::vector<CompileTimeValue> valueArguments;
  LambdaTypeContext lambdaContext;

  [[nodiscard]] bool isAssociatedTypeProjection() const {
    return kind == TypeParameter && projectionConcept != 0;
  }
};

struct SemanticTypeList::Storage {
  Items items;
  // Someone may still hold mutable access to an element.
  bool exposed = false;
};

inline SemanticTypeList::SemanticTypeList(Items items) {
  if (!items.empty())
    storage = std::make_shared<Storage>(std::move(items));
}
inline SemanticTypeList::SemanticTypeList(
    std::initializer_list<SemanticType> items)
    : SemanticTypeList(Items(items)) {}
template <class Iterator>
SemanticTypeList::SemanticTypeList(Iterator first, Iterator last)
    : SemanticTypeList(Items(first, last)) {}
inline SemanticTypeList::SemanticTypeList(const SemanticTypeList &other)
    : storage(other.storage && other.storage->exposed
                  ? std::make_shared<Storage>(other.storage->items)
                  : other.storage) {}
inline SemanticTypeList &
SemanticTypeList::operator=(const SemanticTypeList &other) {
  return *this = SemanticTypeList(other);
}
inline SemanticTypeList &
SemanticTypeList::operator=(SemanticTypeList &&other) noexcept {
  // The old list may own `other`, so it goes last.
  const auto old = std::exchange(storage, std::move(other.storage));
  return *this;
}
inline const SemanticTypeList::Items &SemanticTypeList::items() const {
  static const Items none;
  return storage ? storage->items : none;
}
inline bool SemanticTypeList::empty() const { return items().empty(); }
inline std::size_t SemanticTypeList::size() const { return items().size(); }
inline SemanticTypeList::const_iterator SemanticTypeList::begin() const {
  return items().begin();
}
inline SemanticTypeList::const_iterator SemanticTypeList::end() const {
  return items().end();
}
inline const SemanticType &
SemanticTypeList::operator[](std::size_t index) const {
  return items()[index];
}
inline const SemanticType &SemanticTypeList::at(std::size_t index) const {
  return items().at(index);
}
inline const SemanticType &SemanticTypeList::front() const {
  return items().front();
}
inline const SemanticType &SemanticTypeList::back() const {
  return items().back();
}
inline const SemanticType *SemanticTypeList::data() const {
  return items().data();
}
inline SemanticTypeList::Items &SemanticTypeList::own() {
  if (!storage)
    storage = std::make_shared<Storage>();
  else if (storage.use_count() != 1)
    storage = std::make_shared<Storage>(storage->items);
  return storage->items;
}
inline SemanticTypeList::Items &SemanticTypeList::expose() {
  auto &result = own();
  storage->exposed = true;
  return result;
}
inline SemanticTypeList::iterator SemanticTypeList::begin() {
  return expose().begin();
}
inline SemanticTypeList::iterator SemanticTypeList::end() {
  return expose().end();
}
inline SemanticType &SemanticTypeList::operator[](std::size_t index) {
  return expose()[index];
}
inline SemanticType &SemanticTypeList::at(std::size_t index) {
  return expose().at(index);
}
inline SemanticType &SemanticTypeList::front() { return expose().front(); }
inline SemanticType &SemanticTypeList::back() { return expose().back(); }
inline SemanticType *SemanticTypeList::data() { return expose().data(); }
inline void SemanticTypeList::push_back(SemanticType type) {
  own().push_back(std::move(type));
}
inline SemanticType &SemanticTypeList::emplace_back(SemanticType type) {
  return expose().emplace_back(std::move(type));
}
template <class Iterator>
void SemanticTypeList::insert(const_iterator where, Iterator first,
                              Iterator last) {
  const auto offset = where - items().begin();
  Items added(first, last);
  auto &target = own();
  target.insert(target.begin() + offset, std::make_move_iterator(added.begin()),
                std::make_move_iterator(added.end()));
  if (target.empty())
    storage.reset();
}
template <class Iterator>
void SemanticTypeList::assign(Iterator first, Iterator last) {
  *this = SemanticTypeList(first, last);
}
inline void SemanticTypeList::reserve(std::size_t count) {
  if (count != 0)
    own().reserve(count);
}
inline void SemanticTypeList::resize(std::size_t count) { own().resize(count); }
inline bool operator==(const SemanticTypeList &a, const SemanticTypeList &b) {
  return a.storage == b.storage || a.items() == b.items();
}

inline bool operator==(const LambdaEnclosingArguments &,
                       const LambdaEnclosingArguments &) = default;

inline bool operator==(const LambdaTypeContext &a, const LambdaTypeContext &b) {
  return a.storage == b.storage || a.arguments() == b.arguments();
}

inline LambdaTypeContext::LambdaTypeContext(LambdaEnclosingArguments arguments)
    : storage(std::make_shared<const LambdaEnclosingArguments>(
          std::move(arguments))) {}

inline const LambdaEnclosingArguments &LambdaTypeContext::arguments() const {
  static const LambdaEnclosingArguments empty;
  return storage ? *storage : empty;
}

template <class Transform>
void LambdaTypeContext::transform(Transform transform) {
  if (storage) {
    auto updated = std::make_shared<LambdaEnclosingArguments>(*storage);
    transform(*updated);
    storage = std::move(updated);
  }
}

// A declaration-bound monotone predicate over concurrency facts. Source concept
// expressions are resolved once in semantics; concrete HIR/MIR retain the typed
// leaves and replay this same graph rather than consulting source spellings.
struct CapabilityConditionNode {
  enum class Kind { Transfer, Share, Conjunction, Disjunction };
  Kind kind = Kind::Transfer;
  SemanticType type = SemanticType::Unknown;
  std::size_t left = static_cast<std::size_t>(-1);
  std::size_t right = static_cast<std::size_t>(-1);
  friend bool operator==(const CapabilityConditionNode &,
                         const CapabilityConditionNode &) = default;
};
struct CapabilityCondition {
  std::vector<CapabilityConditionNode> nodes;
  friend bool operator==(const CapabilityCondition &,
                         const CapabilityCondition &) = default;
};

template <typename Query>
[[nodiscard]] std::optional<bool>
evaluateCapabilityCondition(const CapabilityCondition &condition, Query query) {
  if (condition.nodes.empty() || condition.nodes.size() > 256)
    return std::nullopt;
  std::vector<bool> values;
  for (const auto &node : condition.nodes) {
    using Kind = CapabilityConditionNode::Kind;
    if (node.kind == Kind::Transfer || node.kind == Kind::Share) {
      if (node.left != static_cast<std::size_t>(-1) ||
          node.right != static_cast<std::size_t>(-1))
        return std::nullopt;
      const auto facts = query(node.type);
      if (!facts)
        return std::nullopt;
      values.push_back(node.kind == Kind::Transfer ? facts->transferCapable
                                                   : facts->shareCapable);
    } else if (node.kind == Kind::Conjunction ||
               node.kind == Kind::Disjunction) {
      if (node.type != SemanticType::Unknown || node.left >= values.size() ||
          node.right >= values.size())
        return std::nullopt;
      values.push_back(node.kind == Kind::Conjunction
                           ? values[node.left] && values[node.right]
                           : values[node.left] || values[node.right]);
    } else {
      return std::nullopt;
    }
  }
  return values.back();
}

struct AppliedConceptRequirement {
  ConceptId conceptId = 0;
  const ConceptApplication *syntax = nullptr;
  std::vector<SemanticType> arguments;
  const ConstraintExpression *expression = nullptr;
  std::size_t expressionApplication = ConstraintExpressionNode::invalidIndex;
  // A direct member requirement written in compiler-trusted source may select
  // a compiler-private member, exactly as a call written there could. Named
  // concept leaves never set it: concept satisfaction is a public predicate.
  bool trustedMemberAccess = false;
  std::optional<std::vector<std::string>> lookupScope;
};

[[nodiscard]] std::optional<CheckedIntegerDomain>
constantIntegerDomain(const SemanticType &type);

// Before any contextual conversion of an unsuffixed positive integer.
[[nodiscard]] inline SemanticType::Kind
defaultIntegerLiteralType(std::uint64_t value) {
  if (value <= INT32_MAX)
    return SemanticType::Int32;
  if (value <= INT64_MAX)
    return SemanticType::Int64;
  return SemanticType::UInt64;
}

[[nodiscard]] std::optional<BinaryFloatFormat>
semanticFloatFormat(const SemanticType &type);

// Context-free initialization conversions already permitted by semantics.
// Literal-dependent integer narrowing is deliberately absent: semantic
// contextual typing must supply its exact selected type before HIR/MIR.
[[nodiscard]] inline bool
isImplicitScalarInitializationConversion(const SemanticType &target,
                                         const SemanticType &source) {
  if (source == SemanticType::NullPtr)
    return target.acceptsNullInitialization();
  const auto from = constantIntegerDomain(source);
  const auto to = constantIntegerDomain(target);
  if ((target == SemanticType::Double &&
       (from.has_value() || source == SemanticType::Float)) ||
      (target == SemanticType::Float && from.has_value()))
    return true;
  if (from && to)
    return from->signedValue == to->signedValue
               ? from->width <= to->width
               : to->signedValue && !from->signedValue &&
                     from->width < to->width;
  return target.kind == SemanticType::RawPointer &&
         source.kind == SemanticType::RawPointer &&
         target.arguments.size() == 1 && source.arguments.size() == 1 &&
         target.arguments.front() == source.arguments.front() &&
         target.pointerAccess == AccessMode::ReadOnly &&
         source.pointerAccess == AccessMode::Mutable;
}

// Whether a value of type `source` can start storage of type `target`. The
// store itself makes an implicit scalar conversion; nothing else changes a
// type.
[[nodiscard]] inline bool isInitializationType(const SemanticType &target,
                                               const SemanticType &source) {
  return source == target ||
         isImplicitScalarInitializationConversion(target, source);
}

// Primitive by-value inputs have no loan or cleanup to transfer across an
// in-place construction preflight. Classes, enums, text and pointers are not
// admitted by representation similarity to a primitive.
[[nodiscard]] inline bool isPassiveScalarValueType(const SemanticType &type) {
  return constantIntegerDomain(type).has_value() ||
         semanticFloatFormat(type).has_value() || type == SemanticType::Bool ||
         type == SemanticType::Char;
}

// Eligible representation families only: semantics separately proves the
// producer, dependency origins and escape boundary for each temporary borrow.
[[nodiscard]] inline bool
isTemporaryBorrowReferentType(const SemanticType &type) {
  return isPassiveScalarValueType(type) || type.kind == SemanticType::Enum ||
         type.kind == SemanticType::Class ||
         type.kind == SemanticType::Lambda ||
         type.kind == SemanticType::FunctionItem ||
         type.kind == SemanticType::StringView;
}

[[nodiscard]] SemanticType semanticIntegerType(CheckedIntegerDomain domain);

// Apply a resolved binder projection; this does not perform name lookup,
// pattern matching, or overload selection in downstream consumers.
[[nodiscard]] inline std::optional<SemanticType>
projectGenericTypeArgument(std::span<const SemanticType> arguments,
                           std::span<const std::size_t> path,
                           GenericParameterId id, bool pack) {
  if (path.empty() || id == 0) {
    return std::nullopt;
  }
  for (std::size_t depth = 0; depth + 1 < path.size(); ++depth) {
    if (path[depth] >= arguments.size()) {
      return std::nullopt;
    }
    arguments = arguments[path[depth]].arguments;
  }
  const std::size_t index = path.back();
  if (!pack) {
    return index < arguments.size() ? std::optional{arguments[index]}
                                    : std::nullopt;
  }
  if (index > arguments.size()) {
    return std::nullopt;
  }
  const auto tail = arguments.subspan(index);
  if (tail.size() == 1 && tail.front().kind == SemanticType::TypePack &&
      !tail.front().concretePack) {
    return tail.front();
  }
  return SemanticType::concreteTypePack(
      id, std::vector<SemanticType>(tail.begin(), tail.end()));
}

// Relocation consumes one complete value into fresh, non-overlapping storage.
// It is not copying, assignment, or permission to invalidate outstanding loans.
// Bitwise is a language eligibility fact; a backend must also prove that its
// concrete representation permits bytewise lifetime creation.
enum class RelocationKind : std::uint8_t { Unavailable, Structural, Bitwise };

struct SemanticTypeTraits {
  OwnershipKind ownership = OwnershipKind::Value;
  DropKind drop = DropKind::Trivial;
  bool copyable = true;
  bool movable = true;
  bool copyAssignable = true;
  bool moveAssignable = true;
  bool containsBorrowedState = false;
  bool transferCapable = true;
  bool shareCapable = true;
  RelocationKind relocation = RelocationKind::Unavailable;

  friend bool operator==(const SemanticTypeTraits &,
                         const SemanticTypeTraits &) = default;
};

// Producer-checked properties of concrete package declarations, indexed by
// their name offset within a source unit whose complete closure was matched.
struct CheckedPackageTypes {
  std::map<std::size_t, SemanticTypeTraits> classes;
};

// Nominal class traits require collected field metadata. Semantic analysis
// records those resolved traits in ExpressionInfo and BindingInfo.
[[nodiscard]] SemanticTypeTraits semanticTraits(const SemanticType &type);

// Only place updates carry an arithmetic domain. Generic numeric bodies
// can select a symbolic type, including an associated-type projection.
class UpdateArithmeticDomain {
public:
  UpdateArithmeticDomain() = default;

  static UpdateArithmeticDomain from(SemanticType type) {
    UpdateArithmeticDomain result;
    if (type != SemanticType::Unknown)
      result.selected = std::make_shared<const SemanticType>(std::move(type));
    return result;
  }

  [[nodiscard]] const SemanticType &type() const {
    static const SemanticType unknown;
    return selected ? *selected : unknown;
  }

  friend bool operator==(const UpdateArithmeticDomain &a,
                         const UpdateArithmeticDomain &b) {
    return a.selected == b.selected ||
           (a.selected && b.selected && *a.selected == *b.selected);
  }

private:
  std::shared_ptr<const SemanticType> selected;
};

struct ExpressionInfo {
  SemanticType type = SemanticType::Unknown;
  ValueCategory category = ValueCategory::Value;
  AccessMode access = AccessMode::ReadOnly;
  SemanticTypeTraits traits{};
  // The frontend-selected arithmetic domain of a built-in place update.
  // Unknown for other expressions; distinct from the destination/result type.
  UpdateArithmeticDomain updateArithmeticType;

  friend bool operator==(const ExpressionInfo &,
                         const ExpressionInfo &) = default;
};

// A declaration of storage owned by the native program. Its symbol is a
// declaration identity, never a GTI initialization or cleanup obligation.
struct ForeignStorageInfo {
  SymbolId symbol = 0;
  SemanticType type = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  std::string externalSymbol;

  friend bool operator==(const ForeignStorageInfo &,
                         const ForeignStorageInfo &) = default;
};

struct BindingInfo {
  SemanticType type = SemanticType::Unknown;
  AccessMode access = AccessMode::ReadOnly;
  SemanticTypeTraits traits{};
  std::optional<ConstantValue> constant;
  bool explicitlyMoved = false;
  SymbolId symbol = 0;
  bool foreignStorage = false;
  bool staticStorage = false;
  bool threadLocal = false;
  bool internalLinkage = false;

  friend bool operator==(const BindingInfo &, const BindingInfo &) = default;
};

} // namespace lang
