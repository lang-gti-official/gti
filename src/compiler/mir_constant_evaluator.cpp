#include "gti/mir_constant_evaluator.h"
#include "gti/failure.h"
#include "gti/lowered_program.h"
#include "gti/macro_inputs.h"
#include "gti/mir_lowering.h"
#include "gti/mir_procedural.h"
#include "gti/mir_verification_cache.h"
#include "gti/mir_verifier.h"
#include "gti/staged_dependency_cache.h"
#include "gti/support.h"
#include "mir_body_verification_key.h"
#include "mir_native_verification.h"
#include "mir_staged_program_codec.h"
#include "mir_verification_queries.h"
#include "mir_verification_session.h"
#include "mir_verification_support.h"
#include "procedural_services.h"
#include "staged_mir_program.h"
#include "staged_region_check.h"
#include "verified_macro_unit.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <llvm/ADT/SmallVector.h>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace lang {
namespace {

bool scalarType(const SemanticType &type) {
  return constantIntegerDomain(type).has_value() ||
         semanticFloatFormat(type).has_value() || type == SemanticType::Bool ||
         type == SemanticType::Char || type == SemanticType::StringView ||
         type == SemanticType::NullPtr;
}

std::optional<TokenKind> operatorToken(MirOperation operation) {
  switch (operation) {
  case MirOperation::Add:
  case MirOperation::AddAssign:
    return TokenKind::PLUS;
  case MirOperation::Subtract:
  case MirOperation::SubtractAssign:
    return TokenKind::MINUS;
  case MirOperation::Multiply:
  case MirOperation::MultiplyAssign:
    return TokenKind::STAR;
  case MirOperation::Divide:
  case MirOperation::DivideAssign:
    return TokenKind::SLASH;
  case MirOperation::Remainder:
  case MirOperation::RemainderAssign:
    return TokenKind::PERCENT;
  case MirOperation::BitwiseAnd:
  case MirOperation::BitwiseAndAssign:
    return TokenKind::AMPERSAND;
  case MirOperation::BitwiseOr:
  case MirOperation::BitwiseOrAssign:
    return TokenKind::PIPE;
  case MirOperation::BitwiseXor:
  case MirOperation::BitwiseXorAssign:
    return TokenKind::CARET;
  case MirOperation::ShiftLeft:
  case MirOperation::ShiftLeftAssign:
    return TokenKind::SHIFT_LEFT;
  case MirOperation::ShiftRight:
  case MirOperation::ShiftRightAssign:
    return TokenKind::SHIFT_RIGHT;
  case MirOperation::Equal:
    return TokenKind::EQUAL_EQUAL;
  case MirOperation::NotEqual:
    return TokenKind::BANG_EQUAL;
  case MirOperation::Less:
    return TokenKind::LESS;
  case MirOperation::LessEqual:
    return TokenKind::LESS_EQUAL;
  case MirOperation::Greater:
    return TokenKind::GREATER;
  case MirOperation::GreaterEqual:
    return TokenKind::GREATER_EQUAL;
  case MirOperation::Positive:
    return TokenKind::PLUS;
  case MirOperation::Negate:
    return TokenKind::MINUS;
  case MirOperation::LogicalNot:
    return TokenKind::BANG;
  case MirOperation::BitwiseNot:
    return TokenKind::TILDE;
  default:
    return std::nullopt;
  }
}

// Type and value structure is bounded separately from calls: constexpr-depth
// counts nested calls only. A type or value nested deeper than this stops the
// request with a resource-limit failure; it is fixed, not configurable, and
// far beyond any type a program spells.
constexpr std::size_t kStructureNestingLimit = 512;
constexpr const char *kStructureNestingDetail =
    "Constant MIR type or value nesting exceeded the fixed limit of 512 "
    "levels.";

class Evaluation {
public:
  bool outsideStorage = false;

  Evaluation(const MirProgram &program, MirConstantLimits limits)
      : program(program), limits(limits) {}

  Evaluation(const StagedMirProgram &staged, MirConstantLimits limits,
             std::size_t *headroom)
      : Evaluation(staged.program(), limits) {
    callHeadroom = headroom;
    verified = true;
  }

  Evaluation(const VerifiedMacroUnit &unit, MirConstantLimits limits,
             MirProceduralRequest *request = nullptr,
             std::size_t *headroom = nullptr)
      : Evaluation(unit.program(), limits) {
    callHeadroom = headroom;
    verified = true;
    procedural = request;
  }

  MirProceduralEvaluation runProcedural(HirFunctionInstanceId root) {
    MirProceduralEvaluation output;
    traceRoot = {MirBodyKind::Function, root};
    struct WorkChargeScope {
      SyntaxArena &arena;
      std::function<void(std::size_t)> previous;
      ~WorkChargeScope() { arena.exchangeWorkCharge(std::move(previous)); }
    } account{procedural->arena,
              procedural->arena.exchangeWorkCharge([&](std::size_t work) {
                // The thrown limit error is never reinterpreted. Outside a
                // syntax operation it escapes every frame, and the request
                // reports no position.
                const TraceFailureScope traced(
                    *this, ConstantEvaluationFailure::ResourceLimit,
                    syntaxOperations
                        ? tracePosition
                        : std::optional<TracePosition>(TracePosition{}),
                    TraceMessage::ProceduralSteps);
                if (!charge(work))
                  throw SyntaxLimitError(
                      &CompileLimits::constexprSteps,
                      "Procedural constexpr-steps limit exceeded.");
              })};
    try {
      for (std::size_t i = 0; i < procedural->types.size(); ++i) {
        // std.macro's handles exist only when some unit imported it.
        if (i >= static_cast<std::size_t>(SyntaxCategory::MacroPackage) &&
            procedural->types[i].kind != SemanticType::Class)
          continue;
        const auto *type = record(procedural->types[i]);
        if (procedural->types[i].kind != SemanticType::Class ||
            (type &&
             type->syntaxKind != static_cast<CompileTimeSyntaxKind>(i + 1)))
          throw SyntaxError("Procedural execution requires exact trusted "
                            "syntax type identities.");
      }
      const auto *entry = program.findFunctionInstance(root);
      if (!entry || !entry->proceduralFunction ||
          entry->parameterTypes.size() != 1 ||
          (entry->parameterTypes.front() != procedural->types[0] &&
           entry->parameterTypes.front() != procedural->types[5]) ||
          entry->returnType != procedural->types[1])
        throw SyntaxError("Procedural MIR requires a tokens or source "
                          "parameter and an expression result.");
      const auto input = entry->parameterTypes.front() == procedural->types[5]
                             ? syntaxValue(RawSource{procedural->input})
                             : syntaxValue(procedural->input);
      const std::array<ConstantValue, 1> arguments{input};
      output.execution = run({MirBodyKind::Function, root}, arguments, {});
      if (output.execution && output.execution.value) {
        output.expression = procedural->arena.seal(
            syntaxHandle<SyntaxExpression>(*output.execution.value));
        output.execution.value.reset();
        output.execution.voidResult = true;
      }
    } catch (const SyntaxLimitError &error) {
      output.execution.value.reset();
      output.execution.voidResult = false;
      output.execution.failure = ConstantEvaluationFailure::ResourceLimit;
      output.execution.exhaustedLimit = error.limit;
      output.execution.detail = error.what();
      output.execution.steps = steps;
    } catch (const SyntaxError &error) {
      output.execution.value.reset();
      output.execution.voidResult = false;
      output.execution.failure = ConstantEvaluationFailure::InvalidOperands;
      output.execution.detail = error.what();
      output.execution.steps = steps;
    }
    output.diagnostic = std::move(syntaxDiagnostic);
    finishStepTrace(output.execution);
    return output;
  }

  MirConstantEvaluation run(MirBodyAddress root,
                            std::span<const ConstantValue> arguments,
                            const std::optional<ConstantValue> &receiver) {
    traceRoot = root;
    auto result = [&] {
      try {
        return runChecked(root, arguments, receiver);
      } catch (StructureNestingExceeded &exceeded) {
        exceeded.failure.steps = steps;
        return std::move(exceeded.failure);
      }
    }();
    // A procedural request finishes its trace once its result is sealed.
    if (!procedural)
      finishStepTrace(result);
    return result;
  }

  MirConstantEvaluation
  runChecked(MirBodyAddress root, std::span<const ConstantValue> arguments,
             const std::optional<ConstantValue> &receiver) {
    // Only a staged program and a macro unit made from one say that the
    // lifetime check accepted this MIR. MIR by itself does not.
    if (program.requiresNativeBorrowProof() && !verified)
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
              .function = root.kind == MirBodyKind::Function ? root.owner : 0,
              .body = root,
              .detail =
                  "Constant execution requires native borrow proof authority"};
    if (!verified) {
      const auto verification = verifyMirProgram(program);
      if (!verification.valid()) {
        return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
                .function = root.kind == MirBodyKind::Function ? root.owner : 0,
                .body = root,
                .detail = "Constant execution requires verified MIR: " +
                          verification.errors.front().message};
      }
    }
    std::vector<ConstantValue> importedArguments;
    std::optional<ConstantValue> importedReceiver;
    if (!procedural) {
      importedArguments.reserve(arguments.size());
      for (const auto &argument : arguments) {
        const TraceFailureScope traced(*this, traceFailure, tracePosition,
                                       TraceMessage::PersistentInput);
        auto imported = transferConstant(argument, Boundary::Import);
        if (!imported)
          return {.failure = imported.failure,
                  .body = root,
                  .detail = "A constant request requires a persistent input."};
        importedArguments.push_back(std::move(*imported.value));
      }
      arguments = importedArguments;
    }
    if (receiver) {
      auto imported = transferConstant(*receiver, Boundary::Import);
      if (!imported)
        return {.failure = imported.failure, .body = root};
      importedReceiver = std::move(imported.value);
    }
    auto result = root.kind == MirBodyKind::Constructor
                      ? construct(root.owner, arguments, 0)
                      : invoke(root.owner, arguments, 0, importedReceiver);
    const auto *function = root.kind == MirBodyKind::Function
                               ? program.findFunctionInstance(root.owner)
                               : nullptr;
    const auto *constructor = root.kind == MirBodyKind::Constructor
                                  ? program.findConstructorInstance(root.owner)
                                  : nullptr;
    const auto *owner =
        constructor ? program.findClassInstance(constructor->owner) : nullptr;
    const auto type = function ? observedType(function->returnType)
                      : owner  ? owner->type
                               : SemanticType::Unknown;
    if (result && !procedural && type != SemanticType::Void &&
        !persistentType(type)) {
      result.value.reset();
      result.failure = ConstantEvaluationFailure::UnsupportedType;
      result.detail = "An object requiring cleanup cannot escape constant "
                      "execution; return a passive value instead.";
    }
    if (result && result.value && !procedural) {
      const TraceFailureScope traced(*this, traceFailure, tracePosition,
                                     TraceMessage::PublishedAddress);
      auto published = transferConstant(*result.value, Boundary::Publish);
      result.value = std::move(published.value);
      if (!result.value) {
        result.failure = published.failure;
        result.detail =
            "A published constexpr address must refer to immutable constexpr "
            "program storage.";
      }
    }
    if (result &&
        std::any_of(heap.begin(), heap.end(), [](const auto &allocation) {
          return allocation->live && !allocation->programStorage;
        })) {
      result.value.reset();
      result.voidResult = false;
      result.failure = ConstantEvaluationFailure::UnsupportedExpression;
      result.detail = "Every constant allocation must be destroyed before "
                      "constant evaluation finishes.";
    }
    result.steps = steps;
    // A bulk charge that would overrun the budget fails where it is made,
    // without a frame of its own; it is still the request's step limit.
    if (result.failure == ConstantEvaluationFailure::ResourceLimit &&
        result.exhaustedLimit == nullptr && stepLimitReached)
      result.exhaustedLimit = &CompileLimits::constexprSteps;
    return result;
  }

private:
  enum class Boundary { Import, Publish };

  ConstantEvaluation transferConstant(const ConstantValue &value,
                                      Boundary boundary,
                                      std::size_t depth = 0) {
    if (nativeStackNearlyExhausted())
      return onFreshNativeStack(
          [&] { return transferConstant(value, boundary, depth); });
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
    if (!aggregate)
      return {.value = value};
    requireStructureDepth(depth);
    if (!charge(1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    if (!aggregate->value)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    const auto &node = *aggregate->value;
    switch (node.kind) {
    case ConstantAggregateKind::TransientPointer:
    case ConstantAggregateKind::TransientReference:
      return boundary == Boundary::Publish
                 ? publishAddress(value, node)
                 : ConstantEvaluation{
                       .failure = ConstantEvaluationFailure::InvalidOperands};
    case ConstantAggregateKind::StaticAddress:
      return boundary == Boundary::Import
                 ? importAddress(node)
                 : ConstantEvaluation{
                       .failure = ConstantEvaluationFailure::InvalidOperands};
    case ConstantAggregateKind::TransientOwner:
    case ConstantAggregateKind::TransientSyntax:
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    case ConstantAggregateKind::Array:
    case ConstantAggregateKind::Object:
    case ConstantAggregateKind::PayloadEnum:
      break;
    }

    std::optional<ConstantAggregate> updated;
    for (std::size_t index = 0; index < node.elements.size(); ++index) {
      const auto &element = node.elements[index];
      auto mapped = transferConstant(element, boundary, depth + 1);
      if (!mapped)
        return mapped;
      if (*mapped.value != element) {
        if (!updated)
          updated = node;
        updated->elements[index] = std::move(*mapped.value);
      }
    }
    for (std::size_t index = 0; index < node.fields.size(); ++index) {
      const auto &field = node.fields[index].value;
      auto mapped = transferConstant(field, boundary, depth + 1);
      if (!mapped)
        return mapped;
      if (*mapped.value != field) {
        if (!updated)
          updated = node;
        updated->fields[index].value = std::move(*mapped.value);
      }
    }
    return {.value =
                updated
                    ? ConstantValue{makeConstantAggregate(std::move(*updated))}
                    : value};
  }

  bool persistentType(const SemanticType &type, std::size_t depth = 0) const {
    requireStructureDepth(depth);
    if (type.kind == SemanticType::UniqueOwner)
      return false;
    if (type.kind == SemanticType::Reference ||
        type.kind == SemanticType::RawPointer)
      return isReadOnlyConstantAddressType(type);
    if (type.kind == SemanticType::Class) {
      const auto *instance = record(type);
      if (!instance || instance->syntaxKind != CompileTimeSyntaxKind::None ||
          instance->requiresActiveCleanup || instance->destructor)
        return false;
      return std::all_of(instance->declaredFields.begin(),
                         instance->declaredFields.end(),
                         [&](const auto &field) {
                           return persistentType(field.type, depth + 1);
                         });
    }
    if (const auto *enumeration = program.findPayloadEnum(type)) {
      if (enumeration->requiresActiveCleanup ||
          enumeration->traits.containsBorrowedState)
        return false;
      for (const auto &variant : enumeration->variants)
        for (const auto &field : variant.payloadTypes)
          if (!persistentType(field, depth + 1))
            return false;
      return true;
    }
    return std::all_of(type.arguments.begin(), type.arguments.end(),
                       [&](const auto &argument) {
                         return persistentType(argument, depth + 1);
                       });
  }

  const SemanticType &observedType(const SemanticType &type) const {
    return type.kind == SemanticType::Reference && type.arguments.size() == 1
               ? type.arguments.front()
               : type;
  }

  bool observedStorageType(const SemanticType &type) const {
    return readOnlyErasedReference(type) || storageType(observedType(type));
  }

  bool isErasedObject(const SemanticType &type) const {
    const auto *instance =
        type.kind == SemanticType::Class ? record(type) : nullptr;
    return instance && instance->compilerCapability ==
                           CompilerCapabilityTypeKind::ErasedObject;
  }

  bool readOnlyErasedReference(const SemanticType &type) const {
    return type.kind == SemanticType::Reference &&
           type.referenceAccess == AccessMode::ReadOnly &&
           isErasedObject(observedType(type));
  }

  // Whether a place is storable depends only on its immutable MIR type and
  // access, so one answer serves every instruction that touches the place.
  // Places live in the program's bodies for the whole request.
  bool supportedPlace(const MirPlace &place) const {
    const auto [found, inserted] = supportedPlaces.try_emplace(&place, false);
    if (inserted) {
      const bool supported =
          observedStorageType(place.type) ||
          (place.access == AccessMode::ReadOnly && isErasedObject(place.type));
      // Computing the answer may have rehashed the table.
      supportedPlaces[&place] = supported;
      return supported;
    }
    return found->second;
  }

  // Every evaluated place access asks for its record. Instances are grouped
  // by a structural digest once, so a lookup compares complete types only
  // among its few digest-equal candidates instead of the whole program.
  // A structural digest of the identities equal types must share. It need
  // not separate every pair of unequal types: each use confirms a candidate
  // with complete type equality.
  static std::uint64_t typeDigest(const SemanticType &type) {
    const auto mix = [](std::uint64_t seed, std::uint64_t value) {
      return (seed ^ value) * 0x9E3779B97F4A7C15ull + (seed >> 29);
    };
    auto digest = mix(static_cast<std::uint64_t>(type.kind), type.classId);
    digest = mix(digest, type.enumId);
    digest = mix(digest, type.lambdaId);
    digest = mix(digest, type.arrayLength);
    digest = mix(digest, static_cast<std::uint64_t>(type.referenceAccess));
    for (const auto &argument : type.arguments)
      digest = mix(digest, typeDigest(argument));
    return digest;
  }

  const MirClassInstance *record(const SemanticType &type) const {
    if (!recordsIndexed) {
      recordsIndexed = true;
      const auto &instances = program.classInstances();
      records.reserve(instances.size());
      for (const auto &instance : instances)
        records[typeDigest(instance.type)].push_back(&instance);
    }
    const auto group = records.find(typeDigest(type));
    if (group == records.end())
      return nullptr;
    // Program order decides between equal types, as the linear search did.
    for (const auto *instance : group->second) {
      if (instance->type == type)
        return instance;
    }
    return nullptr;
  }

  // The answer for a whole type is fixed for a request, and aggregates ask
  // for it on each access. Nested queries carry a depth bound and are not
  // shared, so a remembered answer is exactly the uncached one.
  bool storageType(const SemanticType &type, std::size_t depth = 0) const {
    if (depth != 0)
      return storageTypeUncached(type, depth);
    auto &known = storageTypes[typeDigest(type)];
    for (const auto &[candidate, storable] : known) {
      if (candidate == type)
        return storable;
    }
    const bool storable = storageTypeUncached(type, 0);
    // The nested queries above never add to this table.
    known.emplace_back(type, storable);
    return storable;
  }

  bool storageTypeUncached(const SemanticType &type, std::size_t depth) const {
    // A type that contains itself (through an owner or a payload) has no
    // finite constant representation here; refuse it as unsupported rather
    // than walking it to the structure limit.
    if (std::any_of(
            storageTypesEntered.begin(), storageTypesEntered.end(),
            [&](const SemanticType *entered) { return *entered == type; }))
      return false;
    storageTypesEntered.push_back(&type);
    struct Leave {
      std::vector<const SemanticType *> &entered;
      ~Leave() { entered.pop_back(); }
    } leave{storageTypesEntered};
    if (const auto *instance = record(type);
        instance && instance->syntaxKind != CompileTimeSyntaxKind::None)
      return syntaxType(type);
    if (scalarType(type))
      return true;
    if (type.kind == SemanticType::Enum) {
      if (const auto *payload = program.findPayloadEnum(type)) {
        requireStructureDepth(depth);
        if (payload->traits.containsBorrowedState)
          return false;
        for (const auto &variant : payload->variants)
          for (const auto &field : variant.payloadTypes)
            if (!storageType(field, depth + 1))
              return false;
        return true;
      }
      const auto *enumeration = program.findIntegralEnum(type);
      return enumeration &&
             constantIntegerDomain(enumeration->underlyingType).has_value();
    }
    requireStructureDepth(depth);
    if (type.kind == SemanticType::UniqueOwner)
      return type.arguments.size() == 1 &&
             storageType(type.arguments[0], depth + 1);
    if (type.kind == SemanticType::TypePack)
      return type.concretePack &&
             std::all_of(type.arguments.begin(), type.arguments.end(),
                         [&](const auto &element) {
                           return storageType(element, depth + 1);
                         });
    if (type.kind == SemanticType::Array)
      return type.arguments.size() == 1 && type.arrayLengthParameterId == 0 &&
             storageType(type.arguments[0], depth + 1);
    // A raw pointer is a request-local value; its pointee is checked where
    // it is accessed, so a node may point at its own class.
    if (type.kind == SemanticType::RawPointer)
      return type.arguments.size() == 1;
    if (type.kind != SemanticType::Class)
      return false;
    const auto *instance = record(type);
    if (!instance ||
        instance->compilerCapability != CompilerCapabilityTypeKind::None ||
        instance->kind == ClassKind::Union || instance->polymorphic ||
        !instance->bases.empty() || !instance->structuralBases.empty() ||
        instance->lifecycleBoundBorrowCarrier)
      return false;
    // A checked reference field is stored as a request-local designator of
    // its referent (formReference). Like a raw pointer, its referent is
    // checked where it is accessed, so a cursor may refer to its own class.
    // A carrier whose cleanup still uses its borrow stays excluded above.
    return std::all_of(instance->declaredFields.begin(),
                       instance->declaredFields.end(),
                       [&](const MirClassFieldInfo &field) {
                         if (field.type.kind == SemanticType::Reference)
                           return field.type.arguments.size() == 1;
                         return storageType(field.type, depth + 1);
                       });
  }

  struct Frame;
  struct RetiredProjection {
    MirPlaceRootKind root;
    std::size_t cell;
    std::size_t epoch;
    std::vector<MirPlaceProjection> path;
  };
  struct Allocation {
    SemanticType type;
    std::optional<ConstantValue> value;
    std::size_t epoch = 1;
    bool live = true;
    std::size_t units = 1;
    std::vector<RetiredProjection> retired;
    // Whole places whose object was destroyed or taken, by its new epoch.
    std::vector<RetiredProjection> destroyed;
    // Raw storage from the constant byte provider. Bytes are untyped until
    // the region is first viewed as T*; it then holds independently
    // addressable slots of T, each vacant until an object is constructed.
    bool raw = false;
    std::uint64_t bytes = 0;
    std::uint64_t alignment = 1;
    bool typed = false;
    std::vector<std::optional<ConstantValue>> slots;
    std::vector<std::size_t> slotEpochs;
    // Program storage materialized from its verified initializer. It lives
    // for the whole request and is never released.
    bool programStorage = false;
    SymbolId constantStorageSymbol = 0;
    bool containsConstantAddresses = false;
  };
  // A checked reference designates an existing constant cell and a resolved
  // field/index path, never a target address. Frames live throughout nested
  // calls; an internal returned reference must designate an enclosing frame.
  // Resolving indices at formation preserves the source's once-formed place.
  struct Location {
    Frame *frame = nullptr;
    MirPlaceRootKind root = MirPlaceRootKind::Binding;
    std::size_t cell = 0;
    std::size_t epoch = 0;
    std::vector<MirPlaceProjection> path;
    const SemanticType *type = nullptr;
    AccessMode access = AccessMode::ReadOnly;
    std::size_t allocation = 0;
    // One plus the raw-region slot index; zero for every other storage.
    std::size_t slot = 0;
    // Erasure hides the type from source; the executor keeps the original
    // typed designator so restoration can validate it without reinterpreting
    // storage. Copies and reborrows retain both the designator and this bit.
    bool erased = false;
  };
  // A raw pointer designates an element of a typed raw region, the start of
  // an untyped region, or one ordinary place (offset zero only).
  struct PointerBase {
    Location location;
    std::size_t regionEpoch = 0;
    bool untyped = false;
    // An element of a raw region, which pointer arithmetic may move. Any
    // other base designates exactly one place (offset zero).
    bool element = false;
    // The executing frame that owns a frame-local place, or zero. A pointer
    // outlives its frame only as a dangling value that no access accepts.
    std::size_t frameSerial = 0;
    // An element of a fixed array: location designates the array, and
    // pointer arithmetic may move within [0, arrayLength].
    std::uint64_t arrayLength = 0;
    bool arrayElement = false;
  };

  struct Loan {
    Location location;
    bool active = true;
  };

  struct Frame {
    const MirBody &body;
    MirBodyAddress address;
    std::vector<std::optional<ConstantValue>> values;
    std::vector<std::optional<ConstantValue>> places;
    std::vector<std::optional<Loan>> loans;
    // The designation an ended loan held. Only a live successor loan formed
    // from a place rooted at the ended loan may still resolve through it.
    std::vector<std::optional<Location>> endedLoans;
    std::vector<std::optional<Location>> references;
    std::vector<std::optional<Location>> valueReferences;
    std::vector<std::size_t> placeEpochs;
    std::vector<std::size_t> valueEpochs;
    std::vector<bool> liveDrops;
    std::vector<RetiredProjection> retired;
    // Whole places whose object was destroyed or taken, by its new epoch.
    std::vector<RetiredProjection> destroyed;
    MirBlockId block = 0;
    MirInstructionId instruction = 0;
    std::optional<ConstantValue> receiver;
    std::optional<Location> receiverOrigin;
    AccessMode receiverAccess = AccessMode::ReadOnly;
    std::size_t receiverEpoch = 1;
    std::size_t serial = 0;
  };

  // Set while locating the operand of a raw address-of.
  bool formingAddress = false;

  // A frame-local pointer base is usable only while its frame executes.
  bool baseAlive(const PointerBase &base) const {
    return base.frameSerial == 0 || liveFrames.contains(base.frameSerial);
  }

  MirConstantEvaluation fail(const Frame &frame,
                             ConstantEvaluationFailure failure,
                             std::string detail = {}) const {
    if (procedural && detail.empty() &&
        (failure == ConstantEvaluationFailure::UnsupportedExpression ||
         failure == ConstantEvaluationFailure::NonConstantReference))
      detail = procedural::outsideProfile;
    return {.failure = failure,
            .function = frame.address.kind == MirBodyKind::Function
                            ? frame.address.owner
                            : 0,
            .body = frame.address,
            .block = frame.block,
            .instruction = frame.instruction,
            .detail = std::move(detail)};
  }

  MirConstantEvaluation stopAt(const Frame &frame,
                               const MirConstructorInstance &callee) const {
    auto failed = fail(frame, ConstantEvaluationFailure::RuntimeOnlyCall);
    failed.runtimeConstructor = callee.id;
    return failed;
  }

  // Locating an operand charges the path it follows through loans and
  // references. A resource limit reached there, such as the step limit,
  // reports as itself wherever the operation reports `otherwise` for an
  // operand it cannot use, so the limit is never hidden as another failure.
  MirConstantEvaluation operandFailure(const Frame &frame,
                                       ConstantEvaluationFailure located,
                                       ConstantEvaluationFailure otherwise) {
    return fail(frame, located == ConstantEvaluationFailure::ResourceLimit
                           ? located
                           : otherwise);
  }

  MirConstantEvaluation stepLimitFailure(const Frame &frame) {
    auto result = fail(frame, ConstantEvaluationFailure::ResourceLimit,
                       "Constant MIR execution-step limit exceeded.");
    result.exhaustedLimit = &CompileLimits::constexprSteps;
    stepLimitReached = true;
    return result;
  }

  // Thrown where a type or value nests deeper than kStructureNestingLimit and
  // caught by run(), which reports it at the innermost executing frame.
  struct StructureNestingExceeded {
    MirConstantEvaluation failure;
  };
  void requireStructureDepth(std::size_t depth) const {
    if (depth < kStructureNestingLimit)
      return;
    MirConstantEvaluation failure{.failure =
                                      ConstantEvaluationFailure::ResourceLimit,
                                  .detail = kStructureNestingDetail};
    if (!activeFrames.empty()) {
      failure =
          fail(*activeFrames.back(), ConstantEvaluationFailure::ResourceLimit,
               kStructureNestingDetail);
    }
    throw StructureNestingExceeded{std::move(failure)};
  }

  // limits.callDepth is what remains of the request's configured depth after
  // any enclosing staged evaluations; the caller names the configured value.
  MirConstantEvaluation depthLimitFailure(const Frame &frame) {
    auto result = fail(frame, ConstantEvaluationFailure::ResourceLimit,
                       "The constexpr call depth exceeded the compiler limit.");
    result.exhaustedLimit = &CompileLimits::constexprDepth;
    return result;
  }

  // A terminal failure stops the request with the message the operation would
  // report at run time. This is the trusted operation's own compile-time
  // meaning, bound by its declaration identity, not a rule for any wrapper.
  MirConstantEvaluation terminalFailure(Frame &frame,
                                        const MirInstruction &instruction) {
    if (instruction.intrinsic != IntrinsicKind::Panic)
      return fail(frame, ConstantEvaluationFailure::Panicked,
                  procedural::terminalMessage(instruction.intrinsic));
    if (instruction.operands.size() != 1)
      return fail(frame, ConstantEvaluationFailure::InvalidOperands);
    auto text = operand(frame, instruction.operands.front());
    if (!text)
      return fail(frame, text.failure);
    const auto *bytes = constantText(*text.value);
    if (!bytes)
      return fail(frame, ConstantEvaluationFailure::InvalidOperands);
    return fail(frame, ConstantEvaluationFailure::Panicked,
                std::string(*bytes));
  }

  MirConstantEvaluation throughCall(MirConstantEvaluation result,
                                    const Frame &caller) const {
    procedural::throughCall(program, result,
                            {caller.address, caller.block, caller.instruction});
    return result;
  }

  // Different MIR projections of one binding may have distinct place IDs.
  // Projections share the canonical whole-root cell. Immutable aggregate
  // values are replaced along the indexed path on assignment, so copying an
  // array never creates a mutable alias to another binding.
  MirPlaceId cell(const Frame &frame, MirPlaceId id) const {
    const auto *place = frame.body.findPlace(id);
    if (place == nullptr)
      return 0;
    // The canonical root of a place is a property of its body alone.
    const auto [found, inserted] = canonicalCells.try_emplace(place, 0);
    if (inserted) {
      const auto canonical = canonicalCell(frame, *place);
      canonicalCells[place] = canonical;
      return canonical;
    }
    return found->second;
  }

  MirPlaceId canonicalCell(const Frame &frame, const MirPlace &input) const {
    const auto *place = &input;
    if (place == nullptr || !supportedPlace(*place) ||
        (place->root != MirPlaceRootKind::Binding &&
         place->root != MirPlaceRootKind::Temporary)) {
      return 0;
    }
    for (const auto &candidate : frame.body.places) {
      if (candidate.root == place->root && candidate.projections.empty() &&
          candidate.binding == place->binding &&
          candidate.temporary == place->temporary &&
          supportedPlace(candidate)) {
        return candidate.id;
      }
    }
    return 0;
  }

  std::optional<ConstantValue> &storage(const Location &location) {
    if (location.allocation && location.slot)
      return heap[location.allocation - 1]->slots[location.slot - 1];
    if (location.allocation)
      return heap[location.allocation - 1]->value;
    if (location.root == MirPlaceRootKind::This)
      return location.frame->receiver;
    if (location.root == MirPlaceRootKind::Value)
      return location.frame->values[location.cell];
    return location.frame->places[location.cell];
  }

  std::size_t &epoch(const Location &location) {
    if (location.allocation && location.slot)
      return heap[location.allocation - 1]->slotEpochs[location.slot - 1];
    if (location.allocation)
      return heap[location.allocation - 1]->epoch;
    if (location.root == MirPlaceRootKind::This)
      return location.frame->receiverEpoch;
    if (location.root == MirPlaceRootKind::Value)
      return location.frame->valueEpochs[location.cell];
    return location.frame->placeEpochs[location.cell];
  }

  std::vector<RetiredProjection> &retired(const Location &location) {
    return location.allocation ? heap[location.allocation - 1]->retired
                               : location.frame->retired;
  }

  std::vector<RetiredProjection> &destroyed(const Location &location) {
    return location.allocation ? heap[location.allocation - 1]->destroyed
                               : location.frame->destroyed;
  }

  // End a place's object other than by a move. Both leave the storage empty,
  // but only a moved-out place may be assigned again; this one needs a new
  // object constructed in it first.
  void endObject(const Location &location) {
    storage(location).reset();
    const auto ended = ++epoch(location);
    if (location.slot)
      return; // A slot is assignable only while it holds an object.
    auto &places = destroyed(location);
    std::erase_if(places, [&](const auto &item) {
      return item.root == location.root && item.cell == location.cell;
    });
    places.push_back({location.root, location.cell, ended, {}});
  }
  bool movedOut(const Location &location) {
    return !location.slot && location.path.empty() &&
           location.epoch == epoch(location) && !storage(location) &&
           std::ranges::none_of(destroyed(location), [&](const auto &item) {
             return item.root == location.root && item.cell == location.cell &&
                    item.epoch == location.epoch;
           });
  }

  static bool pathPrefix(std::span<const MirPlaceProjection> left,
                         std::span<const MirPlaceProjection> right) {
    return left.size() <= right.size() &&
           std::equal(left.begin(), left.end(), right.begin());
  }

  // A place whose last projection selects a stored-reference field
  // designates that field's referent, as a reference binding does, unless
  // `shell` asks for the field itself (binding it at initialization).
  ConstantEvaluation locate(Frame &frame, MirPlaceId id, Location &location,
                            bool writing = false, bool shell = false,
                            bool successor = false) {
    const auto *place = frame.body.findPlace(id);
    if (!place || !supportedPlace(*place))
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    const MirPlace *binding = nullptr;
    if (place->root == MirPlaceRootKind::Loan && successor && !writing &&
        place->loan < frame.loans.size() && !frame.loans[place->loan] &&
        place->loan < frame.endedLoans.size() &&
        frame.endedLoans[place->loan]) {
      // A successor loan was formed from this place after its root loan
      // ended, as a range element loan re-parents a dereference result.
      const auto &ended = *frame.endedLoans[place->loan];
      if (!charge(ended.path.size()))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      location = ended;
    } else if (place->root == MirPlaceRootKind::Loan) {
      if (place->loan >= frame.loans.size() || !frame.loans[place->loan])
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      const auto &loan = *frame.loans[place->loan];
      if (writing && !loan.active)
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      if (!charge(loan.location.path.size()))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      location = loan.location;
    } else if (place->root == MirPlaceRootKind::This) {
      if (frame.receiverOrigin) {
        if (!charge(frame.receiverOrigin->path.size()))
          return {.failure = ConstantEvaluationFailure::ResourceLimit};
        location = *frame.receiverOrigin;
      } else {
        const auto *aggregate =
            frame.receiver
                ? std::get_if<ConstantAggregateValue>(&*frame.receiver)
                : nullptr;
        const auto *owner =
            aggregate && aggregate->value && aggregate->value->exactType
                ? record(*aggregate->value->exactType)
                : nullptr;
        if (!owner)
          return {.failure = ConstantEvaluationFailure::UnsupportedType};
        location = {.frame = &frame,
                    .root = MirPlaceRootKind::This,
                    .epoch = frame.receiverEpoch,
                    .type = &owner->type,
                    .access = frame.receiverAccess};
      }
    } else if (place->root == MirPlaceRootKind::Value) {
      if (place->value == 0 || place->value >= frame.values.size())
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      if (place->value < frame.valueReferences.size() &&
          frame.valueReferences[place->value]) {
        if (!charge(frame.valueReferences[place->value]->path.size()))
          return {.failure = ConstantEvaluationFailure::ResourceLimit};
        location = *frame.valueReferences[place->value];
      } else {
        location = {.frame = &frame,
                    .root = MirPlaceRootKind::Value,
                    .cell = place->value,
                    .epoch = frame.valueEpochs[place->value],
                    .type = &observedType(
                        frame.body.findValue(place->value)->info.type),
                    .access = place->access};
      }
    } else if (place->root == MirPlaceRootKind::Symbol && place->capture == 0) {
      const auto located = storageLocation(*place, location);
      if (located.failure != ConstantEvaluationFailure::None)
        return located;
    } else {
      const auto root = cell(frame, id);
      if (!root) {
        return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
      }
      binding = frame.body.findPlace(root);
      if (root < frame.references.size() && frame.references[root]) {
        if (!charge(frame.references[root]->path.size()))
          return {.failure = ConstantEvaluationFailure::ResourceLimit};
        location = *frame.references[root];
      } else {
        location = {.frame = &frame,
                    .cell = root,
                    .epoch = frame.placeEpochs[root],
                    .type = &observedType(binding->type),
                    .access = binding->type.kind == SemanticType::Reference
                                  ? binding->type.referenceAccess
                                  : binding->access};
      }
    }
    // Root/loan/receiver permission and field declarations determine what
    // may be written. MirPlace::access also describes a particular expression's
    // read access; it is not the maximum permission of a checked referent.
    const SemanticType *projectedType = location.type;
    for (std::size_t index = 0; index < place->projections.size(); ++index) {
      if (!charge(1))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      auto projection = place->projections[index];
      if (projection.kind == MirProjectionKind::Dereference && index == 0 &&
          binding && binding->type.kind == SemanticType::Reference)
        continue;
      if (projection.kind == MirProjectionKind::Dereference && projectedType &&
          projectedType->kind == SemanticType::Reference) {
        location.type = projectedType;
        const auto stored = readLocation(location);
        if (!stored)
          return stored;
        Location target;
        const auto resolved = resolveReference(*stored.value, target);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return resolved;
        location = std::move(target);
        projectedType = location.type;
        continue;
      }
      if (projection.kind == MirProjectionKind::Dereference && projectedType &&
          projectedType->kind == SemanticType::UniqueOwner) {
        location.type = projectedType;
        const auto owner = readLocation(location);
        if (!owner)
          return owner;
        Location target;
        const auto object =
            pointee(*owner.value, *projectedType, target, location.access);
        if (!object)
          return object;
        location = std::move(target);
        projectedType = location.type;
        continue;
      }
      if (projection.kind == MirProjectionKind::PackElement) {
        if (!projectedType || projectedType->kind != SemanticType::TypePack ||
            !projectedType->concretePack || !projection.constantIndex ||
            *projection.constantIndex >= projectedType->arguments.size())
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
        projectedType = &projectedType->arguments[*projection.constantIndex];
        projection.kind = MirProjectionKind::Index;
      } else if (projection.kind == MirProjectionKind::Index) {
        if (!projectedType || projectedType->kind != SemanticType::Array ||
            projectedType->arguments.size() != 1)
          return {.failure = ConstantEvaluationFailure::UnsupportedType};
        const std::uint64_t length = projectedType->arrayLength;
        projectedType = &projectedType->arguments.front();
        if (projection.index != 0) {
          if (projection.index >= frame.values.size() ||
              !frame.values[projection.index])
            return {.failure = ConstantEvaluationFailure::NonConstantReference};
          projection.constantIndex =
              constantUnsignedMagnitude(*frame.values[projection.index]);
          projection.index = 0;
          // Forming an address keeps the index's bounds check (a read
          // finds a missing element where it reads).
          if (formingAddress && projection.constantIndex &&
              *projection.constantIndex >= length)
            return {.failure = ConstantEvaluationFailure::InvalidOperands};
          projection.selection = 0;
        }
        if (!projection.constantIndex)
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
      } else if (projection.kind == MirProjectionKind::Field) {
        const auto *owner = projectedType ? record(*projectedType) : nullptr;
        if (!owner)
          return {.failure = ConstantEvaluationFailure::UnsupportedType};
        const auto field = std::find_if(
            owner->declaredFields.begin(), owner->declaredFields.end(),
            [&](const auto &candidate) {
              return candidate.symbol == projection.field;
            });
        if (field == owner->declaredFields.end())
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
        projectedType = &field->type;
        if (field->access == AccessMode::ReadOnly)
          location.access = AccessMode::ReadOnly;
      } else if (projection.kind == MirProjectionKind::RawDereference ||
                 projection.kind == MirProjectionKind::RawIndex) {
        // Raw access designates the object a constant pointer names; the
        // verifier owns the unsafe obligation, execution owns its validity.
        if (!projectedType || projectedType->kind != SemanticType::RawPointer)
          return {.failure = ConstantEvaluationFailure::UnsupportedType};
        location.type = projectedType;
        const auto pointer = readLocation(location);
        if (!pointer)
          return pointer;
        std::int64_t extra = 0;
        if (projection.kind == MirProjectionKind::RawIndex) {
          std::optional<std::int64_t> index;
          if (projection.index != 0 && projection.index < frame.values.size() &&
              frame.values[projection.index])
            index = signedOffset(*frame.values[projection.index]);
          else if (projection.constantIndex &&
                   *projection.constantIndex <=
                       static_cast<std::uint64_t>(
                           std::numeric_limits<std::int64_t>::max()))
            index = static_cast<std::int64_t>(*projection.constantIndex);
          if (!index)
            return {.failure = ConstantEvaluationFailure::NonConstantReference};
          extra = *index;
        }
        Location target;
        const auto resolved =
            resolvePointer(*pointer.value, extra, target, true);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return resolved;
        if (!target.type)
          return {.failure = ConstantEvaluationFailure::UnsupportedType};
        location = std::move(target);
        projectedType = location.type;
        continue;
      } else {
        return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
      }
      location.path.push_back(projection);
    }
    if (!shell && projectedType &&
        projectedType->kind == SemanticType::Reference &&
        !place->projections.empty() &&
        place->projections.back().kind == MirProjectionKind::Field) {
      location.type = projectedType;
      const auto stored = readLocation(location);
      if (!stored)
        return stored;
      Location target;
      const auto resolved = resolveReference(*stored.value, target);
      if (resolved.failure != ConstantEvaluationFailure::None)
        return resolved;
      location = std::move(target);
    }
    const auto &type = observedType(place->type);
    if (!shell && isErasedObject(type)) {
      if (!location.erased || location.access != AccessMode::ReadOnly)
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
    } else {
      if (location.erased)
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      location.type = &type;
    }
    // locate's success has no value; callers distinguish it by failure.
    return {};
  }

  // Program storage lives for the whole request. Its verified constexpr
  // data is available directly. An ordinary initializer present in the
  // closure runs once before its storage becomes read-only.
  ConstantEvaluation storageLocation(const MirPlace &place,
                                     Location &location) {
    auto found = programStorage.find(place.symbol);
    if (found == programStorage.end()) {
      const auto *storage = findMirConstantStorage(program, place.symbol);
      if (storage) {
        const auto *step =
            program.programInitializationPlan().findStepForSymbol(place.symbol);
        const auto &type = storage->type;
        if (!persistentType(type))
          return {.failure = ConstantEvaluationFailure::UnsupportedType};
        if (!charge(1) || heap.size() >= limits.allocations)
          return {.failure = ConstantEvaluationFailure::ResourceLimit};
        // The program verifier checked the data constant. Keep its address
        // descriptors in storage and restore them when a value is read, so
        // resolving an address never recursively initializes a referent.
        heap.push_back(std::make_unique<Allocation>(Allocation{
            .type = type,
            .units = 0,
            .programStorage = true,
            .constantStorageSymbol = place.symbol,
            .containsConstantAddresses =
                !constantAddressDependencies(*step->dataConstant).empty()}));
        const auto stored = storeAllocation(heap.size(), *step->dataConstant);
        if (!stored)
          return {.failure = stored.failure};
        found = programStorage.emplace(place.symbol, heap.size()).first;
      }
    }
    if (found == programStorage.end() && initializingStorage) {
      if (!charge(1) || heap.size() >= limits.allocations)
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      heap.push_back(std::make_unique<Allocation>(
          Allocation{.type = observedType(place.type),
                     .units = 0,
                     .programStorage = true}));
      found = programStorage.emplace(place.symbol, heap.size()).first;
    }
    if (found == programStorage.end()) {
      const MirBody *owner = nullptr;
      const auto defines = [&](const MirBody &body) {
        return std::any_of(
            body.places.begin(), body.places.end(),
            [&](const MirPlace &candidate) {
              return candidate.symbol == place.symbol &&
                     candidate.projections.empty() &&
                     (candidate.root == MirPlaceRootKind::Symbol ||
                      candidate.root == MirPlaceRootKind::Binding);
            });
      };
      for (const auto &instance : program.classInstances())
        if (!owner && defines(instance.staticFieldInitializers))
          owner = &instance.staticFieldInitializers;
      if (!owner && defines(program.module()))
        owner = &program.module();
      // Storage without an initializer body in this program stays outside
      // the profile, as before, rather than becoming an authoritative error.
      if (!owner) {
        outsideStorage = true;
        return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
      }
      if (std::find(initializedStorageBodies.begin(),
                    initializedStorageBodies.end(),
                    owner) != initializedStorageBodies.end())
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      initializedStorageBodies.push_back(owner);
      const auto *enclosing = initializingStorage;
      initializingStorage = owner;
      const auto result = executeBody(
          *owner,
          {owner == &program.module() ? MirBodyKind::Module
                                      : MirBodyKind::StaticFieldInitializers,
           0},
          SemanticType::Void, {}, {}, {}, 1);
      initializingStorage = enclosing;
      if (!result && !result.voidResult)
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      found = programStorage.find(place.symbol);
      if (found == programStorage.end())
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
    }
    auto &storage = *heap[found->second - 1];
    location = {.epoch = storage.epoch,
                .type = &storage.type,
                .access = initializingStorage && !storage.constantStorageSymbol
                              ? AccessMode::Mutable
                              : AccessMode::ReadOnly,
                .allocation = found->second};
    return {};
  }

  ConstantEvaluation locateOperand(Frame &frame, const MirOperand &input,
                                   Location &location) {
    if (input.kind == MirOperandKind::Loan) {
      if (input.loan >= frame.loans.size() || !frame.loans[input.loan])
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      const auto &loan = *frame.loans[input.loan];
      if (input.place) {
        const auto *formed = frame.body.findLoan(input.loan);
        const auto result = locate(frame, input.place, location, false, false,
                                   formed && formed->source == input.place);
        if (result.failure != ConstantEvaluationFailure::None)
          return result;
      } else {
        if (!charge(loan.location.path.size()))
          return {.failure = ConstantEvaluationFailure::ResourceLimit};
        location = loan.location;
      }
      if (loan.location.access == AccessMode::ReadOnly || !loan.active)
        location.access = AccessMode::ReadOnly;
      return {};
    }
    if (input.place)
      return locate(frame, input.place, location,
                    input.kind == MirOperandKind::BorrowWrite);
    if (input.kind == MirOperandKind::Value && input.value != 0 &&
        input.value < frame.values.size()) {
      if (input.value < frame.valueReferences.size() &&
          frame.valueReferences[input.value]) {
        if (!charge(frame.valueReferences[input.value]->path.size()))
          return {.failure = ConstantEvaluationFailure::ResourceLimit};
        location = *frame.valueReferences[input.value];
      } else {
        location = {.frame = &frame,
                    .root = MirPlaceRootKind::Value,
                    .cell = input.value,
                    .epoch = frame.valueEpochs[input.value],
                    .type = &observedType(input.type)};
      }
      return {};
    }
    return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
  }

  bool charge(std::size_t amount) {
    // A failed bulk charge adds nothing, so the request reports the steps
    // made before it, at the frame that is executing (none outside a body).
    if (traceSteps && amount != 0)
      traceStep(amount, steps,
                activeFrames.empty() ? nullptr : activeFrames.back());
    if (amount > limits.steps - std::min(steps, limits.steps)) {
      stepLimitReached = true;
      return false;
    }
    steps += amount;
    return true;
  }

  // ---------------------------------------------------------------- raw memory

  ConstantValue pointerValue(const SemanticType &type, std::size_t base,
                             std::int64_t offset) {
    ConstantAggregate node{.kind = ConstantAggregateKind::TransientPointer,
                           .identity = base,
                           .exactType =
                               std::make_shared<const SemanticType>(type)};
    node.elements.push_back(makeConstantInteger(
        {.negative = offset < 0,
         .magnitude = offset < 0 ? static_cast<std::uint64_t>(-(offset + 1)) + 1
                                 : static_cast<std::uint64_t>(offset)},
        {.width = 64, .signedValue = true}));
    return makeConstantAggregate(std::move(node));
  }

  struct DecodedPointer {
    std::size_t base = 0; // zero: null
    std::int64_t offset = 0;
  };

  std::optional<DecodedPointer>
  decodePointer(const ConstantValue &value) const {
    if (std::holds_alternative<NullConstant>(value))
      return DecodedPointer{};
    const auto *node = std::get_if<ConstantAggregateValue>(&value);
    if (!node || !node->value ||
        node->value->kind != ConstantAggregateKind::TransientPointer ||
        node->value->elements.size() != 1 ||
        node->value->identity > pointerBases.size())
      return std::nullopt;
    const auto *offset =
        std::get_if<ConstantInteger>(&node->value->elements[0]);
    if (!offset)
      return std::nullopt;
    const auto magnitude = static_cast<std::int64_t>(offset->magnitude);
    return DecodedPointer{node->value->identity,
                          offset->negative ? -magnitude : magnitude};
  }

  ConstantEvaluation convertPointer(const ConstantValue &value,
                                    const SemanticType &type) {
    const auto decoded = decodePointer(value);
    if (!decoded)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (const auto *node = std::get_if<ConstantAggregateValue>(&value);
        node && node->value && node->value->exactType &&
        *node->value->exactType == type)
      return {.value = value};
    // Only the pointee's access may differ implicitly; a different pointee is
    // an explicit raw conversion (convertRawPointer).
    if (const auto *node = std::get_if<ConstantAggregateValue>(&value);
        node && node->value && node->value->exactType &&
        (node->value->exactType->kind != SemanticType::RawPointer ||
         node->value->exactType->arguments != type.arguments))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    return {.value = pointerValue(type, decoded->base, decoded->offset)};
  }

  // ----------------------------------------------------- stored references

  // A stored-reference field holds a designator of the referent it was bound
  // to, never a copy. The designator outlives neither that referent's frame
  // nor its allocation generation; every access through it is re-validated.
  ConstantValue referenceValue(const SemanticType &type, std::size_t base) {
    ConstantAggregate node{.kind = ConstantAggregateKind::TransientReference,
                           .identity = base,
                           .exactType =
                               std::make_shared<const SemanticType>(type)};
    return makeConstantAggregate(std::move(node));
  }

  ConstantEvaluation formReference(const Location &referent,
                                   const SemanticType &type) {
    if (type.kind != SemanticType::Reference || type.arguments.size() != 1 ||
        (referent.erased != isErasedObject(type.arguments[0])) ||
        (type.referenceAccess == AccessMode::Mutable &&
         referent.access != AccessMode::Mutable))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (!charge(1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    PointerBase base{.location = referent};
    base.location.access = type.referenceAccess;
    if (referent.allocation)
      base.regionEpoch = heap[referent.allocation - 1]->epoch;
    else if (referent.frame)
      base.frameSerial = referent.frame->serial;
    referenceBases.push_back(std::move(base));
    return {.value = referenceValue(type, referenceBases.size())};
  }

  // Resolves a stored reference to the referent location it designates.
  ConstantEvaluation resolveReference(const ConstantValue &value,
                                      Location &location) {
    const auto *node = std::get_if<ConstantAggregateValue>(&value);
    if (!node || !node->value ||
        node->value->kind != ConstantAggregateKind::TransientReference ||
        node->value->identity == 0 ||
        node->value->identity > referenceBases.size())
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    const auto &base = referenceBases[node->value->identity - 1];
    if (!baseAlive(base))
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    if (base.location.allocation) {
      const auto &region = *heap[base.location.allocation - 1];
      if (!region.live || region.epoch != base.regionEpoch)
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
    }
    if (!charge(base.location.path.size() + 1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    location = base.location;
    return {};
  }

  ConstantEvaluation convertReference(const ConstantValue &value,
                                      const SemanticType &type) {
    const auto *node = std::get_if<ConstantAggregateValue>(&value);
    if (!node || !node->value ||
        node->value->kind != ConstantAggregateKind::TransientReference ||
        !node->value->exactType ||
        node->value->exactType->kind != SemanticType::Reference ||
        node->value->exactType->arguments != type.arguments ||
        (type.referenceAccess == AccessMode::Mutable &&
         node->value->exactType->referenceAccess != AccessMode::Mutable))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (*node->value->exactType == type)
      return {.value = value};
    return {.value = referenceValue(type, node->value->identity)};
  }

  ConstantEvaluation publishAddress(const ConstantValue &value,
                                    const ConstantAggregate &node) {
    if (!node.exactType || !isReadOnlyConstantAddressType(*node.exactType))
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    const auto &type = *node.exactType;
    const PointerBase *base = nullptr;
    std::int64_t offset = 0;
    if (type.kind == SemanticType::Reference) {
      if (node.kind != ConstantAggregateKind::TransientReference ||
          node.identity == 0 || node.identity > referenceBases.size())
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      base = &referenceBases[node.identity - 1];
    } else {
      const auto pointer = decodePointer(value);
      if (!pointer)
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      if (!pointer->base)
        return {.value = ConstantValue{NullConstant{}}};
      base = &pointerBases[pointer->base - 1];
      offset = pointer->offset;
    }
    const auto &location = base->location;
    if (!location.allocation || location.slot || location.frame ||
        !baseAlive(*base) || base->untyped || base->element || offset < 0 ||
        (!base->arrayElement && offset != 0))
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    const auto &region = *heap[location.allocation - 1];
    if (!region.constantStorageSymbol || !region.live ||
        region.epoch != base->regionEpoch || region.epoch != location.epoch)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};

    ConstantStorageAddress address{.symbol = region.constantStorageSymbol};
    for (const auto &part : location.path) {
      if (part.kind == MirProjectionKind::Field) {
        address.path.push_back({.field = part.field});
      } else if (part.kind == MirProjectionKind::Index && part.constantIndex &&
                 !part.selection) {
        address.path.push_back({.index = *part.constantIndex});
      } else {
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      }
    }
    if (base->arrayElement)
      address.arrayOffset = static_cast<std::uint64_t>(offset);
    if (!charge(address.path.size() + 1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    const auto verified = resolveMirConstantAddress(program, address, type);
    if (!verified || verified->erased != location.erased)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    return {
        .value = makeConstantAggregate(
            {.kind = ConstantAggregateKind::StaticAddress,
             .exactType = node.exactType,
             .staticAddress = std::make_shared<const ConstantStorageAddress>(
                 std::move(address))})};
  }

  ConstantEvaluation importAddress(const ConstantAggregate &node) {
    if (!node.exactType || !isStaticAddressConstant(node, *node.exactType))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    const auto &type = *node.exactType;
    const auto &address = *node.staticAddress;
    const auto verified = resolveMirConstantAddress(program, address, type);
    if (!verified)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    if (!charge(address.path.size() + 1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    Location location;
    const auto located = storageLocation(*verified->storage, location);
    if (located.failure != ConstantEvaluationFailure::None)
      return located;
    if (!heap[location.allocation - 1]->constantStorageSymbol)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    for (const auto &part : address.path)
      location.path.push_back(
          part.field ? MirPlaceProjection{.kind = MirProjectionKind::Field,
                                          .field = part.field}
                     : MirPlaceProjection{.kind = MirProjectionKind::Index,
                                          .constantIndex = part.index});
    location.type = verified->referent;
    location.erased = verified->erased;
    if (type.kind == SemanticType::Reference)
      return formReference(location, type);
    const auto offset = address.arrayOffset.value_or(0);
    if (offset >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    const auto regionEpoch = heap[location.allocation - 1]->epoch;
    pointerBases.push_back(
        {.location = std::move(location),
         .regionEpoch = regionEpoch,
         .arrayLength =
             address.arrayOffset ? verified->types.back()->arrayLength : 0,
         .arrayElement = address.arrayOffset.has_value()});
    return {.value = pointerValue(type, pointerBases.size(),
                                  static_cast<std::int64_t>(offset))};
  }

  std::optional<std::uint64_t> slotCount(const Allocation &region) const {
    if (!region.typed)
      return std::nullopt;
    return region.slots.size();
  }

  std::optional<ObjectLayout> layoutOf(const SemanticType &type) const {
    if (!limits.objectLayout)
      return std::nullopt;
    auto layout = limits.objectLayout(type);
    if (!layout || !layout->valid)
      return std::nullopt;
    return layout;
  }

  // Gives an untyped raw region its object type on its first typed view.
  ConstantEvaluation typeRegion(Allocation &region,
                                const SemanticType &element) {
    if (region.typed)
      return region.type == element
                 ? ConstantEvaluation{.value = true}
                 : ConstantEvaluation{
                       .failure = ConstantEvaluationFailure::UnsupportedType};
    const auto layout = layoutOf(element);
    if (!layout || layout->size == 0 || region.bytes % layout->size != 0 ||
        layout->alignment > region.alignment)
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    const auto count = region.bytes / layout->size;
    if (count > limits.heapUnits - std::min(heapUnits, limits.heapUnits) ||
        !charge(count))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    heapUnits += count;
    region.units += count;
    region.type = element;
    region.typed = true;
    region.slots.assign(count, std::nullopt);
    region.slotEpochs.assign(count, 1);
    return {.value = true};
  }

  // Resolves a pointer plus an element offset to the place it designates.
  // A typed-region element may be formed one past the end but not accessed.
  ConstantEvaluation resolvePointer(const ConstantValue &value,
                                    std::int64_t extra, Location &location,
                                    bool access) {
    const auto decoded = decodePointer(value);
    if (!decoded || decoded->base == 0)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    const auto &base = pointerBases[decoded->base - 1];
    if (!baseAlive(base))
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    if ((extra > 0 && decoded->offset > max - extra) ||
        (extra < 0 && decoded->offset < min - extra))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    const std::int64_t offset = decoded->offset + extra;
    if (base.location.allocation) {
      auto &region = *heap[base.location.allocation - 1];
      if (!region.live || region.epoch != base.regionEpoch)
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      if (access && region.constantStorageSymbol) {
        const auto &pointer = *std::get<ConstantAggregateValue>(value).value;
        if (!pointer.exactType ||
            !isReadOnlyConstantAddressType(*pointer.exactType))
          return {.failure = ConstantEvaluationFailure::NonConstantReference};
      }
      if (region.raw && (base.element || base.untyped)) {
        if (base.untyped || !region.typed)
          return {.failure =
                      access ? ConstantEvaluationFailure::NonConstantReference
                             : ConstantEvaluationFailure::None};
        const auto count = static_cast<std::int64_t>(region.slots.size());
        if (offset < 0 || offset > count || (access && offset == count))
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
        if (offset == count)
          return {};
        location = {.epoch = region.slotEpochs[offset],
                    .type = &region.type,
                    .access = AccessMode::Mutable,
                    .allocation = base.location.allocation,
                    .slot = static_cast<std::size_t>(offset) + 1};
        location.cell = static_cast<std::size_t>(offset);
        return {};
      }
    }
    if (base.arrayElement) {
      // One past the last element may be formed but not accessed.
      const auto count = static_cast<std::int64_t>(base.arrayLength);
      if (offset < 0 || offset > count || (access && offset == count))
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      if (offset == count)
        return {};
      location = base.location;
      location.path.push_back(
          {.kind = MirProjectionKind::Index,
           .constantIndex = static_cast<std::uint64_t>(offset)});
      return {};
    }
    if (offset != 0)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    location = base.location;
    return {};
  }

  // A type whose objects end without running any cleanup.
  bool passiveType(const SemanticType &type, std::size_t depth = 0) const {
    requireStructureDepth(depth);
    if (scalarType(type) || type.kind == SemanticType::RawPointer)
      return true;
    if (type.kind == SemanticType::Array)
      return type.arguments.size() == 1 &&
             passiveType(type.arguments[0], depth + 1);
    if (type.kind == SemanticType::Enum) {
      const auto *payload = program.findPayloadEnum(type);
      return payload == nullptr || !payload->requiresActiveCleanup;
    }
    const auto *instance = record(type);
    return instance && !instance->requiresActiveCleanup &&
           !instance->destructor;
  }

  // A fresh raw region from the constant byte provider.
  ConstantEvaluation allocateRaw(std::uint64_t bytes, std::uint64_t alignment,
                                 const SemanticType &type) {
    if (!charge(1) || heap.size() >= limits.allocations)
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    if (bytes == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    heap.push_back(
        std::make_unique<Allocation>(Allocation{.type = SemanticType::Void,
                                                .units = 0,
                                                .raw = true,
                                                .bytes = bytes,
                                                .alignment = alignment}));
    Location location{.epoch = heap.back()->epoch,
                      .type = &heap.back()->type,
                      .allocation = heap.size()};
    pointerBases.push_back({location, heap.back()->epoch, true});
    return {.value = pointerValue(type, pointerBases.size(), 0)};
  }

  ConstantEvaluation releaseRaw(const ConstantValue &value) {
    const auto decoded = decodePointer(value);
    if (!decoded || decoded->base == 0 || decoded->offset != 0)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    const auto &base = pointerBases[decoded->base - 1];
    if (!base.location.allocation)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    auto &region = *heap[base.location.allocation - 1];
    if (!region.raw || !region.live || region.epoch != base.regionEpoch)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    // Releasing storage that still holds objects needing cleanup would end
    // their lifetimes without it; the source sequence must destroy them
    // first. Passive objects (bytes, integers, plain records) may simply end.
    if (!passiveType(region.type) &&
        std::any_of(region.slots.begin(), region.slots.end(),
                    [](const auto &slot) { return slot.has_value(); }))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    region.live = false;
    region.slots.clear();
    region.slotEpochs.clear();
    heapUnits -= std::min(heapUnits, region.units);
    region.units = 0;
    ++region.epoch;
    return {.value = true};
  }

  // An explicit raw conversion between pointer types, including void*.
  ConstantEvaluation convertRawPointer(const ConstantValue &value,
                                       const SemanticType &target) {
    const auto decoded = decodePointer(value);
    if (!decoded)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (decoded->base == 0)
      return {.value = pointerValue(target, 0, 0)};
    const auto &pointee = target.arguments[0];
    auto base = pointerBases[decoded->base - 1];
    if (!baseAlive(base))
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    if (base.location.allocation && heap[base.location.allocation - 1]->raw &&
        (base.element || base.untyped)) {
      auto &region = *heap[base.location.allocation - 1];
      if (!region.live || region.epoch != base.regionEpoch)
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      if (pointee == SemanticType::Void) {
        // Erasing the element type keeps the same element offset.
        return {.value = pointerValue(target, decoded->base, decoded->offset)};
      }
      const auto typed = typeRegion(region, pointee);
      if (!typed)
        return typed;
      if (base.untyped) {
        if (decoded->offset != 0)
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
        pointerBases.push_back({{.epoch = region.epoch,
                                 .type = &region.type,
                                 .allocation = base.location.allocation},
                                region.epoch,
                                false,
                                true});
        return {.value = pointerValue(target, pointerBases.size(), 0)};
      }
      return {.value = pointerValue(target, decoded->base, decoded->offset)};
    }
    // An ordinary place keeps its own object type.
    if (pointee != SemanticType::Void && base.location.type &&
        *base.location.type != pointee)
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    return {.value = pointerValue(target, decoded->base, decoded->offset)};
  }

  std::optional<std::int64_t> signedOffset(const ConstantValue &value) const {
    const auto *integer = std::get_if<ConstantInteger>(&value);
    if (!integer ||
        integer->magnitude > static_cast<std::uint64_t>(
                                 std::numeric_limits<std::int64_t>::max()))
      return std::nullopt;
    const auto magnitude = static_cast<std::int64_t>(integer->magnitude);
    return integer->negative ? -magnitude : magnitude;
  }

  // Pointers compare equal when they designate the same element.
  std::optional<bool> samePointer(const ConstantValue &left,
                                  const ConstantValue &right) const {
    const auto a = decodePointer(left), b = decodePointer(right);
    if (!a || !b)
      return std::nullopt;
    if (a->base == 0 || b->base == 0)
      return a->base == b->base;
    if (!baseAlive(pointerBases[a->base - 1]) ||
        !baseAlive(pointerBases[b->base - 1]))
      return std::nullopt;
    const auto &x = pointerBases[a->base - 1].location;
    const auto &y = pointerBases[b->base - 1].location;
    // Element pointers carry their element in the offset; a subobject
    // pointer carries its slot and field path.
    if (x.allocation || y.allocation)
      return x.allocation == y.allocation && x.slot == y.slot &&
             x.path == y.path && a->offset == b->offset;
    return x.frame == y.frame && x.root == y.root && x.cell == y.cell &&
           x.path == y.path && a->offset == b->offset;
  }

  ConstantValue ownerValue(const SemanticType &type, std::size_t allocation) {
    return makeConstantAggregate(
        {.kind = ConstantAggregateKind::TransientOwner,
         .identity = allocation,
         .exactType = std::make_shared<const SemanticType>(type)});
  }

  ConstantEvaluation convertValue(const ConstantValue &value,
                                  const SemanticType &type) {
    if (syntaxType(type)) {
      const auto *node = std::get_if<ConstantAggregateValue>(&value);
      if (!node || !node->value || !node->value->exactType ||
          *node->value->exactType != type ||
          !syntaxValues.contains(node->value.get()))
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      return {.value = value};
    }
    if (const auto *node = std::get_if<ConstantAggregateValue>(&value);
        node && node->value &&
        node->value->kind == ConstantAggregateKind::TransientSyntax)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (type.kind == SemanticType::TypePack) {
      const auto *node = std::get_if<ConstantAggregateValue>(&value);
      if (!node || !node->value || !node->value->exactType ||
          *node->value->exactType != type || !type.concretePack ||
          node->value->kind != ConstantAggregateKind::Array ||
          node->value->elements.size() != type.arguments.size())
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      return {.value = value};
    }
    if (type.kind == SemanticType::RawPointer)
      return convertPointer(value, type);
    if (type.kind == SemanticType::Reference)
      return convertReference(value, type);
    if (type.kind != SemanticType::UniqueOwner)
      return convertConstantToType(value, type);
    if (std::holds_alternative<NullConstant>(value))
      return {.value = ownerValue(type, 0)};
    const auto *node = std::get_if<ConstantAggregateValue>(&value);
    if (!node || !node->value || !node->value->exactType ||
        *node->value->exactType != type ||
        node->value->kind != ConstantAggregateKind::TransientOwner ||
        !node->value->elements.empty() || !node->value->fields.empty() ||
        node->value->identity > heap.size())
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (node->value->identity && !heap[node->value->identity - 1]->live)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    return {.value = value};
  }

  ConstantEvaluation allocate(const SemanticType &owner,
                              std::optional<ConstantValue> value = {}) {
    if (owner.kind != SemanticType::UniqueOwner || !storageType(owner))
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    if (!charge(1) || heap.size() >= limits.allocations)
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    std::size_t units = 0;
    if (value) {
      const auto failure = measureValue(*value, units);
      if (failure != ConstantEvaluationFailure::None)
        return {.failure = failure};
    } else {
      units = 1;
    }
    if (units > limits.heapUnits - std::min(heapUnits, limits.heapUnits))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    heapUnits += units;
    heap.push_back(
        std::make_unique<Allocation>(Allocation{.type = owner.arguments[0],
                                                .value = std::move(value),
                                                .units = units}));
    return {.value = ownerValue(owner, heap.size())};
  }

  ConstantEvaluationFailure measureValue(const ConstantValue &value,
                                         std::size_t &units,
                                         std::size_t depth = 0) {
    if (nativeStackNearlyExhausted())
      return onFreshNativeStack(
          [&] { return measureValue(value, units, depth); });
    requireStructureDepth(depth);
    if (!charge(1) || units >= limits.heapUnits)
      return ConstantEvaluationFailure::ResourceLimit;
    ++units;
    if (const auto *text = constantText(value)) {
      if (text->size() > limits.heapUnits - units)
        return ConstantEvaluationFailure::ResourceLimit;
      units += text->size();
    } else if (const auto *node = std::get_if<ConstantAggregateValue>(&value)) {
      if (!node->value)
        return ConstantEvaluationFailure::InvalidOperands;
      for (const auto &element : node->value->elements)
        if (const auto failure = measureValue(element, units, depth + 1);
            failure != ConstantEvaluationFailure::None)
          return failure;
      for (const auto &field : node->value->fields)
        if (const auto failure = measureValue(field.value, units, depth + 1);
            failure != ConstantEvaluationFailure::None)
          return failure;
    }
    return ConstantEvaluationFailure::None;
  }

  ConstantEvaluation storeAllocation(std::size_t id, ConstantValue value) {
    auto &allocation = *heap[id - 1];
    std::size_t units = 0;
    const auto failure = measureValue(value, units);
    if (failure != ConstantEvaluationFailure::None)
      return {.failure = failure};
    const auto retained = heapUnits - allocation.units;
    if (units > limits.heapUnits - std::min(retained, limits.heapUnits))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    heapUnits = retained + units;
    allocation.units = units;
    allocation.value = value;
    return {.value = std::move(value)};
  }

  ConstantEvaluation pointee(const ConstantValue &owner,
                             const SemanticType &type, Location &location,
                             AccessMode access) {
    const auto checked = convertValue(owner, type);
    if (!checked)
      return checked;
    const auto id =
        std::get<ConstantAggregateValue>(*checked.value).value->identity;
    if (!id || !heap[id - 1]->value)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    location = {.epoch = heap[id - 1]->epoch,
                .type = &heap[id - 1]->type,
                .access = access,
                .allocation = id};
    // An object with a member moved out is still live: borrowing it, or
    // destroying its remaining members, needs only the object itself. An
    // access to a moved member fails where it reads or writes that member.
    return readLocation(location, true);
  }

  ConstantEvaluation exactValue(const ConstantValue &value,
                                const SemanticType &type) {
    if (!charge(1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    const auto converted = convertValue(value, type);
    if (!converted)
      return converted;
    // A raw pointer's pointee access (const T* / T*) may differ; it still
    // designates the same element. A stored reference's access may narrow.
    if (type.kind == SemanticType::RawPointer ||
        type.kind == SemanticType::Reference)
      return converted;
    if (*converted.value != value)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (const auto *enumerator = std::get_if<ConstantEnum>(&value)) {
      const auto *enumeration = program.findIntegralEnum(type);
      if (!enumeration ||
          constantIntegerDomain(enumeration->underlyingType) !=
              enumerator->value.domain ||
          !checkedIntegerFits(checkedIntegerValue(enumerator->value),
                              enumerator->value.domain) ||
          (enumerator->value.negative && enumerator->value.magnitude == 0))
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
    }
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
    if (!aggregate)
      return converted;
    if (type.kind == SemanticType::UniqueOwner ||
        type.kind == SemanticType::RawPointer ||
        type.kind == SemanticType::Reference || syntaxType(type))
      return converted;
    if (type.kind == SemanticType::TypePack) {
      for (std::size_t index = 0; index < type.arguments.size(); ++index) {
        const auto valid = exactValue(aggregate->value->elements[index],
                                      type.arguments[index]);
        if (!valid)
          return valid;
      }
    } else if (type.kind == SemanticType::Array) {
      for (const auto &element : aggregate->value->elements) {
        const auto valid = exactValue(element, type.arguments[0]);
        if (!valid)
          return valid;
      }
    } else if (type.kind == SemanticType::Enum) {
      const auto *enumeration = program.findPayloadEnum(type);
      const auto &node = *aggregate->value;
      if (!enumeration || node.variant >= enumeration->variants.size())
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      const auto &variant = enumeration->variants[node.variant];
      if (node.elements.size() != variant.payloadTypes.size())
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      for (std::size_t index = 0; index < node.elements.size(); ++index) {
        const auto valid =
            exactValue(node.elements[index], variant.payloadTypes[index]);
        if (!valid)
          return valid;
      }
    } else if (const auto *instance = record(type)) {
      if (aggregate->value->fields.size() != instance->declaredFields.size())
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      for (const auto &field : instance->declaredFields) {
        const auto &fields = aggregate->value->fields;
        const auto found =
            std::find_if(fields.begin(), fields.end(),
                         [&](const ConstantAggregateField &item) {
                           return item.symbol == field.symbol;
                         });
        if (found == fields.end())
          return {.failure = ConstantEvaluationFailure::InvalidOperands};
        const auto valid = exactValue(found->value, field.type);
        if (!valid)
          return valid;
      }
    } else {
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    }
    return converted;
  }

  ConstantEvaluation project(const ConstantValue &value,
                             std::span<const MirPlaceProjection> path,
                             const SemanticType &type, std::size_t offset,
                             const ConstantValue *replacement = nullptr) {
    if (offset == path.size()) {
      return replacement ? convertValue(*replacement, type)
                         : ConstantEvaluation{.value = value};
    }
    if (!charge(1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    const auto &projection = path[offset];
    if (projection.kind == MirProjectionKind::Field) {
      const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
      if (!aggregate || !aggregate->value ||
          aggregate->value->kind != ConstantAggregateKind::Object)
        return {.failure = ConstantEvaluationFailure::UnsupportedType};
      const auto &fields = aggregate->value->fields;
      const auto field = std::find_if(fields.begin(), fields.end(),
                                      [&](const ConstantAggregateField &item) {
                                        return item.symbol == projection.field;
                                      });
      if (field == fields.end())
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
      auto result = project(field->value, path, type, offset + 1, replacement);
      if (!result || !replacement)
        return result;
      if (!charge(fields.size()))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      auto updated = *aggregate->value;
      updated.fields[field - fields.begin()].value = std::move(*result.value);
      return {.value = makeConstantAggregate(std::move(updated))};
    }
    if (projection.kind != MirProjectionKind::Index)
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
    const auto index = projection.constantIndex;
    const auto *aggregate = std::get_if<ConstantAggregateValue>(&value);
    if (!aggregate || !aggregate->value ||
        (aggregate->value->kind != ConstantAggregateKind::Array &&
         aggregate->value->kind != ConstantAggregateKind::PayloadEnum))
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    if (aggregate->value->kind == ConstantAggregateKind::PayloadEnum &&
        projection.selection != aggregate->value->variant)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (!index || *index >= aggregate->value->elementCount())
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (aggregate->value->packedBytes) {
      if (replacement || offset + 1 != path.size())
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      return {.value = aggregate->value->elementAt(*index)};
    }
    auto result = project(aggregate->value->elements[*index], path, type,
                          offset + 1, replacement);
    if (!result || !replacement)
      return result;
    // Charge before copying the backing vector, including for nested updates.
    if (!charge(aggregate->value->elements.size()))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    auto updated = *aggregate->value;
    updated.elements[*index] = std::move(*result.value);
    return {.value = makeConstantAggregate(std::move(updated))};
  }

  // `partlyMoved` accepts an object some of whose members were moved out;
  // the value read then still holds those members' old contents.
  ConstantEvaluation readLocation(const Location &location,
                                  bool partlyMoved = false) {
    const auto &value = storage(location);
    if (location.epoch != epoch(location) || !value)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    for (const auto &moved : retired(location)) {
      if (moved.root == location.root && moved.cell == location.cell &&
          moved.epoch == location.epoch &&
          (pathPrefix(moved.path, location.path) ||
           (!partlyMoved && pathPrefix(location.path, moved.path))))
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
    }
    auto result = project(*value, location.path, *location.type, 0);
    if (result && location.allocation &&
        heap[location.allocation - 1]->containsConstantAddresses)
      return transferConstant(*result.value, Boundary::Import);
    return result;
  }

  ConstantEvaluation readPlace(Frame &frame, MirPlaceId id) {
    Location location;
    const auto located = locate(frame, id, location);
    return located.failure == ConstantEvaluationFailure::None
               ? readLocation(location)
               : located;
  }

  ConstantEvaluation retirePlace(Frame &frame, MirPlaceId id) {
    Location location;
    const auto located = locate(frame, id, location);
    if (located.failure != ConstantEvaluationFailure::None)
      return located;
    if (location.erased)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    // A consuming method's receiver is the caller's place, whose obligation
    // the caller still drops after the call. Moving the whole receiver
    // retires that place, as a field move does, so the shell cleanup skips
    // it instead of finding the caller's storage vacated underneath it.
    const auto *place = frame.body.findPlace(id);
    const bool callerReceiver = place &&
                                place->root == MirPlaceRootKind::This &&
                                frame.receiverOrigin.has_value();
    if (!location.path.empty() || callerReceiver) {
      if (!charge(location.path.size() + 1))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      retired(location).push_back({location.root, location.cell, location.epoch,
                                   std::move(location.path)});
      return {};
    }
    storage(location).reset();
    ++epoch(location);
    return {};
  }

  ConstantEvaluation writePlace(Frame &frame, MirPlaceId id,
                                const ConstantValue &value,
                                bool initializing = false, bool shell = false) {
    const auto *target = frame.body.findPlace(id);
    if (target && target->root == MirPlaceRootKind::This && frame.receiver &&
        frame.address.kind == MirBodyKind::Constructor && initializing &&
        target->projections.size() == 1 &&
        target->projections[0].kind == MirProjectionKind::Field) {
      const auto *aggregate =
          std::get_if<ConstantAggregateValue>(&*frame.receiver);
      if (!aggregate || !aggregate->value)
        return {.failure = ConstantEvaluationFailure::UnsupportedType};
      const auto &fields = aggregate->value->fields;
      const auto symbol = target->projections[0].field;
      if (std::any_of(fields.begin(), fields.end(),
                      [&](const ConstantAggregateField &field) {
                        return field.symbol == symbol;
                      }))
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      const auto converted = exactValue(value, target->type);
      if (!converted)
        return converted;
      if (!charge(fields.size() + 1))
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      auto updated = *aggregate->value;
      updated.fields.push_back({symbol, value});
      frame.receiver = makeConstantAggregate(std::move(updated));
      return converted;
    }
    Location location;
    const auto located = locate(frame, id, location, true, shell);
    if (located.failure != ConstantEvaluationFailure::None)
      return located;
    if (shell)
      location.type = &target->type;
    if (!initializing && location.access != AccessMode::Mutable)
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
    auto written = writeLocation(location, value, initializing);
    // A storage initializer's binding is the program variable itself: keep
    // its value for later constant reads of that storage.
    if (written && initializingStorage && &frame.body == initializingStorage &&
        target && target->symbol != 0 && target->projections.empty() &&
        target->root == MirPlaceRootKind::Binding &&
        !programStorage.contains(target->symbol)) {
      if (!charge(1) || heap.size() >= limits.allocations)
        return {.failure = ConstantEvaluationFailure::ResourceLimit};
      heap.push_back(std::make_unique<Allocation>(
          Allocation{.type = observedType(target->type),
                     .value = value,
                     .units = 0,
                     .programStorage = true}));
      programStorage.emplace(target->symbol, heap.size());
    }
    return written;
  }

  ConstantEvaluation writeLocation(const Location &location,
                                   const ConstantValue &value,
                                   bool initializing = false) {
    if (location.erased)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    auto &valueStorage = storage(location);
    if (location.epoch != epoch(location) ||
        (!location.path.empty() && !valueStorage))
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    // A raw-region slot holds an object only from its construction until it
    // is destroyed or transferred out; assignment needs that live object.
    if (location.slot && !initializing && !valueStorage)
      return {.failure = ConstantEvaluationFailure::NonConstantReference};
    // Replacing the moved place restores it; writing only a child of a moved
    // aggregate cannot resurrect the missing enclosing value.
    for (const auto &moved : retired(location))
      if (moved.root == location.root && moved.cell == location.cell &&
          moved.epoch == location.epoch &&
          moved.path.size() < location.path.size() &&
          pathPrefix(moved.path, location.path))
        return {.failure = ConstantEvaluationFailure::NonConstantReference};
    auto updated = location.path.empty() ? convertValue(value, *location.type)
                                         : project(*valueStorage, location.path,
                                                   *location.type, 0, &value);
    if (updated) {
      if (location.allocation && !location.slot) {
        updated =
            storeAllocation(location.allocation, std::move(*updated.value));
        if (!updated)
          return updated;
      } else {
        valueStorage = std::move(updated.value);
      }
      auto &moved = retired(location);
      std::erase_if(moved, [&](const auto &item) {
        return item.root == location.root && item.cell == location.cell &&
               item.epoch == location.epoch &&
               pathPrefix(location.path, item.path);
      });
      if (initializing && location.path.empty())
        ++epoch(location);
    }
    return updated.failure == ConstantEvaluationFailure::None
               ? ConstantEvaluation{.value = value}
               : updated;
  }

  ConstantEvaluation defaultValue(const SemanticType &type) {
    if (!charge(1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    if (type.kind == SemanticType::Array)
      return arrayValue(type, {});
    if (type.kind == SemanticType::Enum)
      return enumValue(type, {});
    if (const auto domain = constantIntegerDomain(type))
      return {.value = makeConstantInteger({}, *domain)};
    if (const auto format = semanticFloatFormat(type))
      return convertConstantFloat(
          makeConstantInteger({}, {.width = 32, .signedValue = true}), *format);
    if (type == SemanticType::Bool)
      return {.value = false};
    if (type == SemanticType::Char)
      return {.value = CharacterLiteral{0}};
    if (type == SemanticType::StringView)
      return {.value = std::string{}};
    if (type == SemanticType::NullPtr)
      return {.value = NullConstant{}};
    if (type.kind == SemanticType::UniqueOwner)
      return {.value = ownerValue(type, 0)};
    if (type.kind == SemanticType::RawPointer)
      return {.value = pointerValue(type, 0, 0)};
    return {.failure = ConstantEvaluationFailure::UnsupportedType};
  }

  ConstantEvaluation enumValue(const SemanticType &type,
                               EnumConstant value) const {
    const auto *enumeration = program.findIntegralEnum(type);
    const auto domain = enumeration
                            ? constantIntegerDomain(enumeration->underlyingType)
                            : std::nullopt;
    if (!domain)
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    if (!checkedIntegerFits({value.negative, value.magnitude}, *domain))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    return {.value = ConstantEnum{
                .enumId = type.enumId,
                .value = makeConstantInteger(
                    {.negative = value.negative, .magnitude = value.magnitude},
                    *domain)}};
  }

  ConstantEvaluation arrayValue(const SemanticType &type,
                                std::span<const ConstantValue> values) {
    if (!storageType(type) || type.kind != SemanticType::Array)
      return {.failure = ConstantEvaluationFailure::UnsupportedType};
    if (values.size() > type.arrayLength)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (!charge(type.arrayLength))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    ConstantAggregate aggregate;
    aggregate.exactType = std::make_shared<const SemanticType>(type);
    aggregate.elements.reserve(type.arrayLength);
    for (std::size_t index = 0; index < type.arrayLength; ++index) {
      auto value = index < values.size()
                       ? convertConstantToType(values[index], type.arguments[0])
                       : defaultValue(type.arguments[0]);
      if (!value)
        return value;
      aggregate.elements.push_back(std::move(*value.value));
    }
    return {.value = makeConstantAggregate(std::move(aggregate))};
  }

  // These literals belong to immutable instructions or operands of this
  // request's MIR program. Materialize their bytes once, even when the
  // literal itself occurs inside a loop. A returned constant owns its bytes
  // independently of the program and this request-local table.
  ConstantEvaluation literalValue(const Literal &literal,
                                  const SemanticType &type) {
    if (const auto *bytes = std::get_if<std::string>(&literal))
      return {.value = literalTexts.try_emplace(bytes, *bytes).first->second};
    return evaluateConstantLiteral(literal, constantIntegerDomain(type));
  }

  // Passing a reference on needs its referent live, not every member of it:
  // a member moved out fails where it is used.
  ConstantEvaluation operand(Frame &frame, const MirOperand &input) {
    if (input.kind == MirOperandKind::Loan && input.loan < frame.loans.size() &&
        frame.loans[input.loan]) {
      Location location;
      const auto located = locateOperand(frame, input, location);
      return located.failure == ConstantEvaluationFailure::None
                 ? readLocation(location, true)
                 : located;
    }
    if (input.kind == MirOperandKind::Constant && input.literal) {
      return literalValue(*input.literal, input.type);
    }
    if (input.kind == MirOperandKind::Value && input.value != 0 &&
        input.value < frame.values.size() && frame.values[input.value]) {
      if (input.value < frame.valueReferences.size() &&
          frame.valueReferences[input.value])
        return readLocation(*frame.valueReferences[input.value]);
      return {.value = frame.values[input.value]};
    }
    if (input.kind == MirOperandKind::Copy ||
        input.kind == MirOperandKind::Move ||
        input.kind == MirOperandKind::BorrowRead ||
        input.kind == MirOperandKind::BorrowWrite) {
      return readPlace(frame, input.place);
    }
    return {.failure = ConstantEvaluationFailure::NonConstantReference};
  }

  ConstantEvaluation compute(Frame &frame, const MirInstruction &instruction,
                             std::span<const ConstantValue> values) {
    const auto &type = instruction.info.type;
    if (instruction.operation == MirOperation::PayloadConstruct &&
        instruction.enumVariant) {
      ConstantAggregate node{.kind = ConstantAggregateKind::PayloadEnum,
                             .identity = type.enumId,
                             .exactType =
                                 std::make_shared<const SemanticType>(type),
                             .elements = {values.begin(), values.end()},
                             .variant = *instruction.enumVariant};
      const auto value = makeConstantAggregate(std::move(node));
      return exactValue(value, type);
    }
    if (instruction.operation == MirOperation::PayloadExtract &&
        instruction.enumVariant && instruction.payloadIndex &&
        values.size() == 1) {
      const auto *node = std::get_if<ConstantAggregateValue>(&values[0]);
      if (!node || !node->value ||
          node->value->kind != ConstantAggregateKind::PayloadEnum ||
          node->value->variant != *instruction.enumVariant ||
          *instruction.payloadIndex >= node->value->elements.size())
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      return {.value = node->value->elements[*instruction.payloadIndex]};
    }
    if (instruction.operation == MirOperation::EnumConstant &&
        instruction.enumOwner && instruction.enumValue &&
        type.kind == SemanticType::Enum &&
        *instruction.enumOwner == type.enumId && values.empty())
      return enumValue(type, *instruction.enumValue);
    if (instruction.operation == MirOperation::Aggregate &&
        type.kind == SemanticType::Array)
      return arrayValue(type, values);
    if (instruction.programConstantSubstitution &&
        instruction.operation == MirOperation::Literal &&
        !instruction.literal) {
      for (const auto &value : frame.body.programConstantSubstitutions)
        if (value.hirValue == instruction.hirValue)
          return transferConstant(value.constant, Boundary::Import);
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    }
    if (instruction.operation == MirOperation::Literal && instruction.literal) {
      return literalValue(*instruction.literal, type);
    }
    if (instruction.operation == MirOperation::Identity && values.size() == 1) {
      return {.value = values.front()};
    }
    if ((instruction.operation == MirOperation::PointerAdd ||
         instruction.operation == MirOperation::PointerSubtract) &&
        values.size() == 2) {
      const auto pointer = decodePointer(values[0]);
      auto delta = signedOffset(values[1]);
      if (!pointer || !delta || pointer->base == 0)
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      if (instruction.operation == MirOperation::PointerSubtract)
        delta = -*delta;
      Location ignored;
      const auto formed = resolvePointer(values[0], *delta, ignored, false);
      if (formed.failure != ConstantEvaluationFailure::None)
        return formed;
      return {.value =
                  pointerValue(type, pointer->base, pointer->offset + *delta)};
    }
    if (instruction.operation == MirOperation::PointerDifference &&
        values.size() == 2) {
      const auto left = decodePointer(values[0]);
      const auto right = decodePointer(values[1]);
      const auto domain = constantIntegerDomain(type);
      if (!left || !right || !domain || left->base == 0 || right->base == 0 ||
          pointerBases[left->base - 1].location.allocation !=
              pointerBases[right->base - 1].location.allocation)
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      // Fixed-array element pointers subtract only within one array.
      const auto &x = pointerBases[left->base - 1];
      const auto &y = pointerBases[right->base - 1];
      if ((x.arrayElement || y.arrayElement) &&
          (!x.arrayElement || !y.arrayElement || !baseAlive(x) ||
           !baseAlive(y) || x.location.frame != y.location.frame ||
           x.location.root != y.location.root ||
           x.location.cell != y.location.cell ||
           x.location.slot != y.location.slot ||
           x.location.path != y.location.path))
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      const auto difference = left->offset - right->offset;
      return {.value = makeConstantInteger(
                  {.negative = difference < 0,
                   .magnitude = static_cast<std::uint64_t>(
                       difference < 0 ? -difference : difference)},
                  *domain)};
    }
    if ((instruction.operation == MirOperation::Equal ||
         instruction.operation == MirOperation::NotEqual) &&
        values.size() == 2 && instruction.operands.size() == 2 &&
        (instruction.operands[0].type.kind == SemanticType::RawPointer ||
         instruction.operands[1].type.kind == SemanticType::RawPointer)) {
      const auto same = samePointer(values[0], values[1]);
      if (!same)
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      return {.value = instruction.operation == MirOperation::Equal ? *same
                                                                    : !*same};
    }
    if ((instruction.operation == MirOperation::Less ||
         instruction.operation == MirOperation::LessEqual ||
         instruction.operation == MirOperation::Greater ||
         instruction.operation == MirOperation::GreaterEqual) &&
        values.size() == 2 && instruction.operands.size() == 2 &&
        instruction.operands[0].type.kind == SemanticType::RawPointer &&
        instruction.operands[1].type.kind == SemanticType::RawPointer) {
      // Only elements of one allocation are ordered.
      const auto left = decodePointer(values[0]);
      const auto right = decodePointer(values[1]);
      if (!left || !right || left->base == 0 || right->base == 0 ||
          pointerBases[left->base - 1].location.allocation == 0 ||
          pointerBases[left->base - 1].location.allocation !=
              pointerBases[right->base - 1].location.allocation)
        return {.failure = ConstantEvaluationFailure::InvalidOperands};
      const auto a = left->offset, b = right->offset;
      switch (instruction.operation) {
      case MirOperation::Less:
        return {.value = a < b};
      case MirOperation::LessEqual:
        return {.value = a <= b};
      case MirOperation::Greater:
        return {.value = a > b};
      default:
        return {.value = a >= b};
      }
    }
    if (instruction.operation == MirOperation::Convert && values.size() == 1 &&
        type.kind == SemanticType::RawPointer) {
      return convertRawPointer(values.front(), type);
    }
    if (instruction.operation == MirOperation::Convert && values.size() == 1) {
      return convertConstantToType(values.front(), type);
    }
    if (instruction.operation == MirOperation::Index && values.size() == 2 &&
        instruction.operands[0].type == SemanticType::StringView) {
      return evaluateConstantTextIndex(values[0], values[1]);
    }
    if (const auto operation = operatorToken(instruction.operation)) {
      if (values.size() == 1) {
        return evaluateConstantUnary(*operation, values[0],
                                     constantIntegerDomain(type));
      }
      if (values.size() == 2) {
        return evaluateConstantBinary(*operation, values[0], values[1],
                                      constantIntegerDomain(type),
                                      semanticFloatFormat(type));
      }
    }
    return {.failure = ConstantEvaluationFailure::UnsupportedExpression};
  }

  // `depth` is the call depth a destructor runs at; `nesting` counts the
  // subobjects and owned objects entered below the destroyed object, which
  // are data structure, not calls.
  MirConstantEvaluation destroy(const MirDropType &recipe, Location location,
                                Frame &caller, std::size_t depth,
                                std::size_t nesting = 0) {
    if (nativeStackNearlyExhausted())
      return onFreshNativeStack(
          [&] { return destroy(recipe, location, caller, depth, nesting); });
    if (!recipe.requiresActiveCleanup)
      return {};
    requireStructureDepth(nesting);
    if (!charge(1))
      return fail(caller, ConstantEvaluationFailure::ResourceLimit);
    if (!admitsDepth(depth))
      return depthLimitFailure(caller);
    if (!storageType(recipe.type) || recipe.polymorphicCleanup ||
        recipe.recursiveCleanup || recipe.lambdaInstance)
      return fail(caller, ConstantEvaluationFailure::UnsupportedType,
                  "Cleanup is outside the constant execution profile.");
    for (const auto &moved : retired(location))
      if (moved.root == location.root && moved.cell == location.cell &&
          moved.epoch == location.epoch &&
          pathPrefix(moved.path, location.path))
        return {};
    location.access = AccessMode::Mutable;
    if (recipe.type.kind == SemanticType::UniqueOwner) {
      const auto value = readLocation(location);
      if (!value)
        return fail(caller, value.failure);
      const auto checked = convertValue(*value.value, recipe.type);
      if (!checked)
        return fail(caller, checked.failure);
      const auto id =
          std::get<ConstantAggregateValue>(*checked.value).value->identity;
      if (!id)
        return {};
      Location object;
      const auto resolved =
          pointee(*checked.value, recipe.type, object, AccessMode::Mutable);
      if (!resolved)
        return fail(caller, resolved.failure);
      if (!recipe.aggregate.empty()) {
        if (recipe.aggregate.size() != 1)
          return fail(caller, ConstantEvaluationFailure::InvalidOperands);
        auto result =
            destroy(recipe.aggregate[0], object, caller, depth, nesting + 1);
        if (result.failure != ConstantEvaluationFailure::None)
          return result;
      } else if (recipe.destructor) {
        const MirDropType leaf{.type = *object.type,
                               .classInstance = recipe.uniquePointeeClass,
                               .destructor = recipe.destructor,
                               .requiresActiveCleanup = true};
        auto result = destroy(leaf, object, caller, depth, nesting + 1);
        if (result.failure != ConstantEvaluationFailure::None)
          return result;
      }
      heap[id - 1]->live = false;
      heap[id - 1]->value.reset();
      heapUnits -= heap[id - 1]->units;
      heap[id - 1]->units = 0;
      ++heap[id - 1]->epoch;
      return {};
    }
    if (recipe.type.kind == SemanticType::Array) {
      if (!recipe.fixedArray || recipe.aggregate.size() != 1)
        return fail(caller, ConstantEvaluationFailure::UnsupportedType);
      for (std::size_t index = recipe.type.arrayLength; index != 0; --index) {
        auto element = location;
        element.path.push_back(
            {.kind = MirProjectionKind::Index, .constantIndex = index - 1});
        element.type = &recipe.aggregate[0].type;
        auto result = destroy(recipe.aggregate[0], std::move(element), caller,
                              depth, nesting + 1);
        if (result.failure != ConstantEvaluationFailure::None)
          return result;
      }
      return {};
    }
    if (recipe.type.kind == SemanticType::Enum) {
      const auto &backing = storage(location);
      const auto value =
          backing && location.epoch == epoch(location)
              ? project(*backing, location.path, *location.type, 0)
              : ConstantEvaluation{};
      if (value.failure != ConstantEvaluationFailure::None)
        return fail(caller, value.failure);
      const auto *node =
          value ? std::get_if<ConstantAggregateValue>(&*value.value) : nullptr;
      if (!node || !node->value ||
          node->value->kind != ConstantAggregateKind::PayloadEnum)
        return fail(caller, ConstantEvaluationFailure::InvalidOperands);
      for (const auto &child : recipe.aggregate) {
        if (!child.payloadVariant || !child.payloadField)
          return fail(caller, ConstantEvaluationFailure::InvalidOperands);
        if (*child.payloadVariant != node->value->variant)
          continue;
        auto field = location;
        field.path.push_back({.kind = MirProjectionKind::Index,
                              .constantIndex = *child.payloadField,
                              .selection = *child.payloadVariant});
        field.type = &child.type;
        const auto result =
            destroy(child, std::move(field), caller, depth, nesting + 1);
        if (result.failure != ConstantEvaluationFailure::None)
          return result;
      }
      return {};
    }
    if (recipe.type.kind != SemanticType::Class)
      return fail(caller, ConstantEvaluationFailure::UnsupportedType);
    if (recipe.destructor) {
      const auto *destructor =
          program.findDestructorInstance(*recipe.destructor);
      // Reading the object can fail on its own, for example on the step
      // limit; that failure is the one to report.
      const auto value = readLocation(location);
      if (!value)
        return fail(caller, value.failure);
      if (!destructor ||
          destructor->definitionKind != MirDefinitionKind::Source)
        return fail(caller, ConstantEvaluationFailure::UnsupportedExpression,
                    procedural::unavailableDestructor);
      auto result = executeBody(destructor->body,
                                {MirBodyKind::Destructor, destructor->id},
                                SemanticType::Void, {}, {}, {}, depth + 1,
                                value.value, {}, location, AccessMode::Mutable);
      if (!result)
        return throughCall(std::move(result), caller);
    }
    // The verifier owns the ordered, exact subobject recipe. Do not reconstruct
    // field order or destructor selection from a native representation.
    for (const auto &child : recipe.aggregate) {
      if (!child.uniqueOwnerField || child.uniqueOwnerBase ||
          child.captureIndex)
        return fail(caller, ConstantEvaluationFailure::UnsupportedType);
      auto field = location;
      field.path.push_back(
          {.kind = MirProjectionKind::Field, .field = child.uniqueOwnerField});
      field.type = &child.type;
      auto result =
          destroy(child, std::move(field), caller, depth, nesting + 1);
      if (result.failure != ConstantEvaluationFailure::None)
        return result;
    }
    return {};
  }

  void applyLifecycle(Frame &frame, std::span<const MirLifecycleEvent> events) {
    for (const auto &event : events) {
      switch (event.kind) {
      case MirLifecycleEventKind::Initialize:
        if (event.target)
          frame.liveDrops[event.target] = true;
        break;
      case MirLifecycleEventKind::Replace:
        // As in canonical MIR liveness (advanceLifecycleState), the
        // replacing value moves into the assigned place: its own obligation
        // no longer owns it, whether or not the place has an obligation.
        if (event.source)
          frame.liveDrops[event.source] = false;
        if (event.target)
          frame.liveDrops[event.target] = true;
        break;
      case MirLifecycleEventKind::Move:
      case MirLifecycleEventKind::Reparent:
        if (event.source)
          frame.liveDrops[event.source] = false;
        if (event.target)
          frame.liveDrops[event.target] = true;
        break;
      case MirLifecycleEventKind::TransferOut:
      case MirLifecycleEventKind::Drop:
        if (event.source)
          frame.liveDrops[event.source] = false;
        break;
      }
    }
  }

  template <MirInstructionKind Kind>
  MirConstantEvaluation operation(Frame &frame,
                                  const MirInstruction &instruction,
                                  std::size_t depth) {
    // The ordinary verifier owns loan conflicts and endpoints. Execution
    // retains their exact constant-cell origins rather than freezing copies.
    if (Kind == MirInstructionKind::EndBorrow && instruction.loan) {
      auto &loan = frame.loans[*instruction.loan];
      if (loan) {
        if (frame.endedLoans.empty())
          frame.endedLoans.resize(frame.loans.size());
        frame.endedLoans[*instruction.loan] = std::move(loan->location);
      }
      loan.reset();
      return {};
    }
    if (Kind == MirInstructionKind::ActivateBorrow && instruction.loan) {
      auto &loan = frame.loans[*instruction.loan];
      if (!loan)
        return fail(frame, ConstantEvaluationFailure::NonConstantReference);
      loan->active = true;
      return {};
    }
    if (instruction.bodyTarget || instruction.lambdaTarget ||
        !procedural::directInvocation(instruction)) {
      return fail(frame, ConstantEvaluationFailure::UnsupportedExpression,
                  "Operation is outside the constant MIR execution profile.");
    }
    // Lifecycle events are applied by the block walker. Range-cursor parking
    // is a compile-time permission transition for the verifier; it neither
    // starts nor ends a lifetime, so constant execution has nothing to do.
    if (Kind == MirInstructionKind::Lifecycle ||
        Kind == MirInstructionKind::ParkRangeCursor ||
        Kind == MirInstructionKind::RestoreRangeCursor) {
      return {};
    }
    if (Kind == MirInstructionKind::Call &&
        intrinsicTerminalFailureOutcome(instruction.intrinsic))
      return terminalFailure(frame, instruction);
    if (Kind == MirInstructionKind::AllocateObject) {
      if (!instruction.destination || !instruction.objectAllocation)
        return fail(frame, ConstantEvaluationFailure::InvalidOperands);
      const auto owner = allocate(instruction.info.type);
      if (!owner)
        return fail(frame, owner.failure);
      const auto stored =
          writePlace(frame, *instruction.destination, *owner.value, true);
      return stored ? MirConstantEvaluation{} : fail(frame, stored.failure);
    }
    if (Kind == MirInstructionKind::CleanupBeforeAssign) {
      if (!instruction.destination || !instruction.replacementCleanup ||
          !storageType(instruction.replacementCleanup->type))
        return fail(frame, ConstantEvaluationFailure::UnsupportedType);
      // Verification pairs this passive preparation with its assignment.
      // Preserve the aggregate shell; the assignment replaces the value and
      // retires the applicable generation. Bounds are checked at preparation.
      // A binding moved from holds no value: as at run time, its old value
      // is cleaned up only while the binding's drop obligation is live.
      for (const auto &obligation : frame.body.dropObligations)
        if (obligation.place == *instruction.destination &&
            obligation.kind == MirDropObligationKind::Binding &&
            !frame.liveDrops[obligation.id])
          return {};
      Location location;
      const auto located = locate(frame, *instruction.destination, location);
      if (located.failure != ConstantEvaluationFailure::None)
        return fail(frame, located.failure);
      // A place moved out as a whole holds nothing to clean up; the
      // assignment initializes it again.
      if (movedOut(location))
        return {};
      if (!instruction.replacementCleanup->requiresActiveCleanup) {
        const auto checked = readLocation(location);
        return checked ? MirConstantEvaluation{} : fail(frame, checked.failure);
      }
      return destroy(*instruction.replacementCleanup, std::move(location),
                     frame, depth + 1);
    }
    if (Kind == MirInstructionKind::Drop) {
      for (const auto &event : instruction.lifecycle) {
        if (event.kind != MirLifecycleEventKind::Drop || !event.source)
          continue;
        const auto *obligation = frame.body.findDropObligation(event.source);
        if (!obligation)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (obligation->dropType.requiresActiveCleanup &&
            !frame.liveDrops[event.source]) {
          // Normal MIR may retire the shell of a moved parameter as well as
          // conditionally guarded failure cleanup. Neither owns resources now.
          return {};
        }
        // Retire the obligation before entering user cleanup, matching the
        // ordinary MIR failure/lifetime contract.
        frame.liveDrops[event.source] = false;
        Location location;
        const auto located = locate(frame, obligation->place, location);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        auto result = destroy(obligation->dropType, std::move(location), frame,
                              depth + 1);
        if (result.failure != ConstantEvaluationFailure::None)
          return result;
      }
      if (instruction.destination) {
        const auto retired = retirePlace(frame, *instruction.destination);
        if (retired.failure != ConstantEvaluationFailure::None)
          return fail(frame, retired.failure);
      }
      return {};
    }
    if (auto *place = procedural::indexGuard(frame.body, instruction)) {
      // The check reads the index and the places containing the element,
      // not the element's contents, part of which may have been moved.
      Location location;
      const auto located = locate(frame, place->id, location);
      const auto checked = located.failure == ConstantEvaluationFailure::None
                               ? readLocation(location, true)
                               : located;
      return checked ? MirConstantEvaluation{} : fail(frame, checked.failure);
    }
    if (Kind == MirInstructionKind::Compute &&
        instruction.operation == MirOperation::AddressOf &&
        instruction.result && instruction.operands.size() == 1 &&
        instruction.operands.front().kind == MirOperandKind::Address &&
        instruction.info.type.kind == SemanticType::RawPointer) {
      Location location;
      formingAddress = true;
      const auto located =
          locate(frame, instruction.operands.front().place, location);
      formingAddress = false;
      if (located.failure != ConstantEvaluationFailure::None)
        return fail(frame, located.failure);
      if (location.erased)
        return fail(frame, ConstantEvaluationFailure::UnsupportedExpression);
      std::int64_t offset = 0;
      // The address of a whole raw slot is an element pointer, which pointer
      // arithmetic may move; a subobject's address designates that place.
      if (location.allocation && location.slot && location.path.empty()) {
        auto &region = *heap[location.allocation - 1];
        offset = static_cast<std::int64_t>(location.slot - 1);
        pointerBases.push_back({{.epoch = region.epoch,
                                 .type = &region.type,
                                 .allocation = location.allocation},
                                region.epoch,
                                false,
                                true});
      } else {
        const std::size_t owner =
            !location.allocation && location.frame ? location.frame->serial : 0;
        PointerBase base{
            location,
            location.allocation ? heap[location.allocation - 1]->epoch : 0,
            false, false, owner};
        // The address of a fixed-array element is an element pointer within
        // that array, which pointer arithmetic may move as at run time.
        if (!location.path.empty() &&
            location.path.back().kind == MirProjectionKind::Index &&
            location.path.back().constantIndex &&
            location.path.back().selection == 0) {
          auto container = location;
          container.path.pop_back();
          const auto *element = location.type;
          container.type = nullptr;
          const auto &backing = storage(container);
          // A step limit reached here leaves an ordinary subobject address,
          // whose own charge below then reports the limit.
          const TraceFailureScope traced(*this, traceFailure, tracePosition,
                                         TraceMessage::MirSteps);
          const auto array =
              backing && container.epoch == epoch(container)
                  ? project(*backing, container.path, *element, 0)
                  : ConstantEvaluation{
                        .failure =
                            ConstantEvaluationFailure::NonConstantReference};
          const auto *aggregate =
              array ? std::get_if<ConstantAggregateValue>(&*array.value)
                    : nullptr;
          if (aggregate && aggregate->value &&
              aggregate->value->kind == ConstantAggregateKind::Array) {
            offset =
                static_cast<std::int64_t>(*location.path.back().constantIndex);
            base.location = std::move(container);
            base.location.type = element;
            base.arrayElement = true;
            base.arrayLength = aggregate->value->elementCount();
          }
        }
        pointerBases.push_back(std::move(base));
      }
      if (!chargeInFrame(1))
        return stepLimitFailure(frame);
      frame.values[*instruction.result] =
          pointerValue(instruction.info.type, pointerBases.size(), offset);
      ++frame.valueEpochs[*instruction.result];
      return {};
    }
    if (!observedStorageType(instruction.info.type) &&
        !(instruction.info.category == ValueCategory::Place &&
          instruction.info.access == AccessMode::ReadOnly &&
          isErasedObject(instruction.info.type)) &&
        !(Kind == MirInstructionKind::Call &&
          instruction.info.type == SemanticType::Void)) {
      return fail(frame, ConstantEvaluationFailure::UnsupportedType);
    }
    // The positive magnitude/identity chain for a signed-minimum literal has
    // no standalone value in its final signed type. Retire that exact chain
    // and publish only the fused literal, just as native MIR emission does.
    if (Kind == MirInstructionKind::Compute) {
      if (const auto *literal =
              mir_detail::fusedSignedMinimumLiteral(frame.body, instruction)) {
        const auto magnitude = std::get<std::uint64_t>(*literal->literal);
        frame.values[*instruction.result] =
            makeConstantInteger({.negative = true, .magnitude = magnitude},
                                *constantIntegerDomain(instruction.info.type));
        ++frame.valueEpochs[*instruction.result];
        return {};
      }
      if ((instruction.operation == MirOperation::Literal ||
           instruction.operation == MirOperation::Identity) &&
          mir_detail::fusedSignedMinimumNegation(frame.body, instruction)) {
        return {};
      }
    }
    // Inline the common unary and binary operand lists, including text
    // indexing. The scratch space is local to this instruction across calls.
    llvm::SmallVector<ConstantValue, 2> arguments;
    arguments.reserve(instruction.operands.size());
    for (const auto &input : instruction.operands) {
      // A borrow with no result whose loan operand has no place takes only
      // that loan's provenance: it reads nothing, so the loan's place may
      // already have been moved out.
      if (Kind == MirInstructionKind::Borrow && !instruction.result &&
          input.kind == MirOperandKind::Loan && input.place == 0) {
        arguments.emplace_back();
        continue;
      }
      auto value = operand(frame, input);
      if (instruction.operation == MirOperation::PayloadExtract &&
          instruction.enumVariant && instruction.payloadIndex) {
        Location location;
        const auto located = locateOperand(frame, input, location);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        const auto &backing = storage(location);
        value = backing && location.epoch == epoch(location)
                    ? project(*backing, location.path, *location.type, 0)
                    : ConstantEvaluation{
                          .failure =
                              ConstantEvaluationFailure::NonConstantReference};
        auto field = location;
        field.path.push_back({.kind = MirProjectionKind::Index,
                              .constantIndex = *instruction.payloadIndex,
                              .selection = *instruction.enumVariant});
        field.type = &observedType(instruction.info.type);
        const auto checked = readLocation(field);
        if (!checked)
          return fail(frame, checked.failure);
      }
      if (!value) {
        return fail(frame, value.failure);
      }
      arguments.push_back(std::move(*value.value));
    }
    ConstantEvaluation evaluated;
    std::optional<Location> reference;
    bool voidResult = false;
    switch (Kind) {
    case MirInstructionKind::Borrow:
      if (instruction.loan && arguments.size() == 1) {
        Location location;
        const auto &borrowed = instruction.operands.front();
        const auto *formed = frame.body.findLoan(*instruction.loan);
        const auto *source =
            formed ? frame.body.findPlace(formed->source) : nullptr;
        // A loan operand without a place names only the parent provenance.
        // When the new loan re-parents a place designated through an ended
        // loan, such as a range element taken from its dereference result,
        // it designates that place.
        const bool reparented =
            borrowed.kind == MirOperandKind::Loan && borrowed.place == 0 &&
            source && source->root == MirPlaceRootKind::Loan &&
            source->loan != borrowed.loan &&
            source->loan < frame.loans.size() && !frame.loans[source->loan];
        const auto located =
            reparented ? locate(frame, source->id, location, false, false, true)
                       : locateOperand(frame, borrowed, location);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        if (reparented) {
          Location parent;
          const auto checked = locateOperand(frame, borrowed, parent);
          if (checked.failure != ConstantEvaluationFailure::None)
            return fail(frame, checked.failure);
          if (parent.access != AccessMode::Mutable)
            location.access = AccessMode::ReadOnly;
        }
        const auto *loan = formed;
        // Provenance alone carries its parent loan's access: the parent's
        // place, such as a moved by-value parameter, is not read.
        const auto *parent = !instruction.result &&
                                     borrowed.kind == MirOperandKind::Loan &&
                                     borrowed.place == 0 && !reparented
                                 ? frame.body.findLoan(borrowed.loan)
                                 : nullptr;
        const AccessMode authority =
            parent != nullptr ? parent->access : location.access;
        if (!loan || (loan->access == AccessMode::Mutable &&
                      authority != AccessMode::Mutable))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        location.access = loan->access;
        if (auto refused = admitLoan(frame, *loan);
            refused.failure != ConstantEvaluationFailure::None)
          return refused;
        const auto published = publishStoredField(frame, *loan, location);
        if (published.failure != ConstantEvaluationFailure::None)
          return fail(frame, published.failure);
        frame.loans[*instruction.loan] =
            Loan{std::move(location), !loan->twoPhase};
        evaluated.value = arguments.front();
      }
      break;
    case MirInstructionKind::Compute:
      evaluated = compute(frame, instruction, arguments);
      if (evaluated && instruction.operation == MirOperation::PayloadExtract &&
          instruction.payloadExtractionKind ==
              PayloadExtractionKind::BorrowValue) {
        Location location;
        const auto located =
            locateOperand(frame, instruction.operands.front(), location);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        location.path.push_back({.kind = MirProjectionKind::Index,
                                 .constantIndex = *instruction.payloadIndex,
                                 .selection = *instruction.enumVariant});
        location.type = &observedType(instruction.info.type);
        const auto *loan =
            instruction.loan ? frame.body.findLoan(*instruction.loan) : nullptr;
        const auto access = loan ? loan->access : instruction.info.access;
        if (access == AccessMode::Mutable &&
            location.access != AccessMode::Mutable)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        location.access = access;
        reference = std::move(location);
      }
      break;
    case MirInstructionKind::Load:
    case MirInstructionKind::Move:
    case MirInstructionKind::CallInput:
      if (arguments.size() == 1) {
        if (Kind == MirInstructionKind::CallInput &&
            (instruction.callInputKind == HirCallInputKind::ReadBorrow ||
             instruction.callInputKind == HirCallInputKind::MutableBorrow ||
             instruction.callInputKind ==
                 HirCallInputKind::ReadTemporaryBorrow ||
             instruction.callInputKind ==
                 HirCallInputKind::MutableTemporaryBorrow ||
             (instruction.callInputRole == MirCallInputRole::Receiver &&
              (instruction.callInputKind == HirCallInputKind::MoveValue ||
               instruction.callInputKind ==
                   HirCallInputKind::RetainedReceiver)))) {
          Location location;
          const auto located =
              locateOperand(frame, instruction.operands.front(), location);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          if (instruction.callInputKind == HirCallInputKind::ReadBorrow ||
              instruction.callInputKind ==
                  HirCallInputKind::ReadTemporaryBorrow)
            location.access = AccessMode::ReadOnly;
          // The receiver stage forwards one already-materialized object;
          // it is not a second owning object with independent field state.
          // A retained receiver, such as `std::move(this.f).m()`, is the
          // owner's place itself, so what the call moves out of it is
          // retired there and the owner's drop skips it.
          reference = std::move(location);
        } else if (instruction.info.type.kind == SemanticType::Reference &&
                   instruction.operands.front().place) {
          // A loaded reference still designates its referent, including one
          // read from a stored-reference field.
          Location location;
          const auto located =
              locateOperand(frame, instruction.operands.front(), location);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          reference = std::move(location);
        }
        evaluated.value = arguments.front();
      }
      break;
    case MirInstructionKind::Initialize:
    case MirInstructionKind::Assign:
      if (arguments.size() == 1 && instruction.destination) {
        const auto *target = frame.body.findPlace(*instruction.destination);
        if (Kind == MirInstructionKind::Initialize && target &&
            target->type.kind == SemanticType::Reference &&
            target->projections.empty()) {
          Location location;
          const auto located =
              locateOperand(frame, instruction.operands.front(), location);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          const auto root = cell(frame, target->id);
          if (!root || (target->type.referenceAccess == AccessMode::Mutable &&
                        location.access != AccessMode::Mutable))
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          location.access = target->type.referenceAccess;
          if (frame.references.empty())
            frame.references.resize(frame.places.size());
          frame.references[root] = std::move(location);
          evaluated.value = arguments.front();
          break;
        }
        // Binding a stored-reference field designates the operand's
        // referent; it never copies the referent into the carrier.
        if (Kind == MirInstructionKind::Initialize && target &&
            target->type.kind == SemanticType::Reference &&
            !target->projections.empty() &&
            target->projections.back().kind == MirProjectionKind::Field) {
          Location referent;
          const auto located =
              locateOperand(frame, instruction.operands.front(), referent);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          const auto formed = formReference(referent, target->type);
          if (!formed)
            return fail(frame, formed.failure);
          evaluated = writePlace(frame, *instruction.destination, *formed.value,
                                 true, true);
          if (evaluated)
            evaluated.value = arguments.front();
          break;
        }
        if (Kind == MirInstructionKind::Assign &&
            operatorToken(instruction.operation)) {
          const auto before = readPlace(frame, *instruction.destination);
          if (!before)
            return fail(frame, before.failure);
          // A compound update computes in its arithmetic domain (the promoted
          // type for a narrow integer) and converts back with a checked
          // conversion, exactly as the separated load/compute/assign form.
          const auto &domain = instruction.info.updateArithmeticType.type();
          const SemanticType arithmetic = domain == SemanticType::Unknown
                                              ? instruction.info.type
                                              : observedType(domain);
          evaluated = evaluateConstantBinary(
              *operatorToken(instruction.operation), *before.value,
              arguments.front(), constantIntegerDomain(arithmetic),
              semanticFloatFormat(arithmetic));
          if (evaluated && arithmetic != instruction.info.type)
            evaluated = convertConstantToType(
                *evaluated.value, observedType(instruction.info.type));
        } else {
          evaluated = convertValue(arguments.front(),
                                   observedType(instruction.info.type));
        }
        if (evaluated)
          evaluated =
              writePlace(frame, *instruction.destination, *evaluated.value,
                         Kind == MirInstructionKind::Initialize);
      }
      break;
    case MirInstructionKind::Modify: {
      const auto loaded = instruction.destination
                              ? readPlace(frame, *instruction.destination)
                              : ConstantEvaluation{};
      if (!loaded)
        return fail(frame, loaded.failure);
      const ConstantValue before = *loaded.value;
      const auto operation = instruction.operation;
      const bool increment = operation == MirOperation::PreIncrement ||
                             operation == MirOperation::PostIncrement;
      const bool decrement = operation == MirOperation::PreDecrement ||
                             operation == MirOperation::PostDecrement;
      if ((increment || decrement) && arguments.empty()) {
        evaluated = evaluateConstantBinary(
            increment ? TokenKind::PLUS : TokenKind::MINUS, before,
            makeConstantInteger({.magnitude = 1},
                                {.width = 32, .signedValue = true}),
            constantIntegerDomain(instruction.info.type),
            semanticFloatFormat(instruction.info.type));
      } else if (arguments.size() == 1 && operatorToken(operation)) {
        evaluated = evaluateConstantBinary(
            *operatorToken(operation), before, arguments.front(),
            constantIntegerDomain(instruction.info.type),
            semanticFloatFormat(instruction.info.type));
      }
      if (evaluated) {
        evaluated =
            writePlace(frame, *instruction.destination, *evaluated.value);
        if (!evaluated)
          return fail(frame, evaluated.failure);
        if (operation == MirOperation::PostIncrement ||
            operation == MirOperation::PostDecrement)
          evaluated.value = before;
      }
      break;
    }
    case MirInstructionKind::Construct:
    case MirInstructionKind::Call: {
      if (Kind == MirInstructionKind::Call &&
          !(instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
            instruction.objectAllocation))
        break;
      if (!instruction.constructorTarget || instruction.receiver)
        return fail(frame, ConstantEvaluationFailure::UnsupportedExpression);
      const auto *callee =
          program.findConstructorInstance(*instruction.constructorTarget);
      if (!callee || callee->parameterTypes.size() != arguments.size())
        return fail(frame, ConstantEvaluationFailure::InvalidOperands);
      if (procedural::runtimeOnly(*callee))
        return stopAt(frame, *callee);
      std::vector<std::optional<Location>> origins(arguments.size());
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        const auto &type = callee->parameterTypes[index];
        if (type.kind != SemanticType::Reference)
          continue;
        Location location;
        const auto located =
            locateOperand(frame, instruction.operands[index], location);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        if (type.referenceAccess == AccessMode::Mutable &&
            location.access != AccessMode::Mutable)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        location.access = type.referenceAccess;
        origins[index] = std::move(location);
      }
      auto result = construct(*instruction.constructorTarget, arguments,
                              depth + 1, origins);
      if (!result)
        return throughCall(std::move(result), frame);
      if (instruction.objectAllocation) {
        const auto *allocation =
            frame.body.findDropObligation(instruction.objectAllocation);
        const auto owner = allocation ? readPlace(frame, allocation->place)
                                      : ConstantEvaluation{};
        if (!owner)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto checked = convertValue(*owner.value, instruction.info.type);
        if (!checked)
          return fail(frame, checked.failure);
        const auto id =
            std::get<ConstantAggregateValue>(*checked.value).value->identity;
        if (!id || heap[id - 1]->value)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto stored = storeAllocation(id, std::move(*result.value));
        if (!stored)
          return fail(frame, stored.failure);
        evaluated.value = checked.value;
      } else {
        evaluated.value = std::move(result.value);
      }
      break;
    }
    default:
      return fail(frame, ConstantEvaluationFailure::UnsupportedExpression,
                  "Instruction is outside the constant MIR profile.");
    }
    if (Kind == MirInstructionKind::Call && !instruction.objectAllocation) {
      if (syntaxIntrinsic(instruction.intrinsic)) {
        if (!procedural)
          return fail(frame, ConstantEvaluationFailure::UnsupportedExpression,
                      "Syntax operations require procedural execution.");
        try {
          ++syntaxOperations;
          struct Leave {
            std::size_t &depth;
            ~Leave() { --depth; }
          } leave{syntaxOperations};
          evaluated = executeSyntax(instruction, arguments);
        } catch (const SyntaxLimitError &error) {
          auto result = fail(frame, ConstantEvaluationFailure::ResourceLimit,
                             error.what());
          result.exhaustedLimit = error.limit;
          return result;
        } catch (const SyntaxError &error) {
          return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                      error.what());
        }
      } else if (instruction.intrinsic == IntrinsicKind::AllocateUniqueOwner) {
        const auto &type = instruction.info.type;
        if (type.kind != SemanticType::UniqueOwner ||
            type.arguments.size() != 1 || arguments.size() > 1 ||
            type.arguments[0].kind == SemanticType::Class)
          return fail(frame, ConstantEvaluationFailure::UnsupportedExpression);
        const auto value = arguments.empty()
                               ? defaultValue(type.arguments[0])
                               : convertValue(arguments[0], type.arguments[0]);
        evaluated = value ? allocate(type, value.value) : value;
      } else if (instruction.intrinsic == IntrinsicKind::UniqueOwnerBorrow ||
                 instruction.intrinsic == IntrinsicKind::UniqueOwnerBorrowMut) {
        if (arguments.size() != 1)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location location;
        evaluated = pointee(
            arguments[0], observedType(instruction.operands[0].type), location,
            instruction.intrinsic == IntrinsicKind::UniqueOwnerBorrowMut
                ? AccessMode::Mutable
                : AccessMode::ReadOnly);
        if (evaluated)
          reference = std::move(location);
      } else if (instruction.intrinsic == IntrinsicKind::UniqueOwnerIsNull) {
        if (arguments.size() != 1)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto owner = convertValue(
            arguments[0], observedType(instruction.operands[0].type));
        if (!owner)
          return fail(frame, owner.failure);
        evaluated.value =
            std::get<ConstantAggregateValue>(*owner.value).value->identity == 0;
      } else if (instruction.intrinsic == IntrinsicKind::UniqueOwnerSwap) {
        if (arguments.size() != 2)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location left, right;
        // The first operand that cannot be located ends the swap, so
        // nothing more is charged once a limit is reached.
        for (std::size_t side = 0; side < 2; ++side)
          if (const auto located = locateOperand(
                  frame, instruction.operands[side], side ? right : left);
              located.failure != ConstantEvaluationFailure::None)
            return operandFailure(frame, located.failure,
                                  ConstantEvaluationFailure::InvalidOperands);
        if (left.access != AccessMode::Mutable ||
            right.access != AccessMode::Mutable)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto l = writeLocation(left, arguments[1]);
        const auto r = l ? writeLocation(right, arguments[0]) : l;
        if (!r)
          return fail(frame, r.failure);
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::TextViewNarrow) {
        // The bounds are relative to the current view. Changing its range
        // shares the immutable backing and neither copies nor traverses any
        // bytes. The ordinary instruction charge still applies.
        if (arguments.size() != 3)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location view;
        const auto located =
            locateOperand(frame, instruction.operands[0], view);
        if (located.failure != ConstantEvaluationFailure::None)
          return operandFailure(frame, located.failure,
                                ConstantEvaluationFailure::InvalidOperands);
        if (view.access != AccessMode::Mutable)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto current = readLocation(view);
        if (!current)
          return fail(frame, current.failure);
        const auto *bytes = constantText(*current.value);
        const auto *offset = std::get_if<ConstantInteger>(&arguments[1]);
        const auto *count = std::get_if<ConstantInteger>(&arguments[2]);
        if (!bytes || !offset || !count || offset->negative ||
            count->negative || offset->magnitude > bytes->size() ||
            count->magnitude > bytes->size() - offset->magnitude)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto &text = std::get<ConstantText>(*current.value);
        const auto written = writeLocation(
            view, text.substr(offset->magnitude, count->magnitude));
        if (!written)
          return fail(frame, written.failure);
        voidResult = true;
      } else if (const auto arithmetic =
                     integerArithmeticIntrinsic(instruction.intrinsic);
                 arithmetic && !instruction.receiver && arguments.size() == 2) {
        const bool overflowPredicate =
            arithmetic->mode == IntegerArithmeticMode::OverflowPredicate;
        const auto &type = instruction.info.type;
        const auto domain = constantIntegerDomain(instruction.operands[0].type);
        const auto *left = std::get_if<ConstantInteger>(&arguments[0]);
        const auto *right = std::get_if<ConstantInteger>(&arguments[1]);
        if (!domain || !left || !right || left->domain != *domain ||
            right->domain != *domain)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (overflowPredicate) {
          if (type != SemanticType::Bool)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          const auto value = evaluateCheckedIntegerBinary(
              arithmetic->operation, checkedIntegerValue(*left),
              checkedIntegerValue(*right), *domain);
          if (!value)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          if (const auto *failure = std::get_if<CheckedIntegerFailure>(&*value);
              failure && *failure != CheckedIntegerFailure::Overflow)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          evaluated.value =
              std::holds_alternative<CheckedIntegerFailure>(*value);
        } else {
          const auto value = evaluateDefinedIntegerBinary(
              arithmetic->operation, checkedIntegerValue(*left),
              checkedIntegerValue(*right), *domain, arithmetic->mode);
          if (value)
            evaluated.value = makeConstantInteger(*value, *domain);
        }
      } else if ((instruction.intrinsic == IntrinsicKind::ArraySize ||
                  instruction.intrinsic == IntrinsicKind::ArrayRangeBegin) &&
                 instruction.receiver && arguments.empty() &&
                 instruction.receiver->type.kind == SemanticType::Array) {
        // Observe the represented receiver, not merely a type spelling: a
        // runtime/uninitialized array is not a constant by virtue of its size.
        // The fixed-array range plan's endpoints are the zero index and the
        // sealed extent, exactly as native lowering produces them.
        const auto array = operand(frame, *instruction.receiver);
        if (!array)
          return fail(frame, array.failure);
        evaluated.value = makeConstantInteger(
            {.magnitude = instruction.intrinsic == IntrinsicKind::ArraySize
                              ? instruction.receiver->type.arrayLength
                              : 0},
            {.width = 64, .signedValue = false});
      } else if (instruction.functionTarget &&
                 instruction.intrinsic == IntrinsicKind::None) {
        const auto *callee =
            program.findFunctionInstance(*instruction.functionTarget);
        if (!callee || callee->parameterTypes.size() != arguments.size())
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        // Staging keeps only the signature of a callee that cannot run during
        // compilation. Reaching its call, not merely containing it, fails.
        if (procedural::runtimeOnly(*callee, procedural != nullptr)) {
          auto failed = fail(frame, ConstantEvaluationFailure::RuntimeOnlyCall);
          failed.runtimeCallee = callee->id;
          return failed;
        }
        std::vector<std::optional<Location>> origins;
        for (std::size_t index = 0; index < arguments.size(); ++index) {
          if (callee->parameterTypes[index].kind != SemanticType::Reference)
            continue;
          if (origins.empty())
            origins.resize(arguments.size());
          Location location;
          const auto located =
              locateOperand(frame, instruction.operands[index], location);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          if (callee->parameterTypes[index].referenceAccess ==
                  AccessMode::Mutable &&
              location.access != AccessMode::Mutable)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          location.access = callee->parameterTypes[index].referenceAccess;
          origins[index] = std::move(location);
        }
        std::optional<ConstantValue> receiver;
        std::optional<Location> receiverOrigin;
        if (instruction.receiver) {
          auto value = operand(frame, *instruction.receiver);
          if (!value)
            return fail(frame, value.failure);
          receiver = std::move(value.value);
          Location location;
          const auto located =
              locateOperand(frame, *instruction.receiver, location);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          if (callee->receiverMutability == ReceiverMutability::Mutable &&
              location.access != AccessMode::Mutable)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          location.access =
              callee->receiverMutability != ReceiverMutability::ReadOnly
                  ? AccessMode::Mutable
                  : AccessMode::ReadOnly;
          // Consuming methods operate on their verified receiver place, not a
          // second owning snapshot. Field moves must retire that same place
          // so its later shell cleanup cannot destroy an extracted owner.
          receiverOrigin = std::move(location);
        }
        auto result = invoke(*instruction.functionTarget, arguments, depth + 1,
                             std::move(receiver), origins,
                             std::move(receiverOrigin), &reference);
        if (!result)
          return throughCall(std::move(result), frame);
        evaluated.value = std::move(result.value);
        voidResult = result.voidResult;
      } else if (instruction.intrinsic == IntrinsicKind::EraseReference ||
                 instruction.intrinsic == IntrinsicKind::RestoreReference) {
        if (!mir_detail::erasedReferenceResultLoan(program, frame.body,
                                                   instruction))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location origin;
        const auto located =
            locateOperand(frame, instruction.operands.front(), origin);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        const bool restoring =
            instruction.intrinsic == IntrinsicKind::RestoreReference;
        const auto &exactType =
            restoring ? instruction.info.type
                      : instruction.parameterTypes.front().arguments.front();
        if (origin.erased != restoring || !origin.type ||
            *origin.type != exactType)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                      procedural::wrongRestoration);
        origin.erased = !restoring;
        origin.access = AccessMode::ReadOnly;
        evaluated.value = arguments.front();
        reference = std::move(origin);
      } else if (instruction.intrinsic == IntrinsicKind::RawBorrow ||
                 instruction.intrinsic == IntrinsicKind::RawBorrowMut ||
                 instruction.intrinsic == IntrinsicKind::ObjectBorrowOwned ||
                 instruction.intrinsic == IntrinsicKind::ObjectBorrowOwnedMut) {
        // A checked borrow of the object a constant pointer designates; the
        // owner witness is a verifier fact, the pointee's validity is ours.
        if (arguments.empty())
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location target;
        const auto resolved = resolvePointer(arguments[0], 0, target, true);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return fail(frame, resolved.failure);
        target.access =
            (instruction.intrinsic == IntrinsicKind::RawBorrowMut ||
             instruction.intrinsic == IntrinsicKind::ObjectBorrowOwnedMut)
                ? AccessMode::Mutable
                : AccessMode::ReadOnly;
        evaluated = readLocation(target);
        if (evaluated)
          reference = std::move(target);
      } else if (instruction.intrinsic == IntrinsicKind::ConstantEvaluation) {
        // The evaluator is the one context where this query is true.
        evaluated.value = true;
      } else if (instruction.intrinsic == IntrinsicKind::ConstantAllocate) {
        const auto *bytes = arguments.size() == 2
                                ? std::get_if<ConstantInteger>(&arguments[0])
                                : nullptr;
        const auto *alignment =
            arguments.size() == 2 ? std::get_if<ConstantInteger>(&arguments[1])
                                  : nullptr;
        if (!bytes || !alignment || bytes->negative || alignment->negative ||
            instruction.info.type.kind != SemanticType::RawPointer)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        evaluated = allocateRaw(bytes->magnitude, alignment->magnitude,
                                instruction.info.type);
      } else if (instruction.intrinsic ==
                 IntrinsicKind::ConstantConstructText) {
        // A constant view owns its bytes. Check the complete source interval
        // and charge the traversal before touching evaluator-owned storage.
        if (arguments.size() != 4)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto *text = constantText(arguments[1]);
        const auto first = signedOffset(arguments[2]);
        const auto count = signedOffset(arguments[3]);
        if (!text || !first || !count || *first < 0 || *count < 0 ||
            static_cast<std::size_t>(*first) > text->size() ||
            static_cast<std::size_t>(*count) > text->size() - *first)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (!chargeInFrame(static_cast<std::size_t>(*count)))
          return stepLimitFailure(frame);
        for (std::int64_t index = 0; index < *count; ++index) {
          Location slot;
          const auto resolved = resolvePointer(arguments[0], index, slot, true);
          if (resolved.failure != ConstantEvaluationFailure::None)
            return fail(frame, resolved.failure);
          if (!slot.slot || *slot.type != SemanticType::Char ||
              slot.access != AccessMode::Mutable || storage(slot))
            return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                        "Text construction requires vacant character slots.");
          const CharacterLiteral byte{
              static_cast<std::uint8_t>((*text)[*first + index])};
          const auto stored = writeLocation(slot, byte, true);
          if (!stored)
            return fail(frame, stored.failure);
        }
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::ConstantDestroyChars) {
        if (arguments.size() != 2)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto count = signedOffset(arguments[1]);
        if (!count || *count < 0)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (!chargeInFrame(static_cast<std::size_t>(*count)))
          return stepLimitFailure(frame);
        // A character has no destructor. End each lifetime exactly as for
        // ObjectDestroy, including invalidating references to the old slot.
        for (std::int64_t end = *count; end > 0; --end) {
          Location slot;
          const auto resolved =
              resolvePointer(arguments[0], end - 1, slot, true);
          if (resolved.failure != ConstantEvaluationFailure::None)
            return fail(frame, resolved.failure);
          if (!slot.slot || *slot.type != SemanticType::Char ||
              slot.access != AccessMode::Mutable || !storage(slot))
            return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                        "Character destruction requires live character slots.");
          storage(slot).reset();
          ++epoch(slot);
        }
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::ConstantRelease) {
        if (arguments.size() != 1)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto released = releaseRaw(arguments[0]);
        if (!released)
          return fail(frame, released.failure,
                      "Constant storage was released while it still held live "
                      "objects, or was not a live constant allocation.");
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::ObjectSize ||
                 instruction.intrinsic == IntrinsicKind::ObjectAlignment) {
        const auto layout = instruction.objectLayoutType
                                ? layoutOf(*instruction.objectLayoutType)
                                : std::nullopt;
        const auto domain = constantIntegerDomain(instruction.info.type);
        if (!layout || !domain)
          return fail(frame, ConstantEvaluationFailure::UnsupportedType,
                      "The object layout is not available during compilation.");
        evaluated.value = makeConstantInteger(
            {.magnitude = instruction.intrinsic == IntrinsicKind::ObjectSize
                              ? layout->size
                              : layout->alignment},
            *domain);
      } else if (instruction.intrinsic == IntrinsicKind::ObjectConstruct ||
                 instruction.intrinsic == IntrinsicKind::ObjectConstructOwned) {
        // The checked storage owner is proof metadata, not a constructor
        // argument. Both forms use the same object-lifetime execution rules.
        const std::size_t inputStart =
            instruction.intrinsic == IntrinsicKind::ObjectConstructOwned ? 2
                                                                         : 1;
        if (arguments.size() < inputStart)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location slot;
        const auto resolved = resolvePointer(arguments[0], 0, slot, true);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return fail(frame, resolved.failure);
        if (storage(slot))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                      "An object was constructed over a live object.");
        ConstantEvaluation value;
        if (instruction.constructorTarget) {
          const auto *callee =
              program.findConstructorInstance(*instruction.constructorTarget);
          if (!callee ||
              callee->parameterTypes.size() + inputStart != arguments.size())
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          if (procedural::runtimeOnly(*callee))
            return stopAt(frame, *callee);
          std::vector<ConstantValue> inputs(arguments.begin() + inputStart,
                                            arguments.end());
          std::vector<std::optional<Location>> origins(inputs.size());
          for (std::size_t index = 0; index < inputs.size(); ++index) {
            const auto &type = callee->parameterTypes[index];
            if (type.kind != SemanticType::Reference)
              continue;
            Location location;
            const auto located = locateOperand(
                frame, instruction.operands[index + inputStart], location);
            if (located.failure != ConstantEvaluationFailure::None)
              return fail(frame, located.failure);
            location.access = type.referenceAccess;
            origins[index] = std::move(location);
          }
          auto result = construct(*instruction.constructorTarget, inputs,
                                  depth + 1, origins);
          if (!result)
            return throughCall(std::move(result), frame);
          value.value = std::move(result.value);
        } else if (arguments.size() == inputStart) {
          value = defaultValue(*slot.type);
        } else if (arguments.size() == inputStart + 1) {
          value = convertValue(arguments[inputStart], *slot.type);
        } else {
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        }
        if (!value)
          return fail(frame, value.failure);
        const auto stored = writeLocation(slot, *value.value, true);
        if (!stored)
          return fail(frame, stored.failure);
        voidResult = true;
      } else if (instruction.intrinsic ==
                 IntrinsicKind::ObjectInitializeOwned) {
        if (arguments.size() != 3)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location slot;
        const auto resolved = resolvePointer(arguments[0], 0, slot, true);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return fail(frame, resolved.failure);
        if (storage(slot))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                      "An object was initialized over a live object.");
        const auto value = convertValue(arguments[2], *slot.type);
        if (!value)
          return fail(frame, value.failure);
        const auto stored = writeLocation(slot, *value.value, true);
        if (!stored)
          return fail(frame, stored.failure);
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::ObjectDestroy) {
        if (arguments.size() != 1)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location slot;
        const auto resolved = resolvePointer(arguments[0], 0, slot, true);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return fail(frame, resolved.failure);
        if (!storage(slot))
          return fail(frame, ConstantEvaluationFailure::NonConstantReference,
                      "A destroyed object was not alive.");
        if (instruction.elementCleanup &&
            instruction.elementCleanup->requiresActiveCleanup) {
          auto result =
              destroy(*instruction.elementCleanup, slot, frame, depth + 1);
          if (result.failure != ConstantEvaluationFailure::None)
            return result;
        }
        endObject(slot);
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::ObjectTake) {
        if (arguments.size() != 1)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        Location slot;
        const auto resolved = resolvePointer(arguments[0], 0, slot, true);
        if (resolved.failure != ConstantEvaluationFailure::None)
          return fail(frame, resolved.failure);
        // Constant evaluation tracks one lifetime per root object, so an
        // element or field cannot be taken out of it on its own.
        if (!slot.path.empty())
          return fail(frame, ConstantEvaluationFailure::UnsupportedType,
                      "Constant evaluation cannot take an element or field "
                      "out of its enclosing object.");
        auto &held = storage(slot);
        if (!held)
          return fail(frame, ConstantEvaluationFailure::NonConstantReference);
        evaluated.value = std::move(*held);
        endObject(slot);
      } else if (instruction.intrinsic == IntrinsicKind::ObjectRelocate ||
                 instruction.intrinsic == IntrinsicKind::ObjectRelocateRange ||
                 instruction.intrinsic == IntrinsicKind::ObjectRelocateOwned) {
        const bool owned =
            instruction.intrinsic == IntrinsicKind::ObjectRelocateOwned;
        const bool range =
            instruction.intrinsic == IntrinsicKind::ObjectRelocateRange;
        if (arguments.size() != (owned ? 4u : range ? 3u : 2u))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        std::int64_t count = 1;
        if (range) {
          const auto requested = signedOffset(arguments[2]);
          if (!requested || *requested < 0)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          count = *requested;
        }
        if (!chargeInFrame(static_cast<std::size_t>(count)))
          return stepLimitFailure(frame);
        for (std::int64_t index = 0; index < count; ++index) {
          Location target, source;
          const auto a = resolvePointer(arguments[0], index, target, true);
          const auto b =
              resolvePointer(arguments[owned ? 2 : 1], index, source, true);
          if (a.failure != ConstantEvaluationFailure::None)
            return fail(frame, a.failure);
          if (b.failure != ConstantEvaluationFailure::None)
            return fail(frame, b.failure);
          // Storage tracks one lifetime per root object, so relocating one
          // element or field would move its whole enclosing object.
          if (!source.path.empty() || !target.path.empty())
            return fail(frame, ConstantEvaluationFailure::UnsupportedType,
                        "Constant evaluation cannot relocate an element or "
                        "field on its own.");
          auto &from = storage(source);
          if (!from || storage(target))
            return fail(frame, ConstantEvaluationFailure::InvalidOperands,
                        "Relocation requires a live source and vacant "
                        "destination.");
          auto moved = std::move(*from);
          endObject(source);
          storage(target) = std::move(moved);
          ++epoch(target);
        }
        voidResult = true;
      } else if (instruction.intrinsic == IntrinsicKind::TextViewFromAddress) {
        if (arguments.size() != 3)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto count = signedOffset(arguments[1]);
        if (!count || *count < 0)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (!chargeInFrame(static_cast<std::size_t>(*count)))
          return stepLimitFailure(frame);
        std::string text;
        text.reserve(static_cast<std::size_t>(*count));
        for (std::int64_t index = 0; index < *count; ++index) {
          Location element;
          const auto resolved =
              resolvePointer(arguments[0], index, element, true);
          if (resolved.failure != ConstantEvaluationFailure::None)
            return fail(frame, resolved.failure);
          const auto byte = readLocation(element);
          const auto *character =
              byte ? std::get_if<CharacterLiteral>(&*byte.value) : nullptr;
          if (!character)
            return fail(frame, byte ? ConstantEvaluationFailure::InvalidOperands
                                    : byte.failure);
          text.push_back(static_cast<char>(character->value));
        }
        evaluated.value = std::move(text);
      } else if (instruction.intrinsic == IntrinsicKind::StorageBoundsCheck) {
        if (arguments.size() != 2)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto *index = std::get_if<ConstantInteger>(&arguments[0]);
        const auto *extent = std::get_if<ConstantInteger>(&arguments[1]);
        if (!index || !extent || index->negative || extent->negative)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (index->magnitude >= extent->magnitude)
          return fail(frame, ConstantEvaluationFailure::Panicked,
                      "Defined failure: index_out_of_bounds.");
        voidResult = true;
      } else if (const auto outcome =
                     intrinsicBooleanFailureOutcome(instruction.intrinsic)) {
        if (arguments.size() != 1 ||
            !std::holds_alternative<bool>(arguments[0]))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (!std::get<bool>(arguments[0]))
          return fail(
              frame, ConstantEvaluationFailure::Panicked,
              "Defined failure: " +
                  std::string(definedFailureCodeName(outcome->code)) + " (" +
                  std::string(definedFailureDetailName(outcome->detail)) +
                  ").");
        voidResult = true;
      } else if (instruction.receiver && arguments.empty() &&
                 (instruction.intrinsic == IntrinsicKind::StringViewSize ||
                  instruction.intrinsic == IntrinsicKind::StringViewEmpty)) {
        const auto text = operand(frame, *instruction.receiver);
        if (!text)
          return fail(frame, text.failure);
        evaluated = instruction.intrinsic == IntrinsicKind::StringViewSize
                        ? evaluateConstantTextSize(*text.value)
                        : evaluateConstantTextEmpty(*text.value);
      } else if (!instruction.receiver && arguments.empty() &&
                 instruction.intrinsic ==
                     IntrinsicKind::DefaultTypeParameterConstruction) {
        evaluated = defaultValue(instruction.info.type);
      } else if (!instruction.receiver && arguments.size() == 1 &&
                 (instruction.intrinsic ==
                      IntrinsicKind::NumericAliasConversion ||
                  instruction.intrinsic ==
                      IntrinsicKind::NumericTypeParameterConversion)) {
        evaluated =
            convertConstantToType(arguments.front(), instruction.info.type);
      }
    }
    if (!evaluated && !voidResult) {
      return fail(frame, evaluated.failure == ConstantEvaluationFailure::None
                             ? ConstantEvaluationFailure::UnsupportedExpression
                             : evaluated.failure);
    }
    if (instruction.result) {
      frame.values[*instruction.result] = evaluated.value;
      ++frame.valueEpochs[*instruction.result];
      if (reference && frame.valueReferences.empty())
        frame.valueReferences.resize(frame.values.size());
      if (*instruction.result < frame.valueReferences.size())
        frame.valueReferences[*instruction.result] = reference;
    }
    if (instruction.result && evaluated.value && !reference) {
      if (const MirPlaceId slot = hiddenSlot(frame.body, instruction)) {
        const auto published = writePlace(frame, slot, *evaluated.value, true);
        if (!published)
          return fail(frame, published.failure);
      }
    }
    if (instruction.loan && Kind != MirInstructionKind::Borrow) {
      const auto *loan = frame.body.findLoan(*instruction.loan);
      if (!loan)
        return fail(frame, ConstantEvaluationFailure::InvalidOperands);
      if (!reference) {
        if (!instruction.result || !evaluated)
          return fail(frame, ConstantEvaluationFailure::UnsupportedExpression);
        // The instruction's fresh result is an owned temporary: its loan,
        // such as an exclusive cursor carrier's, decides the access.
        reference = Location{.frame = &frame,
                             .root = MirPlaceRootKind::Value,
                             .cell = *instruction.result,
                             .epoch = frame.valueEpochs[*instruction.result],
                             .type = &observedType(instruction.info.type),
                             .access = loan->access};
      }
      if (loan->access == AccessMode::Mutable &&
          reference->access != AccessMode::Mutable)
        return fail(frame, ConstantEvaluationFailure::InvalidOperands);
      reference->access = loan->access;
      if (auto refused = admitLoan(frame, *loan);
          refused.failure != ConstantEvaluationFailure::None)
        return refused;
      frame.loans[*instruction.loan] =
          Loan{std::move(*reference), !loan->twoPhase};
    }
    for (const auto &input : instruction.operands) {
      if (input.kind == MirOperandKind::Move) {
        if (instruction.operation == MirOperation::PayloadExtract) {
          Location location;
          const auto located = locateOperand(frame, input, location);
          if (located.failure != ConstantEvaluationFailure::None)
            return fail(frame, located.failure);
          location.path.push_back({.kind = MirProjectionKind::Index,
                                   .constantIndex = *instruction.payloadIndex,
                                   .selection = *instruction.enumVariant});
          retired(location).push_back(
              {location.root, location.cell, location.epoch, location.path});
          continue;
        }
        const auto retired = retirePlace(frame, input.place);
        if (retired.failure != ConstantEvaluationFailure::None)
          return fail(frame, retired.failure);
      }
    }
    return {};
  }

  MirConstantEvaluation
  invoke(HirFunctionInstanceId id, std::span<const ConstantValue> arguments,
         std::size_t depth, std::optional<ConstantValue> receiver = {},
         std::span<const std::optional<Location>> argumentOrigins = {},
         std::optional<Location> receiverOrigin = {},
         std::optional<Location> *referenceResult = nullptr) {
    const auto *function = program.findFunctionInstance(id);
    // A constant view holds its own text, so a by-value view's runtime
    // borrow summary, such as a relayed text field (L-OWN-02), does not
    // constrain its evaluation. An unsafe callee runs too: every raw access
    // it performs is checked against the executor's own allocations.
    if (function == nullptr ||
        (!function->constexprFunction &&
         !(procedural && function->proceduralFunction)) ||
        function->virtualMethod ||
        function->definitionKind != MirDefinitionKind::Source ||
        (function->returnBorrowOrigin != BorrowOriginKind::None &&
         function->returnType.kind != SemanticType::Reference &&
         function->returnType.kind != SemanticType::Class &&
         function->returnType != SemanticType::StringView) ||
        function->entryKind != ProgramEntryKind::None ||
        function->linkage != LanguageLinkage::Gti ||
        (!observedStorageType(function->returnType) &&
         function->returnType != SemanticType::Void) ||
        arguments.size() != function->parameterTypes.size()) {
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
              .function = id,
              .detail =
                  "Constant MIR calls require a supported constexpr function."};
    }
    const bool instanceMethod = function->owner && !function->staticMember;
    if (instanceMethod != receiver.has_value())
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
              .function = id};
    if (receiver) {
      const auto *owner = program.findClassInstance(*function->owner);
      if (!owner || !storageType(owner->type))
        return {.failure = ConstantEvaluationFailure::UnsupportedType,
                .function = id};
      // A receiver that is not exact fails at the callee's entry, before
      // its frame exists; a step limit there carries no detail.
      const TraceFailureScope traced(*this, traceFailure,
                                     TracePosition{.function = id},
                                     TraceMessage::BoundedLimit);
      const auto exact = exactValue(*receiver, owner->type);
      // A step limit reached while checking the receiver is reported as the
      // step limit, not as a receiver that lost its value.
      if (!exact)
        return {.failure = exact.failure,
                .function = id,
                .body = {MirBodyKind::Function, id},
                .detail =
                    exact.failure == ConstantEvaluationFailure::ResourceLimit
                        ? std::string()
                        : "The constant receiver does not retain an exact live "
                          "value."};
    }
    return executeBody(
        function->body, {MirBodyKind::Function, id}, function->returnType,
        function->parameterTypes, function->parameterBindings, arguments, depth,
        std::move(receiver), argumentOrigins, std::move(receiverOrigin),
        function->receiverMutability != ReceiverMutability::ReadOnly
            ? AccessMode::Mutable
            : AccessMode::ReadOnly,
        referenceResult);
  }

  MirConstantEvaluation
  construct(HirConstructorInstanceId id,
            std::span<const ConstantValue> arguments, std::size_t depth,
            std::span<const std::optional<Location>> origins = {}) {
    const auto *constructor = program.findConstructorInstance(id);
    const auto *owner =
        constructor ? program.findClassInstance(constructor->owner) : nullptr;
    if (!constructor || !owner ||
        (!constructor->constexprConstructor &&
         !constructor->generatedDefault) ||
        constructor->requiresUnsafe ||
        constructor->definitionKind != MirDefinitionKind::Source ||
        !storageType(owner->type) ||
        arguments.size() != constructor->parameterTypes.size())
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
              .body = {MirBodyKind::Constructor, id}};
    if (!procedural::constructorSchedule(
            constructor, owner,
            [&](SymbolId symbol, MirValueId idValue, const SemanticType &type) {
              auto &pending = declarativeFields[&constructor->body];
              if (std::none_of(pending.begin(), pending.end(),
                               [&](const DeclarativeField &entry) {
                                 return entry.symbol == symbol;
                               }))
                pending.push_back(
                    {.symbol = symbol, .value = idValue, .type = type});
            }))
      return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
              .body = {MirBodyKind::Constructor, id}};
    ConstantAggregate receiver{
        .kind = ConstantAggregateKind::Object,
        .identity = owner->declaration,
        .exactType = std::make_shared<const SemanticType>(owner->type)};
    return executeBody(constructor->body, {MirBodyKind::Constructor, id},
                       owner->type, constructor->parameterTypes,
                       constructor->parameterBindings, arguments, depth,
                       makeConstantAggregate(std::move(receiver)), origins, {},
                       AccessMode::Mutable);
  }

  // A constructor's Stored loan naming a reference field binds that field
  // to the loan's referent; a carrier-valued field only records provenance.
  ConstantEvaluation publishStoredField(Frame &frame, const MirLoan &loan,
                                        const Location &referent) {
    if (frame.address.kind != MirBodyKind::Constructor ||
        loan.kind != MirLoanKind::Stored || loan.storedField == 0)
      return {};
    const auto *constructor =
        program.findConstructorInstance(frame.address.owner);
    const auto *owner =
        constructor ? program.findClassInstance(constructor->owner) : nullptr;
    if (!owner)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    const auto field =
        std::find_if(owner->declaredFields.begin(), owner->declaredFields.end(),
                     [&](const MirClassFieldInfo &candidate) {
                       return candidate.symbol == loan.storedField;
                     });
    if (field == owner->declaredFields.end())
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    if (field->type.kind != SemanticType::Reference)
      return {};
    auto *aggregate =
        frame.receiver ? std::get_if<ConstantAggregateValue>(&*frame.receiver)
                       : nullptr;
    if (!aggregate || !aggregate->value ||
        std::any_of(aggregate->value->fields.begin(),
                    aggregate->value->fields.end(),
                    [&](const ConstantAggregateField &item) {
                      return item.symbol == field->symbol;
                    }))
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    auto formed = formReference(referent, field->type);
    if (!formed)
      return formed;
    if (!charge(aggregate->value->fields.size() + 1))
      return {.failure = ConstantEvaluationFailure::ResourceLimit};
    auto updated = *aggregate->value;
    updated.fields.push_back({field->symbol, std::move(*formed.value)});
    frame.receiver = makeConstantAggregate(std::move(updated));
    return {};
  }

  MirConstantEvaluation admitLoan(Frame &frame, const MirLoan &loan) const {
    const auto *source = frame.body.findPlace(loan.source);
    // A loan's stored dependencies and alternative owners are verified
    // provenance: execution designates exactly the place its Borrow or
    // entry binding selected, and a stored-reference field designates its
    // referent (formReference). A dependency retained until cleanup
    // belongs to a carrier whose destructor still uses it, which stays
    // outside this profile.
    if (loan.lifecycleBound || source == nullptr || !supportedPlace(*source))
      return fail(frame, ConstantEvaluationFailure::UnsupportedType,
                  "Constant MIR only admits checked loans to supported "
                  "values, without cleanup-bound reference carriers.");
    return {};
  }

  MirConstantEvaluation
  executeBody(const MirBody &body, MirBodyAddress address,
              const SemanticType &returnType,
              const std::vector<SemanticType> &parameterTypes,
              const std::vector<HirBindingId> &parameterBindings,
              std::span<const ConstantValue> arguments, std::size_t depth,
              std::optional<ConstantValue> receiver = {},
              std::span<const std::optional<Location>> argumentOrigins = {},
              std::optional<Location> receiverOrigin = {},
              AccessMode receiverAccess = AccessMode::ReadOnly,
              std::optional<Location> *referenceResult = nullptr) {
    // Every executed call, constructor and destructor body enters here, one
    // native frame chain per nested call; the depth bound is limits.callDepth
    // (CompileLimits::constexprDepth), never the host stack.
    if (nativeStackNearlyExhausted())
      return onFreshNativeStack([&] {
        return executeBody(
            body, address, returnType, parameterTypes, parameterBindings,
            arguments, depth, std::move(receiver), argumentOrigins,
            std::move(receiverOrigin), receiverAccess, referenceResult);
      });
    Frame frame{
        .body = body,
        .address = address,
        .values =
            std::vector<std::optional<ConstantValue>>(body.values.size() + 1),
        .places =
            std::vector<std::optional<ConstantValue>>(body.places.size() + 1),
        .loans = std::vector<std::optional<Loan>>(body.loans.size() + 1),
        .placeEpochs = std::vector<std::size_t>(body.places.size() + 1),
        .valueEpochs = std::vector<std::size_t>(body.values.size() + 1),
        .liveDrops = std::vector<bool>(body.dropObligations.size() + 1),
        .block = body.entry,
        .receiver = std::move(receiver),
        .receiverOrigin = std::move(receiverOrigin),
        .receiverAccess = receiverAccess,
        .serial = ++frameSerials};
    liveFrames.insert(frame.serial);
    activeFrames.push_back(&frame);
    struct FrameExit {
      std::unordered_set<std::size_t> &live;
      std::vector<const Frame *> &active;
      std::size_t serial;
      ~FrameExit() {
        live.erase(serial);
        active.pop_back();
      }
    } frameExit{liveFrames, activeFrames, frame.serial};
    if (!admitsDepth(depth)) {
      auto failure = depthLimitFailure(frame);
      failure.entered = false;
      return failure;
    }
    // A program that was judged as a whole can have objects that no constant
    // supports, on a path that this evaluation doesn't take. There, `destroy`
    // and `admitLoan` ask when the object or the loan comes up.
    // A macro asks beforehand, as its compiled form does.
    const bool eager = procedural || !program.isStagedForNativeCheck();
    for (const auto &obligation : body.dropObligations) {
      frame.liveDrops[obligation.id] = obligation.initiallyActive;
      if ((eager || obligation.initiallyActive) &&
          !storageType(obligation.dropType.type)) {
        return fail(frame, ConstantEvaluationFailure::UnsupportedType,
                    "Constant MIR cannot execute this cleanup type.");
      }
    }
    if (eager)
      for (const auto &loan : body.loans)
        if (auto refused = admitLoan(frame, loan);
            refused.failure != ConstantEvaluationFailure::None)
          return refused;
    // Refuse optimizer-dependent eligibility, including rewrites in untaken
    // branches. Semantic staging must supply the canonical unoptimized body.
    for (const auto &block : body.blocks) {
      if (block.terminator.provenance.kind !=
              MirTerminatorProvenanceKind::None ||
          !block.parameters.empty()) {
        return fail(frame, ConstantEvaluationFailure::UnsupportedExpression,
                    "Constant evaluation requires canonical unoptimized MIR.");
      }
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone || (instruction.literalProvenance.kind !=
                                          MirLiteralProvenanceKind::None &&
                                      instruction.literalProvenance.kind !=
                                          MirLiteralProvenanceKind::Source)) {
          return fail(
              frame, ConstantEvaluationFailure::UnsupportedExpression,
              "Constant evaluation requires canonical unoptimized MIR.");
        }
      }
    }
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      const auto &type = parameterTypes[index];
      if (!observedStorageType(type)) {
        return fail(frame, ConstantEvaluationFailure::UnsupportedType);
      }
      const SemanticType *expected = &observedType(type);
      if (readOnlyErasedReference(type)) {
        if (index >= argumentOrigins.size() || !argumentOrigins[index] ||
            !argumentOrigins[index]->erased ||
            argumentOrigins[index]->access != AccessMode::ReadOnly ||
            !argumentOrigins[index]->type)
          return fail(frame, ConstantEvaluationFailure::NonConstantReference);
        expected = argumentOrigins[index]->type;
      }
      const auto exact = [&] {
        const TraceFailureScope traced(*this, traceFailure, tracePosition,
                                       TraceMessage::BoundedLimit);
        return exactValue(arguments[index], *expected);
      }();
      if (!exact) {
        // Checking an exact argument charges its value structure. Exhausting
        // that work is a resource failure, not evidence of a type mismatch.
        return fail(
            frame, exact.failure,
            exact.failure == ConstantEvaluationFailure::ResourceLimit
                ? std::string()
                : "Constant argument does not have the exact parameter type.");
      }
    }
    // Parameter types are concrete/expanded; bindings retain declaration
    // arity. Bind each concrete pack exactly once, including an empty pack.
    std::size_t argumentIndex = 0;
    for (const auto binding : parameterBindings) {
      const auto place = std::find_if(
          body.places.begin(), body.places.end(), [&](const auto &item) {
            return item.root == MirPlaceRootKind::Binding &&
                   item.projections.empty() && item.binding == binding;
          });
      const bool pack = place != body.places.end() &&
                        place->type.kind == SemanticType::TypePack;
      const auto count = pack ? place->type.arguments.size() : 1;
      if (count > arguments.size() - argumentIndex)
        return fail(frame, ConstantEvaluationFailure::InvalidOperands);
      if (place != body.places.end()) {
        const auto storage = cell(frame, place->id);
        if (!storage)
          return fail(frame, ConstantEvaluationFailure::UnsupportedType);
        if (pack) {
          if (!charge(count))
            return fail(frame, ConstantEvaluationFailure::ResourceLimit);
          ConstantAggregate value{
              .kind = ConstantAggregateKind::Array,
              .exactType = std::make_shared<const SemanticType>(place->type)};
          value.elements.assign(arguments.begin() + argumentIndex,
                                arguments.begin() + argumentIndex + count);
          frame.places[storage] = makeConstantAggregate(std::move(value));
        } else {
          frame.places[storage] = arguments[argumentIndex];
          if (place->type.kind == SemanticType::Reference &&
              argumentIndex < argumentOrigins.size() &&
              argumentOrigins[argumentIndex]) {
            if (frame.references.empty())
              frame.references.resize(frame.places.size());
            frame.references[storage] = argumentOrigins[argumentIndex];
          }
        }
        ++frame.placeEpochs[storage];
      }
      argumentIndex += count;
    }
    if (argumentIndex != arguments.size())
      return fail(frame, ConstantEvaluationFailure::InvalidOperands);
    for (const auto &loan : body.loans) {
      if (!loan.entry)
        continue;
      Location location;
      const auto located = locate(frame, loan.source, location);
      if (located.failure != ConstantEvaluationFailure::None)
        return fail(frame, located.failure);
      const auto value = readLocation(location);
      if (!value)
        return fail(frame, value.failure);
      // A carrier's self-sourced Stored entry loan states the dependency its
      // stored reference retains, which may be exclusive under a read-only
      // receiver. It grants no access to the carrier itself: accesses go
      // through the stored reference's own designator.
      const bool carrierProvenance =
          loan.kind == MirLoanKind::Stored && loan.storedField == 0;
      if (loan.access == AccessMode::Mutable &&
          location.access != AccessMode::Mutable && !carrierProvenance)
        return fail(
            frame, ConstantEvaluationFailure::InvalidOperands,
            "Entry loan requests mutable access to a read-only origin.");
      if (!carrierProvenance)
        location.access = loan.access;
      if (auto refused = admitLoan(frame, loan);
          refused.failure != ConstantEvaluationFailure::None)
        return refused;
      const auto published = publishStoredField(frame, loan, location);
      if (published.failure != ConstantEvaluationFailure::None)
        return fail(frame, published.failure);
      frame.loans[loan.id] = Loan{std::move(location), true};
    }
    Activation activation{*this, frame, depth, returnType, referenceResult};
    while (const auto *block = body.findBlock(frame.block)) {
      for (const auto &instruction : block->instructions) {
        if (!instructionStep(instruction.kind)(activation, instruction))
          return std::move(activation.result);
      }
      if (!blockEdge(block->terminator.kind)(activation, *block))
        return std::move(activation.result);
    }
    return fail(frame, ConstantEvaluationFailure::UnsupportedExpression);
  }

  // One body's execution. Each instruction and terminator kind has its own
  // specialized operation, picked once per dispatch.
  struct Activation {
    Evaluation &owner;
    Frame &frame;
    std::size_t depth;
    const SemanticType &returnType;
    std::optional<Location> *referenceResult;
    MirConstantEvaluation result;
  };
  // False stops the body: the activation holds its result or failure.
  using InstructionStep = bool (*)(Activation &, const MirInstruction &);
  using BlockEdge = bool (*)(Activation &, const MirBlock &);

  template <MirInstructionKind Kind>
  static bool step(Activation &a, const MirInstruction &instruction) {
    auto &e = a.owner;
    a.frame.instruction = instruction.id;
    if (e.procedural && e.procedural->cancelled && e.procedural->cancelled())
      throw SyntaxError("Syntax request cancelled.");
    if (e.traceSteps)
      e.traceStep(1, e.steps + 1, &a.frame, TraceMessage::MirSteps);
    if (e.steps++ >= e.limits.steps) {
      a.result = e.stepLimitFailure(a.frame);
      return false;
    }
    auto result = e.operation<Kind>(a.frame, instruction, a.depth);
    if (result.failure != ConstantEvaluationFailure::None) {
      a.result = std::move(result);
      return false;
    }
    e.applyLifecycle(a.frame, instruction.lifecycle);
    return true;
  }

  template <MirTerminatorKind Kind>
  static bool edge(Activation &a, const MirBlock &block) {
    auto result = a.owner.terminate<Kind>(a.frame, block, a.returnType,
                                          a.referenceResult);
    if constexpr (Kind == MirTerminatorKind::Goto ||
                  Kind == MirTerminatorKind::Invoke ||
                  Kind == MirTerminatorKind::Branch ||
                  Kind == MirTerminatorKind::Switch) {
      if (result.failure == ConstantEvaluationFailure::None)
        return true;
    }
    a.result = std::move(result);
    return false;
  }

  static InstructionStep instructionStep(MirInstructionKind kind) {
    using K = MirInstructionKind;
    switch (kind) {
    case K::Compute:
      return step<K::Compute>;
    case K::Load:
      return step<K::Load>;
    case K::Initialize:
      return step<K::Initialize>;
    case K::Assign:
      return step<K::Assign>;
    case K::Modify:
      return step<K::Modify>;
    case K::Move:
      return step<K::Move>;
    case K::Borrow:
      return step<K::Borrow>;
    case K::ActivateBorrow:
      return step<K::ActivateBorrow>;
    case K::CallInput:
      return step<K::CallInput>;
    case K::Call:
      return step<K::Call>;
    case K::Construct:
      return step<K::Construct>;
    case K::Drop:
      return step<K::Drop>;
    case K::EndBorrow:
      return step<K::EndBorrow>;
    case K::Lifecycle:
      return step<K::Lifecycle>;
    case K::AllocateObject:
      return step<K::AllocateObject>;
    case K::CleanupBeforeAssign:
      return step<K::CleanupBeforeAssign>;
    case K::ParkRangeCursor:
      return step<K::ParkRangeCursor>;
    case K::RestoreRangeCursor:
      return step<K::RestoreRangeCursor>;
    default:
      return step<K::CallBody>;
    }
  }
  static BlockEdge blockEdge(MirTerminatorKind kind) {
    using K = MirTerminatorKind;
    switch (kind) {
    case K::None:
      return edge<K::None>;
    case K::Goto:
      return edge<K::Goto>;
    case K::Branch:
      return edge<K::Branch>;
    case K::Switch:
      return edge<K::Switch>;
    case K::Invoke:
      return edge<K::Invoke>;
    case K::Return:
      return edge<K::Return>;
    case K::Exit:
      return edge<K::Exit>;
    default:
      return edge<K::Unreachable>;
    }
  }

  template <MirTerminatorKind Kind>
  MirConstantEvaluation terminate(Frame &frame, const MirBlock &block,
                                  const SemanticType &returnType,
                                  std::optional<Location> *referenceResult) {
    frame.instruction = 0;
    if (traceSteps)
      traceStep(1, steps + 1, &frame, TraceMessage::MirSteps);
    if (steps++ >= limits.steps)
      return stepLimitFailure(frame);
    const auto &terminator = block.terminator;
    switch (Kind) {
    case MirTerminatorKind::Goto:
    case MirTerminatorKind::Invoke:
      // A failed scalar operation already returned a located constant
      // failure. Successful Invoke follows exactly the represented edge.
      applyLifecycle(frame, terminator.successLifecycle);
      frame.block = terminator.target;
      return {};
    case MirTerminatorKind::Branch: {
      const auto condition = terminator.value
                                 ? operand(frame, *terminator.value)
                                 : ConstantEvaluation{};
      const auto *value =
          condition ? std::get_if<bool>(&*condition.value) : nullptr;
      if (value == nullptr)
        return fail(frame, ConstantEvaluationFailure::InvalidOperands);
      frame.block = *value ? terminator.target : terminator.elseTarget;
      return {};
    }
    case MirTerminatorKind::Switch: {
      const auto subject = terminator.value ? operand(frame, *terminator.value)
                                            : ConstantEvaluation{};
      if (!subject)
        return fail(frame, subject.failure);
      MirBlockId selected = terminator.target;
      for (const auto &arm : terminator.switchTargets) {
        if (!arm.value)
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        const auto &label = *arm.value;
        if (const auto *node =
                std::get_if<ConstantAggregateValue>(&*subject.value);
            node && node->value &&
            node->value->kind == ConstantAggregateKind::PayloadEnum) {
          if (label.kind != SwitchCaseKind::Enumerator ||
              label.enumOwner != node->value->identity || label.value.negative)
            return fail(frame, ConstantEvaluationFailure::InvalidOperands);
          if (node->value->variant == label.value.magnitude) {
            selected = arm.target;
            break;
          }
          continue;
        }
        ConstantValue value;
        if (label.kind == SwitchCaseKind::Character) {
          value = CharacterLiteral{
              static_cast<std::uint8_t>(label.value.magnitude)};
        } else if (label.kind == SwitchCaseKind::Integer) {
          const auto domain = constantIntegerDomain(label.type);
          if (!domain)
            return fail(frame, ConstantEvaluationFailure::UnsupportedType);
          value = makeConstantInteger({.negative = label.value.negative,
                                       .magnitude = label.value.magnitude},
                                      *domain);
        } else if (label.kind == SwitchCaseKind::Enumerator &&
                   label.type.kind == SemanticType::Enum &&
                   label.type.enumId == label.enumOwner) {
          const auto enumerator = enumValue(label.type, label.value);
          if (!enumerator)
            return fail(frame, enumerator.failure);
          value = *enumerator.value;
        } else {
          return fail(frame, ConstantEvaluationFailure::UnsupportedType);
        }
        const auto equal = evaluateConstantBinary(TokenKind::EQUAL_EQUAL,
                                                  *subject.value, value);
        if (!equal)
          return fail(frame, equal.failure);
        if (std::get<bool>(*equal.value)) {
          selected = arm.target;
          break;
        }
      }
      frame.block = selected;
      return {};
    }
    case MirTerminatorKind::Return: {
      if (frame.address.kind == MirBodyKind::Constructor && frame.receiver) {
        if (const auto pending = declarativeFields.find(&frame.body);
            pending != declarativeFields.end()) {
          const auto *aggregate =
              std::get_if<ConstantAggregateValue>(&*frame.receiver);
          if (!aggregate || !aggregate->value)
            return fail(frame, ConstantEvaluationFailure::UnsupportedType);
          auto updated = *aggregate->value;
          for (const auto &entry : pending->second) {
            const auto &value = frame.values[entry.value];
            if (!value ||
                std::any_of(updated.fields.begin(), updated.fields.end(),
                            [&](const ConstantAggregateField &item) {
                              return item.symbol == entry.symbol;
                            }))
              return fail(frame, ConstantEvaluationFailure::InvalidOperands);
            const auto converted = exactValue(*value, entry.type);
            if (!converted)
              return fail(frame, converted.failure);
            updated.fields.push_back({entry.symbol, *value});
          }
          // Keep the declaration order an Initialize schedule produces, so
          // equal objects have one exact constant representation.
          if (const auto *instance = record(returnType)) {
            std::vector<ConstantAggregateField> ordered;
            for (const auto &field : instance->declaredFields)
              for (const auto &item : updated.fields)
                if (item.symbol == field.symbol)
                  ordered.push_back(item);
            if (ordered.size() == updated.fields.size())
              updated.fields = std::move(ordered);
          }
          frame.receiver = makeConstantAggregate(std::move(updated));
        }
        const auto complete = exactValue(*frame.receiver, returnType);
        return complete ? MirConstantEvaluation{.value = complete.value}
                        : fail(frame, complete.failure);
      }
      if (returnType == SemanticType::Void)
        return {.voidResult = true};
      const auto result = terminator.value ? operand(frame, *terminator.value)
                                           : ConstantEvaluation{};
      if (!result)
        return fail(frame, result.failure == ConstantEvaluationFailure::None
                               ? ConstantEvaluationFailure::NonConstantReference
                               : result.failure);
      const SemanticType *expected = &observedType(returnType);
      if (returnType.kind == SemanticType::Reference && referenceResult) {
        Location location;
        const auto located = locateOperand(frame, *terminator.value, location);
        if (located.failure != ConstantEvaluationFailure::None)
          return fail(frame, located.failure);
        if (location.frame == &frame ||
            (returnType.referenceAccess == AccessMode::Mutable &&
             location.access != AccessMode::Mutable))
          return fail(frame, ConstantEvaluationFailure::NonConstantReference,
                      "A constant reference result must retain its caller's "
                      "live origin and access.");
        location.access = returnType.referenceAccess;
        if (location.erased != readOnlyErasedReference(returnType))
          return fail(frame, ConstantEvaluationFailure::InvalidOperands);
        if (location.erased)
          expected = location.type;
        *referenceResult = std::move(location);
      }
      const auto converted = convertValue(*result.value, *expected);
      return converted ? MirConstantEvaluation{.value = converted.value}
                       : fail(frame, converted.failure);
    }
    case MirTerminatorKind::None:
    case MirTerminatorKind::Exit:
      // A storage initializer body completes at its end or its exit.
      if (frame.address.kind == MirBodyKind::Module ||
          frame.address.kind == MirBodyKind::StaticFieldInitializers)
        return {.voidResult = true};
      return fail(frame, ConstantEvaluationFailure::UnsupportedExpression,
                  "Terminator is outside the constant MIR execution profile.");
    default:
      return fail(frame, ConstantEvaluationFailure::UnsupportedExpression,
                  "Terminator is outside the constant MIR execution profile.");
    }
  }

  // A temporary produced only inside a conditional arm or a `&&`/`||`
  // operand lives in the one hidden Temporary slot that carries its value
  // obligation through the CFG merge. MIR retargets its producer there or
  // arms the obligation on the producer's Invoke success edge; either way the
  // producer, of whatever kind (a call, a construction, an arithmetic
  // result), publishes its result into that slot. Index each slot by the
  // producer the shared materialization query resolves.
  MirPlaceId hiddenSlot(const MirBody &body, const MirInstruction &producer) {
    auto [slots, inserted] = hiddenSlots.try_emplace(&body);
    if (inserted) {
      for (const auto &obligation : body.dropObligations) {
        const auto *place = body.findPlace(obligation.place);
        if (obligation.kind != MirDropObligationKind::Value ||
            place == nullptr || place->root != MirPlaceRootKind::Temporary ||
            place->sourceValue != obligation.value)
          continue;
        const auto *source =
            findMirTemporaryMaterialization(body, *place, obligation.value)
                .producer;
        if (source != nullptr)
          slots->second.emplace(source->id, place->id);
      }
    }
    const auto found = slots->second.find(producer.id);
    return found == slots->second.end() ? 0 : found->second;
  }

  using SyntaxValue = procedural::SyntaxValue;
  using RawSource = procedural::RawSource;
  bool syntaxType(const SemanticType &type) const {
    return procedural && type.kind == SemanticType::Class &&
           std::find(procedural->types.begin(), procedural->types.end(),
                     type) != procedural->types.end();
  }
  template <typename T> ConstantValue syntaxValue(T value) {
    SyntaxValue capability = value;
    auto node = std::make_shared<const ConstantAggregate>(
        ConstantAggregate{.kind = ConstantAggregateKind::TransientSyntax,
                          .exactType = std::make_shared<const SemanticType>(
                              procedural->types[capability.index()])});
    syntaxValues.emplace(node.get(), std::move(capability));
    syntaxNodes.push_back(node); // Keep identities unique for this request.
    return ConstantAggregateValue{std::move(node)};
  }

  const SyntaxValue &capability(const ConstantValue &value) const {
    const auto *node = std::get_if<ConstantAggregateValue>(&value);
    if (!node || !node->value)
      throw SyntaxError("Invalid procedural capability value.");
    const auto found = syntaxValues.find(node->value.get());
    if (found == syntaxValues.end())
      throw SyntaxError("Foreign or mistyped procedural capability value.");
    return found->second;
  }
  template <typename T> T syntaxHandle(const ConstantValue &value) const {
    if (auto handle = std::get_if<T>(&capability(value)))
      return *handle;
    throw SyntaxError("Foreign or mistyped procedural capability value.");
  }
  ConstantEvaluation executeSyntax(const MirInstruction &instruction,
                                   std::span<const ConstantValue> args) {
    const auto sig = procedural::signature(instruction.intrinsic);
    const auto &types = procedural->types;
    if (sig.arity() != args.size() ||
        instruction.operands.size() != args.size() ||
        instruction.info.type != sig.type(sig.result, types))
      throw SyntaxError("Invalid procedural intrinsic signature.");
    std::array<procedural::Argument, 3> values{};
    // Services read text through a stable string; a constant is a shared
    // slice of its bytes.
    std::array<std::string, 3> texts;
    {
      // Checking an argument charges its measure. A step limit reached
      // there is the step limit, not an invalid argument.
      const TraceFailureScope traced(
          *this, ConstantEvaluationFailure::ResourceLimit, tracePosition,
          TraceMessage::ProceduralSteps);
      for (std::size_t i = 0; i < args.size(); ++i) {
        auto slot = sig.parameters[i];
        auto type = sig.type(slot, types);
        if (instruction.operands[i].type != type)
          throw SyntaxError("Invalid procedural intrinsic argument type.");
        const auto checked = exactValue(args[i], type);
        if (checked.failure == ConstantEvaluationFailure::ResourceLimit)
          throw SyntaxLimitError(&CompileLimits::constexprSteps,
                                 "Procedural constexpr-steps limit exceeded.");
        if (!checked)
          throw SyntaxError("Invalid procedural intrinsic argument type.");
        auto &v = values[i];
        if (slot == procedural::Slot::Text) {
          const auto *bytes = constantText(args[i]);
          if (!bytes)
            throw SyntaxError("Syntax spelling requires compile-time text.");
          texts[i] = std::string(*bytes);
          v.text = &texts[i];
        } else if (slot == procedural::Slot::Index) {
          const auto *index = std::get_if<ConstantInteger>(&args[i]);
          if (!index || index->negative)
            throw SyntaxError("Syntax index must be nonnegative.");
          v.index = index->magnitude;
        } else {
          v.handle = capability(args[i]);
          if (v.handle.index() != static_cast<unsigned>(slot))
            throw SyntaxError(
                "Foreign or mistyped procedural capability value.");
        }
      }
    }
    procedural::Services services{
        procedural->arena,
        [this](std::size_t work) { return chargeProcedural(work); },
        syntaxDiagnostic, procedural->inputs,
        [this](std::size_t work) { return charge(work); }};
    auto answer = services.invoke(instruction.intrinsic,
                                  std::span(values).first(args.size()));
    if (answer.failure != ConstantEvaluationFailure::None)
      return {.failure = answer.failure};
    if (auto *handle = std::get_if<SyntaxValue>(&answer.value))
      return {.value = syntaxValue(std::move(*handle))};
    if (auto *value = std::get_if<bool>(&answer.value))
      return {.value = *value};
    if (auto *value = std::get_if<std::string>(&answer.value))
      return {.value = std::move(*value)};
    auto domain = constantIntegerDomain(instruction.info.type);
    if (!domain)
      return {.failure = ConstantEvaluationFailure::InvalidOperands};
    return {.value = makeConstantInteger(
                {.magnitude = std::get<std::uint64_t>(answer.value)}, *domain)};
  }
  const MirProgram &program;
  MirConstantLimits limits;
  std::size_t *callHeadroom = nullptr;
  // Observe both depth checks, including cleanup calls that do not enter
  // a source body. Never increase the remaining allowance of the parent.
  bool admitsDepth(std::size_t depth) const {
    if (callHeadroom)
      *callHeadroom =
          depth >= limits.callDepth
              ? 0
              : std::min(*callHeadroom, limits.callDepth - depth - 1);
    return depth < limits.callDepth;
  }
  bool verified = false;
  MirProceduralRequest *procedural = nullptr;
  mutable bool recordsIndexed = false;
  mutable std::unordered_map<std::uint64_t,
                             std::vector<const MirClassInstance *>>
      records;
  mutable std::unordered_map<std::uint64_t,
                             std::vector<std::pair<SemanticType, bool>>>
      storageTypes;
  mutable std::unordered_map<const MirPlace *, bool> supportedPlaces;
  mutable std::unordered_map<const MirPlace *, MirPlaceId> canonicalCells;
  std::unordered_map<const std::string *, ConstantText> literalTexts;
  std::unordered_map<const ConstantAggregate *, SyntaxValue> syntaxValues;
  std::vector<std::shared_ptr<const ConstantAggregate>> syntaxNodes;
  std::optional<Diagnostic> syntaxDiagnostic;
  std::size_t steps = 0;
  bool stepLimitReached = false;
  // GTI_TRACE_MACRO_STEPS=1 records every step charge with the
  // (steps, failure, function, block, instruction) tuple the evaluation
  // reports if that charge is the first to overrun the step limit. A run at
  // budget k fails at the first charge whose before + amount exceeds k. The
  // lines are buffered and written together, so each evaluation's record
  // stays contiguous even when evaluations nest or run concurrently.
  const bool traceSteps = stepTraceRequested();
  bool traceBegun = false;
  std::uint64_t traceEval = 0;
  MirBodyAddress traceRoot{};
  std::string stepTrace;
  // The failure a charge reports where its caller turns an exhausted step
  // limit into another failure, and the position it reports where that is
  // not the executing frame's.
  ConstantEvaluationFailure traceFailure =
      ConstantEvaluationFailure::ResourceLimit;
  struct TracePosition {
    std::size_t function = 0;
    MirBlockId block = 0;
    MirInstructionId instruction = 0;
  };
  std::optional<TracePosition> tracePosition;
  // Syntax operations executing; their limit errors fail at their frame.
  std::size_t syntaxOperations = 0;
  // The detail a step-limit failure carries, which a procedural macro
  // prints as its diagnostic (after "This constexpr call requires the
  // verified MIR execution profile. " for an unsupported expression or
  // type). Other constant contexts print their own
  // bounded-limit text for every ResourceLimit failure.
  enum class TraceMessage : unsigned char {
    None,
    BoundedLimit,
    MirSteps,
    ProceduralSteps,
    ArgumentExact,
    ReceiverExact,
    IntrinsicArgument,
    PersistentInput,
    PublishedAddress,
    OutsideProfile,
    DestructionBody,
    Unlisted,
  };
  struct TraceMessageText {
    TraceMessage message;
    const char *id;
    const char *text;
  };
  // BoundedLimit carries no detail: the context names its subject, as in
  // "The procedural macro 'm' exceeded the compiler's bounded evaluation
  // limit." for a step-limit failure, or "... could not be evaluated during
  // compilation." for any other failure.
  static constexpr TraceMessageText kTraceMessages[] = {
      {TraceMessage::None, "none", ""},
      {TraceMessage::BoundedLimit, "bounded-limit", ""},
      {TraceMessage::MirSteps, "mir-steps",
       "Constant MIR execution-step limit exceeded."},
      {TraceMessage::ProceduralSteps, "procedural-steps",
       "Procedural constexpr-steps limit exceeded."},
      {TraceMessage::ArgumentExact, "argument-exact",
       "Constant argument does not have the exact parameter type."},
      {TraceMessage::ReceiverExact, "receiver-exact",
       "The constant receiver does not retain an exact live value."},
      {TraceMessage::IntrinsicArgument, "intrinsic-argument",
       "Invalid procedural intrinsic argument type."},
      {TraceMessage::PersistentInput, "persistent-input",
       "A constant request requires a persistent input."},
      {TraceMessage::PublishedAddress, "published-address",
       "A published constexpr address must refer to immutable constexpr "
       "program storage."},
      {TraceMessage::OutsideProfile, "outside-profile",
       "This operation is outside the procedural constant-execution "
       "profile."},
      {TraceMessage::DestructionBody, "destruction-body",
       "Constant destruction requires an available source body."},
      {TraceMessage::Unlisted, "unlisted", ""},
  };
  TraceMessage traceMessage = TraceMessage::BoundedLimit;
  struct TraceFailureScope {
    Evaluation &owner;
    ConstantEvaluationFailure previous;
    std::optional<TracePosition> previousPosition;
    TraceMessage previousMessage;
    TraceFailureScope(Evaluation &owner, ConstantEvaluationFailure failure,
                      std::optional<TracePosition> position = std::nullopt,
                      TraceMessage message = TraceMessage::BoundedLimit)
        : owner(owner), previous(owner.traceFailure),
          previousPosition(std::move(owner.tracePosition)),
          previousMessage(owner.traceMessage) {
      owner.traceFailure = failure;
      owner.tracePosition = std::move(position);
      owner.traceMessage = message;
    }
    ~TraceFailureScope() {
      owner.traceFailure = previous;
      owner.tracePosition = std::move(previousPosition);
      owner.traceMessage = previousMessage;
    }
  };

  // A charge whose failure the executing instruction reports through
  // stepLimitFailure, with the MIR execution-step detail.
  bool chargeInFrame(std::size_t amount) {
    const TraceFailureScope traced(*this, traceFailure, tracePosition,
                                   TraceMessage::MirSteps);
    return charge(amount);
  }

  bool chargeProcedural(std::size_t amount) {
    const TraceFailureScope traced(*this, traceFailure, tracePosition,
                                   TraceMessage::ProceduralSteps);
    return charge(amount);
  }

  static const char *traceMessageId(const MirConstantEvaluation &result) {
    // Lines index the table by TraceMessage, so its order must match.
    static_assert([] {
      for (std::size_t i = 0; i < std::size(kTraceMessages); ++i)
        if (static_cast<std::size_t>(kTraceMessages[i].message) != i)
          return false;
      return std::size(kTraceMessages) ==
             static_cast<std::size_t>(TraceMessage::Unlisted) + 1;
    }());
    if (result.failure == ConstantEvaluationFailure::None)
      return kTraceMessages[0].id;
    if (result.detail.empty())
      return kTraceMessages[1].id;
    for (const auto &entry : kTraceMessages)
      if (*entry.text != '\0' && result.detail == entry.text)
        return entry.id;
    return "unlisted";
  }

  static bool stepTraceRequested() {
    static const bool requested = [] {
      const char *value = std::getenv("GTI_TRACE_MACRO_STEPS");
      return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return requested;
  }

  void traceStep(std::size_t amount, std::size_t reported, const Frame *frame,
                 std::optional<TraceMessage> fixed = std::nullopt) {
    if (!traceBegun) {
      static std::atomic<std::uint64_t> evaluations{0};
      traceBegun = true;
      traceEval = ++evaluations;
      char line[160];
      std::snprintf(line, sizeof line,
                    "macro-step-begin eval=%llu name=%s:%llu limit=%zu\n",
                    static_cast<unsigned long long>(traceEval),
                    traceRoot.kind == MirBodyKind::Constructor ? "constructor"
                                                               : "function",
                    static_cast<unsigned long long>(traceRoot.owner),
                    limits.steps);
      stepTrace += line;
    }
    TracePosition at;
    if (tracePosition)
      at = *tracePosition;
    else if (frame != nullptr)
      at = {.function = frame->address.kind == MirBodyKind::Function
                            ? frame->address.owner
                            : 0,
            .block = frame->block,
            .instruction = frame->instruction};
    char line[256];
    char request[40] = "";
    if (procedural)
      std::snprintf(request, sizeof request, " request=%llu",
                    static_cast<unsigned long long>(procedural->traceRequest));
    std::snprintf(
        line, sizeof line,
        "macro-step eval=%llu%s before=%zu amount=%zu steps=%zu failure=%u "
        "message=%s function=%llu block=%llu instruction=%llu\n",
        static_cast<unsigned long long>(traceEval), request, steps, amount,
        reported, static_cast<unsigned>(traceFailure),
        kTraceMessages[static_cast<std::size_t>(fixed.value_or(traceMessage))]
            .id,
        static_cast<unsigned long long>(at.function),
        static_cast<unsigned long long>(at.block),
        static_cast<unsigned long long>(at.instruction));
    stepTrace += line;
  }

  void finishStepTrace(const MirConstantEvaluation &result) {
    if (!traceBegun)
      return;
    char line[200];
    std::snprintf(line, sizeof line,
                  "macro-step-end eval=%llu steps=%zu failure=%u message=%s "
                  "function=%llu block=%llu instruction=%llu\n",
                  static_cast<unsigned long long>(traceEval), result.steps,
                  static_cast<unsigned>(result.failure), traceMessageId(result),
                  static_cast<unsigned long long>(result.function),
                  static_cast<unsigned long long>(result.block),
                  static_cast<unsigned long long>(result.instruction));
    stepTrace += line;
    static std::mutex output;
    const std::lock_guard lock(output);
    std::fwrite(stepTrace.data(), 1, stepTrace.size(), stderr);
    std::fflush(stderr);
    stepTrace.clear();
    traceBegun = false;
  }
  std::vector<std::unique_ptr<Allocation>> heap;
  std::vector<PointerBase> pointerBases;
  // Designators held by stored-reference fields (TransientReference).
  std::vector<PointerBase> referenceBases;
  std::unordered_set<std::size_t> liveFrames;
  // The executing frames, innermost last, for failures raised outside a
  // frame's own instruction (structure nesting).
  std::vector<const Frame *> activeFrames;
  // The types storageTypeUncached is inside, outermost first.
  mutable std::vector<const SemanticType *> storageTypesEntered;
  std::size_t frameSerials = 0;
  std::unordered_map<SymbolId, std::size_t> programStorage;
  std::vector<const MirBody *> initializedStorageBodies;
  const MirBody *initializingStorage = nullptr;
  std::size_t heapUnits = 0;
  std::unordered_map<const MirBody *,
                     std::unordered_map<MirInstructionId, MirPlaceId>>
      hiddenSlots;
  // Text fields a constructor body publishes through its record, keyed by
  // that body; each is written from its exact SSA value at completion.
  struct DeclarativeField {
    std::size_t symbol = 0;
    MirValueId value = 0;
    SemanticType type;
  };
  std::unordered_map<const MirBody *, std::vector<DeclarativeField>>
      declarativeFields;
};
} // namespace

std::unique_ptr<StagedMirProgram>
StagedMirProgram::lower(const HirProgram &source,
                        const FailureMetadata &metadata,
                        mir_detail::VerificationSession *reuse,
                        std::vector<MirLoweringError> &errors) {
  // This path performs every final borrow, cleanup and whole-program check.
  // The owned result itself witnesses the check, so no second snapshot is
  // needed.
  MirLowerer lowerer(reuse);
  if (reuse)
    lowerer.functionJobs = reuse->bodyJobs;
  auto result = lowerer.lowerForDiagnostics(source, metadata);
  if (!result.valid() || result.program.requiresNativeBorrowProof()) {
    errors = std::move(result.errors);
    if (result.program.requiresNativeBorrowProof())
      errors.push_back(
          {.message = "staging requires native borrow proof authority"});
    return nullptr;
  }
  return std::unique_ptr<StagedMirProgram>(
      new StagedMirProgram(std::move(result.program)));
}

std::unique_ptr<StagedMirProgram>
StagedMirProgram::lowerNative(const StagedMirInput &input) {
  const mir_detail::NativeBorrowVerification native;
  MirLowerer lowerer;
  lowerer.nativeVerification = &native;
  lowerer.recordScopeEnds = true;
  lowerer.stages = true;
  if (input.reuse)
    lowerer.functionJobs = input.reuse->bodyJobs;
  auto result = lowerer.lowerForDiagnostics(input.hir, input.metadata);
  if (!result.valid()) {
    input.errors = std::move(result.errors);
    return nullptr;
  }
  if (!input.regions->accepts(input.hir, result.program))
    return nullptr;
  return std::unique_ptr<StagedMirProgram>(
      new StagedMirProgram(std::move(result.program)));
}

// An ordinary constant's stored program is used without verifying it again,
// whether or not the compiler validates itself, so validation changes no
// receipt or effect a build records.
static bool trustsStoredConstant(const MirProgram &program) {
  return std::ranges::none_of(program.functionInstances(),
                              &MirFunctionInstance::proceduralFunction);
}
// Under GTI_COMPILER_VALIDATION a trusted program is verified too, with no
// reuse session, so the check records nothing. A stored record that does not
// verify is what validation exists to find: it stops the build.
static void checkTrustedStoredConstant(const MirProgram &program,
                                       const SemanticModel &model,
                                       const std::string &key) {
  if (!loweredProgramSealValidation())
    return;
  const auto result =
      mir_detail::verifyMirProgramWithVerifiedBodies(program, nullptr);
  if (result.valid())
    return;
  std::string record, names;
  for (const unsigned char byte : key) {
    constexpr std::string_view hex = "0123456789abcdef";
    record += hex[byte >> 4];
    record += hex[byte & 15];
  }
  for (const auto &function : program.functionInstances())
    if (const auto *info = model.findFunction(function.declaration))
      names += (names.empty() ? "" : ", ") + info->qualifiedName;
  std::fprintf(stderr,
               "internal compiler error: the stored constant program %s "
               "(%s) does not verify: %s\n",
               record.c_str(), names.c_str(),
               result.errors.front().message.c_str());
  std::abort();
}

std::unique_ptr<StagedMirProgram>
StagedMirProgram::prepare(const StagedMirInput &input, std::string *reference) {
  const auto &[hir, metadata, graph, model, errors, session, stored,
               canRetryPending, regions] = input;
  if (regions)
    return lowerNative(input);
  if (!stored || !session)
    return lower(hir, metadata, session, errors);
  auto &cache = *stored;
  auto &reuse = *session;
  const bool procedural = reference != nullptr;
  reuse.recording = {.macro = procedural};
  const auto record = [&](const StagedMirProgram &program, std::string key,
                          std::string bytes) {
    if (!reuse.effects)
      return;
    auto &row = reuse.recording;
    row.prepared = 1;
    row.verified = procedural || !trustsStoredConstant(program.program());
    if (!bytes.empty()) {
      row.key = std::move(key);
      row.bytes = std::move(bytes);
    }
    reuse.effects->keep(std::move(row));
    row = {};
  };
  const auto *store = cache.stagedMacroStore();
  if (!store) {
    auto result = lower(hir, metadata, &reuse, errors);
    if (result)
      record(*result, {}, {});
    return result;
  }
  mir_detail::StagedLocals locals;
  const auto key = [&] {
    const PhaseTimeScope phase("staged-program-input-key");
    auto key = mir_detail::stagedInputKey(hir, metadata, graph, model, locals);
    if (!procedural && !key.empty())
      key.insert(0, StagedMacroStore::constantKeyPrefix);
    return key;
  }();
  constexpr std::string_view pendingHint =
      "retry-incomplete-procedural-closure-v1";
  if (reference && !key.empty()) {
    mir_detail::MacroInvocation invocation{.key = key};
    *reference = mir_detail::StagedProgramCodec::reference(invocation);
    if (reuse.effects)
      reuse.effects->program = key;
  }
  if (!key.empty()) {
    if (const auto entry = store->read(key)) {
      if (*entry == pendingHint) {
        if (canRetryPending) {
          // The same incomplete HIR previously failed ordinary lowering. The
          // caller registers live body needs and retries in a new HIR closure.
          const PhaseTimeScope phase("staged-program-wait-on-current-helper");
          return nullptr;
        }
      } else {
        const PhaseTimeScope phase("staged-program-restore");
        auto *const effects = std::exchange(reuse.effects, nullptr);
        auto program = mir_detail::StagedProgramCodec::decode(
            *entry, hir, metadata, model, locals);
        const bool trusted = program && program->valid() && !procedural &&
                             trustsStoredConstant(*program);
        if (trusted)
          checkTrustedStoredConstant(*program, model, key);
        if (program && program->valid() &&
            (trusted || (verifyFailureMetadata(metadata).valid() &&
                         mir_detail::verifyMirProgramWithVerifiedBodies(
                             *program, nullptr, &reuse)
                             .valid()))) {
          if (procedural)
            cache.recordStagedMacroReplay();
          else
            cache.recordStagedConstantReplay();
          auto result = std::unique_ptr<StagedMirProgram>(
              new StagedMirProgram(std::move(*program)));
          result->restored_ = true;
          // The project store is trusted less than a macro proof. Put what a
          // fresh lowering proves into the proof, and only if it also gives
          // the stored program. The build itself goes on with that one.
          if (effects && reuse.proveAgain) {
            const PhaseTimeScope phase("staged-program-prove-again");
            reuse.effects = effects;
            reuse.effectsOnly = true;
            const auto start = std::chrono::steady_clock::now();
            std::vector<MirLoweringError> ignored;
            const auto fresh = lower(hir, metadata, &reuse, ignored);
            reuse.effectsOnly = false;
            const bool same =
                fresh && mir_detail::StagedProgramCodec::encode(
                             fresh->program(), model, locals) == *entry;
            if (same)
              record(*fresh, key, *entry);
            else
              effects->complete = false;
            if (std::getenv("GTI_TRACE_MACRO_UNITS"))
              std::fprintf(
                  stderr, "macro-prove-again same=%u us=%llu\n", unsigned(same),
                  static_cast<unsigned long long>(
                      std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count()));
          } else if (effects)
            effects->complete = false;
          return result;
        }
        reuse.effects = effects;
      }
    }
  }
  auto result = lower(hir, metadata, &reuse, errors);
  if (!result && canRetryPending && !key.empty())
    store->writeRetryHint(key, pendingHint);
  std::string bytes;
  if (result && !key.empty()) {
    const PhaseTimeScope phase("staged-program-encode");
    bytes = mir_detail::StagedProgramCodec::encode(result->program(), model,
                                                   locals);
    if (!bytes.empty())
      store->write(key, bytes);
  }
  if (result)
    record(*result, key, std::move(bytes));
  return result;
}

MirConstantEvaluation StagedMirProgram::evaluate(
    MirBodyAddress root, std::span<const ConstantValue> arguments,
    MirConstantLimits limits, const std::optional<ConstantValue> &receiver,
    std::size_t *headroom) const {
  Evaluation evaluation(*this, limits, headroom);
  auto result = evaluation.run(root, arguments, receiver);
  result.outsideStorage = evaluation.outsideStorage;
  return result;
}

MirConstantEvaluation
VerifiedMacroUnit::evaluateHelper(HirFunctionInstanceId id,
                                  std::span<const ConstantValue> arguments,
                                  MirConstantLimits limits) const {
  return Evaluation(*this, limits)
      .run({MirBodyKind::Function, id}, arguments, {});
}

MirProceduralEvaluation
VerifiedMacroUnit::evaluate(MirProceduralRequest &request, std::size_t steps,
                            std::size_t callDepth, bool &nativeLayout) const {
  // Supply trusted identities from the unit. Keep the caller's actual service
  // context so observations, cancellation and hygiene belong to this run.
  request.types = types;
  MirConstantLimits limits{.steps = steps, .callDepth = callDepth};
  limits.objectLayout =
      [this,
       &nativeLayout](const SemanticType &type) -> std::optional<ObjectLayout> {
    for (const auto &fact : layouts)
      if (fact.type == type) {
        nativeLayout |= fact.native;
        return fact.object;
      }
    throw std::logic_error("Missing verified macro layout dependency");
  };
  std::size_t headroom = callDepth;
  Evaluation evaluation(*this, limits, &request, &headroom);
  auto result = evaluation.runProcedural(root);
  if (result.expression)
    result.callHeadroom = headroom;
  if (std::getenv("GTI_TRACE_MACRO_UNITS"))
    std::fprintf(stderr, "macro-run %s steps=%zu\n", identity.c_str(),
                 result.execution.steps);
  return result;
}

MirConstantEvaluation evaluateMirConstantFunction(
    const MirProgram &program, HirFunctionInstanceId function,
    std::span<const ConstantValue> arguments, MirConstantLimits limits,
    const std::optional<ConstantValue> &receiver) {
  return Evaluation(program, limits)
      .run({MirBodyKind::Function, function}, arguments, receiver);
}

MirConstantEvaluation evaluateMirConstantConstructor(
    const MirProgram &program, HirConstructorInstanceId constructor,
    std::span<const ConstantValue> arguments, MirConstantLimits limits) {
  return Evaluation(program, limits)
      .run({MirBodyKind::Constructor, constructor}, arguments, {});
}

} // namespace lang
