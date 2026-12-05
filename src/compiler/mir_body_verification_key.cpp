#include "mir_body_verification_key.h"
#include "mir_carrier_flow.h"
#include "mir_verification_queries.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/BLAKE3.h>

#include <concepts>
#include <string>
#include <type_traits>

namespace lang::mir_detail {
namespace {
// A receipt names the exact structural inputs to verifyMirBodyImpl. Encode
// logical values (including inactive proof fields), never object padding,
// process addresses or presentation text. Structured bindings intentionally
// require each concrete record's complete member list.
class BodyKeyWriter {
public:
  BodyKeyWriter() = default;
  BodyKeyWriter(const MirBody &body, const MirProgram *program)
      : placeSnapshot(body.placeDomain.snapshot),
        semanticSnapshot(program ? program->semanticSnapshot() : 0) {}
  llvm::SmallVector<char, 2048> bytes;
  bool complete = true;
  bool relativeSourceLabels = false;

  template <typename... T> void fields(const T &...values) {
    (write(values), ...);
  }

  void write(bool value) { bytes.push_back(value ? 1 : 0); }
  template <std::integral T> void write(T value) {
    auto remaining = static_cast<std::make_unsigned_t<T>>(value);
    while (remaining >= 0x80U) {
      bytes.push_back(static_cast<char>((remaining & 0x7fU) | 0x80U));
      remaining >>= 7U;
    }
    bytes.push_back(static_cast<char>(remaining));
  }
  template <typename T>
    requires std::is_enum_v<T>
  void write(T value) {
    write(static_cast<std::underlying_type_t<T>>(value));
  }
  void write(const std::string &value) { write(std::string_view(value)); }
  void write(std::string_view value) {
    write(value.size());
    if (value.size() > maxBytes || bytes.size() > maxBytes - value.size()) {
      complete = false;
      return;
    }
    bytes.append(value.begin(), value.end());
  }
  template <typename K, typename V> void write(const std::map<K, V> &values) {
    write(values.size());
    for (const auto &[key, value] : values) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      fields(key, value);
    }
  }
  void write(std::monostate) {}
  void write(std::nullptr_t) {}
  void write(NullConstant) { static_assert(std::is_empty_v<NullConstant>); }
  template <typename... T> void write(const std::variant<T...> &value) {
    write(value.index());
    if (!value.valueless_by_exception())
      std::visit([&](const auto &item) { write(item); }, value);
  }
  template <typename T> void write(const std::vector<T> &values) {
    write(values.size());
    for (const auto &value : values) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      write(value);
    }
  }
  template <typename T> void write(const std::optional<T> &value) {
    write(value.has_value());
    if (value)
      write(*value);
  }
  template <typename T> void write(const MirOptionalPayload<T> &value) {
    write(value.has_value());
    if (value)
      write(*value);
  }
  template <typename T> void write(const std::unique_ptr<T> &value) {
    write(bool(value));
    if (value)
      write(*value);
  }
  template <typename T> void write(const std::shared_ptr<T> &value) {
    write(bool(value));
    if (value) {
      if (++depth <= 128 && bytes.size() <= maxBytes && complete)
        write(*value);
      else
        complete = false;
      --depth;
    }
  }
  void write(const TokenSourceName &value) { write(value.text()); }
  void write(const LambdaTypeContext &value) { write(value.arguments()); }
  void write(const UpdateArithmeticDomain &value) { write(value.type()); }

  void write(const FunctionControlContract &value) {
    fields(value.declaration(), value.intrinsic(), value.neverReturns(),
           value.tracksCaller());
    // The declaration seal belongs to the semantic program. Some local
    // caller-location checks also compare it with the body's place domain.
    const auto id = value.snapshot();
    if (!semanticSnapshot || id != semanticSnapshot)
      complete = false;
    write(id == placeSnapshot);
  }
  static constexpr std::size_t maxBytes = 4 * 1024 * 1024;

  std::string finish(char tag) const {
    if (!complete || bytes.size() > maxBytes)
      return {};
    auto digest = llvm::BLAKE3::hash(llvm::ArrayRef(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()));
    std::string key(1, tag);
    key.append(reinterpret_cast<const char *>(digest.data()), digest.size());
    return key;
  }

private:
  // Snapshot numbers are fresh per analysis. Within a verified body, their
  // meaning is equality with the current domain. Keep zero distinct and let
  // the normal verifier handle any reference to another snapshot.
  std::uint64_t placeSnapshot = 0;
  std::uint64_t semanticSnapshot = 0;
  void writeSnapshot(std::uint64_t id) {
    if (id && id != placeSnapshot)
      complete = false;
    write(id != 0);
  }
  void write(const PlaceDomain &domain) {
    const auto &[snapshotId, body, revision] = domain;
    writeSnapshot(snapshotId);
    fields(body, revision);
  }
  // HIR allocates values and statements from two separate program-wide
  // counters. Within a source function their labels identify producers,
  // consumers and expression roots by equality and order. Keep zero distinct
  // and encode the signed distance from the first nonzero label of each kind.
  // Binding, declaration, MIR and callee identities keep their exact values.
  enum class LabelSpace { Value, Statement };
  struct SourceLabel {
    LabelSpace space;
    std::size_t id;
  };
  struct SourceValues {
    const std::vector<HirValueId> &labels;
  };
  void write(SourceLabel label) {
    if (!relativeSourceLabels || label.id == 0) {
      write(label.id);
      return;
    }
    auto &anchor =
        label.space == LabelSpace::Value ? firstValue : firstStatement;
    if (!anchor)
      anchor = label.id;
    // Separate zero, positive and negative displacements without overflow.
    write(static_cast<unsigned>(label.id >= anchor ? 1 : 2));
    write(label.id >= anchor ? label.id - anchor : anchor - label.id);
  }
  void write(SourceValues values) {
    write(values.labels.size());
    for (auto id : values.labels) {
      if (!complete || bytes.size() > maxBytes) {
        complete = false;
        return;
      }
      write(SourceLabel{LabelSpace::Value, id});
    }
  }
  std::size_t firstValue = 0, firstStatement = 0;
  unsigned depth = 0;
#define MIR_RECEIPT_FIELDS(Type, ...)                                          \
  void write(const Type &record) {                                             \
    const auto &[__VA_ARGS__] = record;                                        \
    this->fields(__VA_ARGS__);                                                 \
  }

// Describe each record once. The first expansion decomposes every member,
// the second selects the identity space for just its HIR source fields.
#define MIR_PLAIN(name) name
#define MIR_SOURCE_VALUE(name)                                                 \
  SourceLabel { LabelSpace::Value, name }
#define MIR_SOURCE_STATEMENT(name)                                             \
  SourceLabel { LabelSpace::Statement, name }
#define MIR_SOURCE_VALUES(name)                                                \
  SourceValues { name }
#define MIR_LABELED_RECORD(Type, MEMBERS)                                      \
  void write(const Type &record) {                                             \
    const auto &[MEMBERS(MIR_PLAIN, MIR_PLAIN, MIR_PLAIN)] = record;           \
    this->fields(                                                              \
        MEMBERS(MIR_SOURCE_VALUE, MIR_SOURCE_STATEMENT, MIR_SOURCE_VALUES));   \
  }

  MIR_RECEIPT_FIELDS(SourceDebugRecord<MirSourceDebugTables>, collection,
                     tables)
  MIR_RECEIPT_FIELDS(MirCarrierRoot, kind, identity, packElement)
  MIR_RECEIPT_FIELDS(MirCarrierFlow, entryRoots, reads, unavailableReads,
                     receiverReads, unavailableReceiverReads,
                     resultSourceContents, unavailableResultSourceContents,
                     stores, storeInputs, storeTargets, storeInputsByTarget,
                     retainingInputs, returned, copiedCallResults,
                     unavailableCopiedCallResults, exits, unavailableExits,
                     complete, effectsComplete, incompleteEffectInstructions)
  MIR_RECEIPT_FIELDS(BinaryFloat, bits, format)
  MIR_RECEIPT_FIELDS(BorrowAlternativePath, conditions)
  MIR_RECEIPT_FIELDS(BorrowDependencyCondition, subobject, enumeration, variant)
  MIR_RECEIPT_FIELDS(BorrowOriginPlace, root, projections)
  MIR_RECEIPT_FIELDS(BorrowedFieldOrigin, resultFields, origin, parameter,
                     globalRoot, sourceFields, access, resultConditions,
                     sourceConditions)
  MIR_RECEIPT_FIELDS(CallableArgumentBoundary, parameterIndex, boundary)
  MIR_RECEIPT_FIELDS(CallerLocationOrigin, sourceUnit, start, end, line)
  MIR_RECEIPT_FIELDS(CharacterLiteral, value)
  MIR_RECEIPT_FIELDS(CheckedIntegerDomain, width, signedValue)
  MIR_RECEIPT_FIELDS(CompileTimeValue, kind, value, parameterId, expression)
  MIR_RECEIPT_FIELDS(ConstantAggregate, kind, identity, exactType, elements,
                     fields, variant, packedBytes, staticAddress)
  MIR_RECEIPT_FIELDS(ConstantAggregateField, symbol, value)
  MIR_RECEIPT_FIELDS(ConstantAggregateValue, value)
  MIR_RECEIPT_FIELDS(ConstantEnum, enumId, value)
  MIR_RECEIPT_FIELDS(ConstantInteger, negative, magnitude, domain)
  MIR_RECEIPT_FIELDS(ConstantStorageAddress, symbol, path, arrayOffset)
  MIR_RECEIPT_FIELDS(ConstantStorageProjection, field, index)
  MIR_RECEIPT_FIELDS(DefinedFailureOperation, localOrigins, propagation)
  MIR_RECEIPT_FIELDS(DefinedFailureOrigin, outcomes, sourceUnit, start, end,
                     line)
  MIR_RECEIPT_FIELDS(DefinedFailureOutcome, code, detail)
  MIR_RECEIPT_FIELDS(EnumConstant, negative, magnitude)
  MIR_RECEIPT_FIELDS(ExpressionInfo, type, category, access, traits,
                     updateArithmeticType)
  MIR_RECEIPT_FIELDS(GenericValueExpression, kind, token, value, parameterId,
                     left, right)
  MIR_RECEIPT_FIELDS(HirSourceLocal, id, scope, binding, symbol, type, name,
                     declaration, parameter, receiver)
  MIR_RECEIPT_FIELDS(LambdaEnclosingArguments, classTypes, functionTypes,
                     classValues, functionValues)
  MIR_RECEIPT_FIELDS(MirBlock, id, programInitializationStep, failureParameter,
                     activeFailure, parameters, instructions, terminator,
                     reachable)
#define MIR_BLOCK_PARAMETER_MEMBERS(valueId, statementId, valueIds)            \
  value, type, valueId(sourceValue), statementId(sourceStatement)
  MIR_LABELED_RECORD(MirBlockParameter, MIR_BLOCK_PARAMETER_MEMBERS)
#undef MIR_BLOCK_PARAMETER_MEMBERS
  MIR_RECEIPT_FIELDS(MirBody, kind, hasCallerLocation,
                     compilerTrustedSynchronization, placeDomain, entry,
                     returnType, blocks, places, loans, fullExpressions,
                     cleanupBoundaries, dropObligations, failureRecords,
                     programConstantSubstitutions, rangeIterations, values,
                     valueUses, sourceDebug)
  MIR_RECEIPT_FIELDS(MirBodyAddress, kind, owner)
  MIR_RECEIPT_FIELDS(MirBorrowDependencySet, dependencies, possibleAlternatives)
  MIR_RECEIPT_FIELDS(MirCleanupBoundary, id, hostedStartupOperation, kind,
                     obligations)
  MIR_RECEIPT_FIELDS(MirDebugPoint, block, instruction, after, blockEntry)
#define MIR_DROP_OBLIGATION_MEMBERS(valueId, statementId, valueIds)            \
  id, hostedStartupOperation, hirObligation, constructionOrder, kind, place,   \
      binding, valueId(value), generatedValue, hirFullExpression,              \
      fullExpression, dropType, initiallyActive
  MIR_LABELED_RECORD(MirDropObligation, MIR_DROP_OBLIGATION_MEMBERS)
#undef MIR_DROP_OBLIGATION_MEMBERS
  MIR_RECEIPT_FIELDS(MirDropType, type, classInstance, lambdaInstance,
                     destructor, fixedArray, uniquePointeeClass,
                     polymorphicCleanup, uniqueOwnerField, uniqueOwnerBase,
                     captureIndex, payloadVariant, payloadField,
                     recursiveCleanup, aggregate, requiresActiveCleanup)
  MIR_RECEIPT_FIELDS(MirFailureRecord, id, kind, hostedStartupOperation,
                     producerBlock, producerInstruction, parameterBlock)
  MIR_RECEIPT_FIELDS(MirFixedArrayDropSchedule, extents, leafType,
                     leafClassInstance)
#define MIR_FULL_EXPRESSION_MEMBERS(valueId, statementId, valueIds)            \
  id, hirExpression, statementId(statement), constructorInitializer,           \
      valueIds(roots)
  MIR_LABELED_RECORD(MirFullExpression, MIR_FULL_EXPRESSION_MEMBERS)
#undef MIR_FULL_EXPRESSION_MEMBERS
#define MIR_INSTRUCTION_MEMBERS(valueId, statementId, valueIds)                \
  id, kind, tombstone, hostedStartupOperation, threadLocalStorage,             \
      valueId(hirValue), statementId(hirStatement), valueId(callSite),         \
      constructorInitializer, callInputRole, callInputIndex, callInputKind,    \
      retainedOwnerPlace, defaultArgument, preparedParameterDrop,              \
      successResultDrop, successResultDestination, unsafeOperation,            \
      rawMemoryAccess, result, destination, receiver, operands,                \
      parameterTypes, closureCaptureTypes, closureCaptureModes, loan,          \
      borrowOrigin, borrowArgument, borrowAccess, borrowArguments,             \
      borrowFields, dependentTextPublication, provisionalTextRelays,           \
      borrowPlace, restoresReferenceResult, restoredBorrowFields, operation,   \
      literal, literalProvenance, programConstantSubstitution, enumOwner,      \
      enumValue, enumVariant, payloadIndex, payloadExtractionKind, intrinsic,  \
      intrinsicCallContract, objectLayoutType, neverReturns,                   \
      noNormalBorrowResult, tracksCaller, callerLocation, callerLocationSite,  \
      forwardsCallerLocation, sourceLocation, synchronization, definedFailure, \
      elementCleanup, replacementCleanup, replacementPair, localFailureSites,  \
      safetyDischarges, dispatch, dispatchOwner, functionTarget,               \
      functionPointerFunctionTarget, functionPointerLambdaTarget,              \
      nativeCalleeType, nativeCallbackAdapter, threadTaskAdapter,              \
      scopedThreadTasks, constructorTarget, objectAllocation, bodyTarget,      \
      constructorKind, lambdaTarget, callableArguments, callableBoundary,      \
      callableInvocation, info, ownership, lifecycle, fullExpressionEnd,       \
      earlyExitFullExpressionEnd, cleanupBoundaryEnd
  MIR_LABELED_RECORD(MirInstruction, MIR_INSTRUCTION_MEMBERS)
#undef MIR_INSTRUCTION_MEMBERS
  MIR_RECEIPT_FIELDS(MirLifecycleEvent, kind, source, target, conditional,
                     failureCleanup)
  MIR_RECEIPT_FIELDS(MirLiteralProvenance, kind, sourceValue, sourceOperation,
                     sourceValues)
#define MIR_LOAN_MEMBERS(valueId, statementId, valueIds)                       \
  id, parent, storedDependency, kind, source, additionalDependencies,          \
      referenceSelection, access, valueId(producedBy), carriers, storedField,  \
      designatedFields, conditions, lifecycleBound, twoPhase, entry, escapes
  MIR_LABELED_RECORD(MirLoan, MIR_LOAN_MEMBERS)
#undef MIR_LOAN_MEMBERS
  MIR_RECEIPT_FIELDS(MirLoanDependency, source, parent, designatedFields,
                     access, conditions)
  MIR_RECEIPT_FIELDS(MirOperand, kind, value, place, loan, literal, type)
#define MIR_PLACE_MEMBERS(valueId, statementId, valueIds)                      \
  id, hostedStartupOperation, root, binding, symbol, capture, temporary,       \
      value, loan, projections, type, access, traits, valueId(sourceValue),    \
      key, foreignStorage, initiallyAvailable
  MIR_LABELED_RECORD(MirPlace, MIR_PLACE_MEMBERS)
#undef MIR_PLACE_MEMBERS
  MIR_RECEIPT_FIELDS(MirPlaceProjection, kind, field, index, constantIndex,
                     selection)
#define MIR_PROGRAM_CONSTANT_SUBSTITUTION_MEMBERS(valueId, statementId,        \
                                                  valueIds)                    \
  valueId(hirValue), constant
  MIR_LABELED_RECORD(MirProgramConstantSubstitution,
                     MIR_PROGRAM_CONSTANT_SUBSTITUTION_MEMBERS)
#undef MIR_PROGRAM_CONSTANT_SUBSTITUTION_MEMBERS
#define MIR_RANGE_ENDPOINT_PARKING_MEMBERS(valueId, statementId, valueIds)     \
  cursor, valueId(endValue), beginCall, endCall, endReceiver, park, restore,   \
      failureRestores
  MIR_LABELED_RECORD(MirRangeEndpointParking,
                     MIR_RANGE_ENDPOINT_PARKING_MEMBERS)
#undef MIR_RANGE_ENDPOINT_PARKING_MEMBERS
#define MIR_RANGE_ITERATION_MEMBERS(valueId, statementId, valueIds)            \
  id, statementId(hirStatement), statementId(coreLoop), strategy, rangeType,   \
      iteratorType, sentinelType, elementType, elementAccess, owner,           \
      rangeCarrier, iterator, sentinel, element, elementOwner,                 \
      statementId(elementOwnerStatement), rangeLoan, elementLoan,              \
      elementOwnerLoan, elementAccessValue, valueId(elementAccessSource),      \
      dereferenceFunction, elementOwnerDrop, elementSourceDrop, ownerDrop,     \
      conditionEntryBlock, conditionBlock, bodyBlock, incrementBlock,          \
      cleanupBlock, exitBlock, arrayLength, ownsRangeTemporary,                \
      materializesElementValue, elementBorrowsCursorRegions, endpointParking
  MIR_LABELED_RECORD(MirRangeIteration, MIR_RANGE_ITERATION_MEMBERS)
#undef MIR_RANGE_ITERATION_MEMBERS
  MIR_RECEIPT_FIELDS(MirReferenceSelection, value, carrier, transferredFrom,
                     fields, conditions, reference)
  MIR_RECEIPT_FIELDS(MirSafetyDischarge, family, origin, outcome)
  MIR_RECEIPT_FIELDS(MirScopedThreadTask, adapter, dependency)
  MIR_RECEIPT_FIELDS(MirSourceDebugTables, domain, scopes, locals, statements,
                     values, localEnds, valueEvents)
  MIR_RECEIPT_FIELDS(MirSourceLocal, declaration, place, policy)
  MIR_RECEIPT_FIELDS(MirSourceLocalEnd, local, point)
  MIR_RECEIPT_FIELDS(MirSourceValueEvent, local, point, value)
  MIR_RECEIPT_FIELDS(MirSwitchTarget, value, target, arguments)
#define MIR_TERMINATOR_MEMBERS(valueId, statementId, valueIds)                 \
  kind, hostedStartupOperation, valueId(hirValue), statementId(hirStatement),  \
      value, returnLoan, invokeInstruction, failureRecord, target, elseTarget, \
      targetArguments, elseArguments, switchTargets, successLifecycle,         \
      provenance
  MIR_LABELED_RECORD(MirTerminator, MIR_TERMINATOR_MEMBERS)
#undef MIR_TERMINATOR_MEMBERS
  MIR_RECEIPT_FIELDS(MirTerminatorProvenance, kind, foldSourceValue)
#define MIR_VALUE_MEMBERS(valueId, statementId, valueIds)                      \
  id, hostedStartupOperation, valueId(sourceValue), info, definitionBlock,     \
      definition, borrowDependencies
  MIR_LABELED_RECORD(MirValue, MIR_VALUE_MEMBERS)
#undef MIR_VALUE_MEMBERS
  MIR_RECEIPT_FIELDS(MirValueUse, value, kind, block, instruction, place,
                     edgeTarget, edgeIndex, operandIndex)
  MIR_RECEIPT_FIELDS(OwnershipEvent, kind, place, before, after, reachable)
  MIR_RECEIPT_FIELDS(OwnershipStateSet, bits)
  MIR_RECEIPT_FIELDS(PlaceKey, domain, root, receiver, projections)
  MIR_RECEIPT_FIELDS(PlaceProjection, kind, field, index, selection)
  MIR_RECEIPT_FIELDS(RestoredBorrowField, fields, referenceType)
  MIR_RECEIPT_FIELDS(SemanticType, kind, nativeCScalar, arguments,
                     valueArguments, classId, enumId, genericParameterId,
                     functionId, lambdaId, lambdaParameterCount,
                     lambdaCaptureCount, lambdaContext, arrayLength,
                     arrayLengthParameterId, referenceAccess, pointerAccess,
                     signatureReceiver, concretePack, projectionConcept,
                     projectionMember)
  MIR_RECEIPT_FIELDS(SemanticTypeTraits, ownership, drop, copyable, movable,
                     copyAssignable, moveAssignable, containsBorrowedState,
                     transferCapable, shareCapable, relocation)
  MIR_RECEIPT_FIELDS(SourceDebugAnchor, id, scope, source)
  MIR_RECEIPT_FIELDS(SourceDebugScope, id, parent, sourceUnit, source,
                     expansion)
  MIR_RECEIPT_FIELDS(SourceLocationLiteral, file, function, line, column)
  MIR_RECEIPT_FIELDS(SourceSpan, source, start, end, line)
  MIR_RECEIPT_FIELDS(SwitchCaseValue, kind, type, value, enumOwner)
  MIR_RECEIPT_FIELDS(SynchronizationOperation, kind, order, failureOrder)
  MIR_RECEIPT_FIELDS(Token, kind, numericSuffix, sourceLength, lexeme, literal,
                     position, line, source, completion, generated, expansion,
                     leadingDocumentationMarkdown, configurationFlagDefined,
                     configurationFlagReference)
#undef MIR_LABELED_RECORD
#undef MIR_SOURCE_VALUES
#undef MIR_SOURCE_STATEMENT
#undef MIR_SOURCE_VALUE
#undef MIR_PLAIN
#undef MIR_RECEIPT_FIELDS
};
} // namespace

bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program) {
  if (!program || !producer.functionTarget || producer.loan ||
      producer.dispatch != CallDispatch::Static ||
      producer.borrowAccess != AccessMode::ReadOnly)
    return false;
  const auto *target = program->findFunctionInstance(*producer.functionTarget);
  return target && producer.info.type == target->returnType &&
         copiedReferenceParameter(*target).has_value();
}

std::string functionBodyVerificationKey(const MirBody &body,
                                        const MirProgram *program) {
  BodyKeyWriter writer(body, program);
  // These optional tables use additional source anchors. Keep their raw
  // identities until their consuming verifiers support the same translation.
  writer.relativeSourceLabels = !body.sourceDebug.tables &&
                                body.rangeIterations.empty() &&
                                body.programConstantSubstitutions.empty();
  writer.fields(structureReceiptTag, writer.relativeSourceLabels, body);
  if (!writer.complete || writer.bytes.size() > writer.maxBytes)
    return {};
  // This is the only callee-body fact the structural pass queries.
  for (const auto &block : body.blocks)
    for (const auto &inst : block.instructions)
      if (inst.kind == MirInstructionKind::Call && inst.functionTarget &&
          inst.borrowOrigin != BorrowOriginKind::None)
        writer.write(copiedReferenceCallResult(inst, program));
  return writer.finish(structureReceiptTag);
}

std::string functionLoanVerificationKey(std::string_view structuralKey,
                                        const MirCarrierFlow &carried) {
  BodyKeyWriter writer;
  writer.fields(loanReceiptTag, structuralKey, carried);
  return writer.finish(loanReceiptTag);
}
} // namespace lang::mir_detail
