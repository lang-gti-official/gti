// Complete logical field lists used by MIR receipts and staged program
// archives.
MIR_RECEIPT_FIELDS(SourceDebugRecord<MirSourceDebugTables>, collection, tables)
#define MIR_CARRIER_ROOT_MEMBERS(idOf)                                         \
  kind, idOf(Carrier, identity), packElement
MIR_LABELED_RECORD(MirCarrierRoot, MIR_CARRIER_ROOT_MEMBERS)
#undef MIR_CARRIER_ROOT_MEMBERS
MIR_RECEIPT_FIELDS(MirCarrierFlow::UnresolvedInput, held, access, storage,
                   reference)
MIR_RECEIPT_FIELDS(MirCarrierFlow, entryRoots, reads, unavailableReads,
                   unknownReadsAfterEnd, requiresClassInventory,
                   receiverReads, unavailableReceiverReads, referencePaths,
                   resultSourceContents, unavailableResultSourceContents, resultOwnContents,
                   stores, storeInputs, storeTargets, storeInputsByTarget,
                   hiddenStores, unknownResults, retainingInputs, mappedVirtualStores, returned, copiedCallResults,
                   unavailableCopiedCallResults, exits, unavailableExits,
                   complete, effectsComplete, incompleteEffectInstructions,
                   unresolvedInputs)
MIR_RECEIPT_FIELDS(BinaryFloat, bits, format)
MIR_RECEIPT_FIELDS(BorrowAlternativePath, conditions)
#define BORROW_DEPENDENCY_CONDITION_MEMBERS(idOf)                              \
  idOf(Symbol, subobject), enumeration, variant
MIR_LABELED_RECORD(BorrowDependencyCondition,
                   BORROW_DEPENDENCY_CONDITION_MEMBERS)
#undef BORROW_DEPENDENCY_CONDITION_MEMBERS
#define BORROW_ORIGIN_PLACE_MEMBERS(idOf) idOf(Symbol, root), projections
MIR_LABELED_RECORD(BorrowOriginPlace, BORROW_ORIGIN_PLACE_MEMBERS)
#undef BORROW_ORIGIN_PLACE_MEMBERS
#define BORROWED_FIELD_ORIGIN_MEMBERS(idOf)                                    \
  idOf(Symbol, resultFields), origin, parameter, idOf(Symbol, globalRoot),     \
      idOf(Symbol, sourceFields), access, resultConditions, sourceConditions
MIR_LABELED_RECORD(BorrowedFieldOrigin, BORROWED_FIELD_ORIGIN_MEMBERS)
#undef BORROWED_FIELD_ORIGIN_MEMBERS
MIR_RECEIPT_FIELDS(CallableArgumentBoundary, parameterIndex, boundary)
#define CALLER_LOCATION_ORIGIN_MEMBERS(idOf)                                   \
  idOf(Source, sourceUnit), start, end, line
MIR_LABELED_RECORD(CallerLocationOrigin, CALLER_LOCATION_ORIGIN_MEMBERS)
#undef CALLER_LOCATION_ORIGIN_MEMBERS
MIR_RECEIPT_FIELDS(CharacterLiteral, value)
MIR_RECEIPT_FIELDS(CheckedIntegerDomain, width, signedValue)
#define COMPILE_TIME_VALUE_MEMBERS(idOf) \
  kind, value, idOf(HostParameter, parameterId), expression
MIR_LABELED_RECORD(CompileTimeValue, COMPILE_TIME_VALUE_MEMBERS)
#undef COMPILE_TIME_VALUE_MEMBERS
#define CONSTANT_AGGREGATE_MEMBERS(idOf)                                       \
  kind, idOf(AggregateIdentity, identity), exactType, elements, fields,        \
      variant, packedBytes, staticAddress
MIR_LABELED_RECORD(ConstantAggregate, CONSTANT_AGGREGATE_MEMBERS)
#undef CONSTANT_AGGREGATE_MEMBERS
#define CONSTANT_AGGREGATE_FIELD_MEMBERS(idOf) idOf(Symbol, symbol), value
MIR_LABELED_RECORD(ConstantAggregateField, CONSTANT_AGGREGATE_FIELD_MEMBERS)
#undef CONSTANT_AGGREGATE_FIELD_MEMBERS
MIR_RECEIPT_FIELDS(ConstantAggregateValue, value)
#define CONSTANT_ENUM_MEMBERS(idOf) idOf(Enum, enumId), value
MIR_LABELED_RECORD(ConstantEnum, CONSTANT_ENUM_MEMBERS)
#undef CONSTANT_ENUM_MEMBERS
MIR_RECEIPT_FIELDS(ConstantInteger, negative, magnitude, domain)
#define CONSTANT_STORAGE_ADDRESS_MEMBERS(idOf)                                 \
  idOf(Symbol, symbol), path, arrayOffset
MIR_LABELED_RECORD(ConstantStorageAddress, CONSTANT_STORAGE_ADDRESS_MEMBERS)
#undef CONSTANT_STORAGE_ADDRESS_MEMBERS
#define CONSTANT_STORAGE_PROJECTION_MEMBERS(idOf) idOf(Symbol, field), index
MIR_LABELED_RECORD(ConstantStorageProjection,
                   CONSTANT_STORAGE_PROJECTION_MEMBERS)
#undef CONSTANT_STORAGE_PROJECTION_MEMBERS
MIR_RECEIPT_FIELDS(DefinedFailureOperation, localOrigins, propagation)
#define DEFINED_FAILURE_ORIGIN_MEMBERS(idOf)                                   \
  outcomes, idOf(Source, sourceUnit), start, end, line
MIR_LABELED_RECORD(DefinedFailureOrigin, DEFINED_FAILURE_ORIGIN_MEMBERS)
#undef DEFINED_FAILURE_ORIGIN_MEMBERS
MIR_RECEIPT_FIELDS(DefinedFailureOutcome, code, detail)
MIR_RECEIPT_FIELDS(EnumConstant, negative, magnitude)
MIR_RECEIPT_FIELDS(ExpressionInfo, type, category, access, traits,
                   updateArithmeticType)
#define GENERIC_VALUE_EXPRESSION_MEMBERS(idOf) \
  kind, token, value, idOf(HostParameter, parameterId), left, right
MIR_LABELED_RECORD(GenericValueExpression, GENERIC_VALUE_EXPRESSION_MEMBERS)
#undef GENERIC_VALUE_EXPRESSION_MEMBERS
#define HIR_SOURCE_LOCAL_MEMBERS(idOf) \
  id, scope, binding, idOf(Symbol, symbol), type, name, declaration, \
      parameter, receiver
MIR_LABELED_RECORD(HirSourceLocal, HIR_SOURCE_LOCAL_MEMBERS)
#undef HIR_SOURCE_LOCAL_MEMBERS
MIR_RECEIPT_FIELDS(LambdaEnclosingArguments, classTypes, functionTypes,
                   classValues, functionValues)
MIR_RECEIPT_FIELDS(MirAsyncCall, block, instruction, callee, placement, slot)
MIR_RECEIPT_FIELDS(MirAsyncFrame, slots, states, dispatchBlock, initialBlock,
                   calls)
MIR_RECEIPT_FIELDS(MirAsyncFunction, resultType, ramp, frame, completionTarget)
MIR_RECEIPT_FIELDS(MirAsyncRamp, parameterSlots)
MIR_RECEIPT_FIELDS(MirAsyncSlot, kind, binding, place, loan, value, callee,
                   instruction, type, storage)
#define MIR_ASYNC_STATE_MEMBERS(idOf)                                          \
  index, idOf(Value, await), suspendBlock, resumeBlock
MIR_LABELED_RECORD(MirAsyncState, MIR_ASYNC_STATE_MEMBERS)
#undef MIR_ASYNC_STATE_MEMBERS
#define MIR_AWAIT_LOCATION_MEMBERS(idOf)                                       \
  idOf(Value, await), idOf(HostSource, sourceUnit), line
MIR_LABELED_RECORD(MirAwaitLocation, MIR_AWAIT_LOCATION_MEMBERS)
#undef MIR_AWAIT_LOCATION_MEMBERS
MIR_RECEIPT_FIELDS(MirBlock, id, programInitializationStep, failureParameter,
                   activeFailure, parameters, instructions, terminator,
                   reachable)
#define MIR_BLOCK_PARAMETER_MEMBERS(idOf)                                      \
  value, type, idOf(Value, sourceValue), idOf(Statement, sourceStatement)
MIR_LABELED_RECORD(MirBlockParameter, MIR_BLOCK_PARAMETER_MEMBERS)
#undef MIR_BLOCK_PARAMETER_MEMBERS
MIR_RECEIPT_FIELDS(MirBody, kind, hasCallerLocation,
                   compilerTrustedSynchronization, async, asyncResume,
                   awaitLocations, placeDomain, entry,
                   returnType, blocks, places, loans, fullExpressions,
                   cleanupBoundaries, dropObligations, failureRecords,
                   programConstantSubstitutions, rangeIterations, referentStores,
                   values, valueUses, sourceDebug, scopeEnds)
#define MIR_BODY_ADDRESS_MEMBERS(idOf) kind, idOf(BodyOwner, owner)
MIR_LABELED_RECORD(MirBodyAddress, MIR_BODY_ADDRESS_MEMBERS)
#undef MIR_BODY_ADDRESS_MEMBERS
MIR_RECEIPT_FIELDS(MirBorrowDependencySet, dependencies, possibleAlternatives)
MIR_RECEIPT_FIELDS(MirCleanupBoundary, id, hostedStartupOperation, kind,
                   obligations)
MIR_RECEIPT_FIELDS(MirDebugPoint, block, instruction, after, blockEntry)
#define MIR_DROP_OBLIGATION_MEMBERS(idOf)                                      \
  id, hostedStartupOperation, hirObligation, constructionOrder, kind, place,   \
      idOf(Binding, binding), idOf(Value, value), generatedValue,              \
      hirFullExpression, fullExpression, dropType, initiallyActive
MIR_LABELED_RECORD(MirDropObligation, MIR_DROP_OBLIGATION_MEMBERS)
#undef MIR_DROP_OBLIGATION_MEMBERS
#define MIR_DROP_TYPE_MEMBERS(idOf)                                            \
  type, idOf(ClassInstance, classInstance), lambdaInstance,                    \
      idOf(Destructor, destructor), fixedArray,                                \
      idOf(ClassInstance, uniquePointeeClass), polymorphicCleanup,             \
      idOf(Symbol, uniqueOwnerField), idOf(ClassInstance, uniqueOwnerBase),    \
      captureIndex, payloadVariant, payloadField, recursiveCleanup, aggregate, \
      requiresActiveCleanup
MIR_LABELED_RECORD(MirDropType, MIR_DROP_TYPE_MEMBERS)
#undef MIR_DROP_TYPE_MEMBERS
MIR_RECEIPT_FIELDS(MirFailureRecord, id, kind, hostedStartupOperation,
                   producerBlock, producerInstruction, parameterBlock)
#define MIR_FIXED_ARRAY_DROP_SCHEDULE_MEMBERS(idOf)                            \
  extents, leafType, idOf(ClassInstance, leafClassInstance)
MIR_LABELED_RECORD(MirFixedArrayDropSchedule,
                   MIR_FIXED_ARRAY_DROP_SCHEDULE_MEMBERS)
#undef MIR_FIXED_ARRAY_DROP_SCHEDULE_MEMBERS
#define MIR_FULL_EXPRESSION_MEMBERS(idOf)                                      \
  id, hirExpression, idOf(Statement, statement), constructorInitializer,       \
      idOf(Values, roots)
MIR_LABELED_RECORD(MirFullExpression, MIR_FULL_EXPRESSION_MEMBERS)
#undef MIR_FULL_EXPRESSION_MEMBERS
#define MIR_INSTRUCTION_MEMBERS(idOf)                                          \
  id, kind, tombstone, hostedStartupOperation,                                 \
      idOf(Symbol, threadLocalStorage), idOf(Value, hirValue),                 \
      idOf(Statement, hirStatement), idOf(Value, callSite),                    \
      constructorInitializer, callInputRole, callInputIndex, callInputKind,    \
      designatedOrdinal, retainedOwnerPlace, defaultArgument,                 \
      preparedParameterDrop,                                                  \
      successResultDrop, successResultDestination, unsafeOperation,            \
      vouchedForeignCall,                                                      \
      rawMemoryAccess, result, destination, receiver, operands,                \
      parameterTypes, closureCaptureTypes, closureCaptureModes, loan,          \
      borrowOrigin, borrowArgument, borrowAccess, borrowArguments,             \
      borrowFields, dependentTextPublication, provisionalTextRelays,           \
      borrowPlace, restoresReferenceResult, restoredBorrowFields, operation,   \
      literal, literalProvenance, programConstantSubstitution,                 \
      idOf(Enum, enumOwner), enumValue, enumVariant, payloadIndex,             \
      payloadExtractionKind, intrinsic, intrinsicCallContract,                 \
      objectLayoutType, neverReturns, noNormalBorrowResult, tracksCaller,      \
      callerLocation, idOf(Site, callerLocationSite), forwardsCallerLocation,  \
      sourceLocation, synchronization, definedFailure, elementCleanup,         \
      replacementCleanup, replacementPair, idOf(Site, localFailureSites),      \
      safetyDischarges, dispatch, dispatchOwner,                               \
      idOf(FunctionInstance, functionTarget),                                  \
      idOf(FunctionInstance, functionPointerFunctionTarget),                   \
      functionPointerLambdaTarget, nativeCalleeType, nativeCallbackAdapter,    \
      threadTaskAdapter, scopedThreadTasks,                                    \
      idOf(Constructor, constructorTarget), objectAllocation, bodyTarget,      \
      constructorKind, lambdaTarget, callableArguments, callableBoundary,      \
      callableInvocation, info, ownership, lifecycle, fullExpressionEnd,       \
      earlyExitFullExpressionEnd, cleanupBoundaryEnd
MIR_LABELED_RECORD(MirInstruction, MIR_INSTRUCTION_MEMBERS)
#undef MIR_INSTRUCTION_MEMBERS
MIR_RECEIPT_FIELDS(MirLifecycleEvent, kind, source, target, conditional,
                   failureCleanup)
MIR_RECEIPT_FIELDS(MirLiteralProvenance, kind, sourceValue, sourceOperation,
                   sourceValues)
#define MIR_LOAN_MEMBERS(idOf)                                                 \
  id, parent, storedDependency, kind, source, additionalDependencies,          \
      referenceSelection, access, idOf(Value, producedBy),                     \
      idOf(Binding, carriers), idOf(Symbol, storedField),                      \
      idOf(Symbol, designatedFields), conditions, lifecycleBound, twoPhase,    \
      exclusiveSource, entry, escapes
MIR_LABELED_RECORD(MirLoan, MIR_LOAN_MEMBERS)
#undef MIR_LOAN_MEMBERS
#define MIR_LOAN_DEPENDENCY_MEMBERS(idOf)                                      \
  source, parent, idOf(Symbol, designatedFields), access, conditions
MIR_LABELED_RECORD(MirLoanDependency, MIR_LOAN_DEPENDENCY_MEMBERS)
#undef MIR_LOAN_DEPENDENCY_MEMBERS
MIR_RECEIPT_FIELDS(MirOperand, kind, value, place, loan, literal, type)
#define MIR_PLACE_MEMBERS(idOf)                                                \
  id, hostedStartupOperation, root, idOf(Binding, binding),                    \
      idOf(Symbol, symbol), capture, temporary, value, loan, projections,      \
      type, access, traits, idOf(Value, sourceValue), key, foreignStorage,     \
      initiallyAvailable, frameSlot
MIR_LABELED_RECORD(MirPlace, MIR_PLACE_MEMBERS)
#undef MIR_PLACE_MEMBERS
#define MIR_PLACE_PROJECTION_MEMBERS(idOf)                                     \
  kind, idOf(Symbol, field), index, constantIndex,                             \
      idOf(ProjectionSelection, selection)
MIR_LABELED_RECORD(MirPlaceProjection, MIR_PLACE_PROJECTION_MEMBERS)
#undef MIR_PLACE_PROJECTION_MEMBERS
#define MIR_PROGRAM_CONSTANT_SUBSTITUTION_MEMBERS(idOf)                        \
  idOf(Value, hirValue), constant
MIR_LABELED_RECORD(MirProgramConstantSubstitution,
                   MIR_PROGRAM_CONSTANT_SUBSTITUTION_MEMBERS)
#undef MIR_PROGRAM_CONSTANT_SUBSTITUTION_MEMBERS
#define MIR_RANGE_ENDPOINT_PARKING_MEMBERS(idOf)                               \
  cursor, idOf(Value, endValue), beginCall, endCall, endReceiver, park,        \
      restore, failureRestores
MIR_LABELED_RECORD(MirRangeEndpointParking, MIR_RANGE_ENDPOINT_PARKING_MEMBERS)
#undef MIR_RANGE_ENDPOINT_PARKING_MEMBERS
#define MIR_RANGE_ITERATION_MEMBERS(idOf)                                      \
  id, idOf(Statement, hirStatement), idOf(Statement, coreLoop), strategy,      \
      rangeType, iteratorType, sentinelType, elementType, elementAccess,       \
      owner, rangeCarrier, iterator, sentinel, element, elementOwner,          \
      idOf(Statement, elementOwnerStatement), rangeLoan, elementLoan,          \
      elementOwnerLoan, elementAccessValue, idOf(Value, elementAccessSource),  \
      idOf(Function, dereferenceFunction), elementOwnerDrop,                   \
      elementSourceDrop, ownerDrop, conditionEntryBlock, conditionBlock,       \
      bodyBlock, incrementBlock, cleanupBlock, exitBlock, arrayLength,         \
      ownsRangeTemporary, materializesElementValue,                            \
      elementBorrowsCursorRegions, disjointElements, endpointParking
MIR_LABELED_RECORD(MirRangeIteration, MIR_RANGE_ITERATION_MEMBERS)
#undef MIR_RANGE_ITERATION_MEMBERS
#define MIR_REFERENCE_SELECTION_MEMBERS(idOf)                                  \
  value, carrier, transferredFrom, idOf(Symbol, fields), conditions, reference
MIR_LABELED_RECORD(MirReferenceSelection, MIR_REFERENCE_SELECTION_MEMBERS)
#undef MIR_REFERENCE_SELECTION_MEMBERS
MIR_RECEIPT_FIELDS(MirSafetyDischarge, family, origin, outcome)
MIR_RECEIPT_FIELDS(MirScopedThreadTask, adapter, dependency)
MIR_RECEIPT_FIELDS(MirSourceDebugTables, domain, scopes, locals, statements,
                   values, localEnds, valueEvents)
MIR_RECEIPT_FIELDS(MirSourceLocal, declaration, place, policy)
MIR_RECEIPT_FIELDS(MirSourceLocalEnd, local, point)
MIR_RECEIPT_FIELDS(MirSourceValueEvent, local, point, value)
MIR_RECEIPT_FIELDS(MirSwitchTarget, value, target, arguments)
#define MIR_TERMINATOR_MEMBERS(idOf)                                           \
  kind, hostedStartupOperation, idOf(Value, hirValue),                         \
      idOf(Statement, hirStatement), value, returnLoan, invokeInstruction,     \
      failureRecord, target, elseTarget, targetArguments, elseArguments,       \
      switchTargets, successLifecycle, provenance
MIR_LABELED_RECORD(MirTerminator, MIR_TERMINATOR_MEMBERS)
#undef MIR_TERMINATOR_MEMBERS
MIR_RECEIPT_FIELDS(MirTerminatorProvenance, kind, foldSourceValue)
#define MIR_VALUE_MEMBERS(idOf)                                                \
  id, hostedStartupOperation, idOf(Value, sourceValue), info, definitionBlock, \
      definition, borrowDependencies
MIR_LABELED_RECORD(MirValue, MIR_VALUE_MEMBERS)
#undef MIR_VALUE_MEMBERS
MIR_RECEIPT_FIELDS(MirValueUse, value, kind, block, instruction, place,
                   edgeTarget, edgeIndex, operandIndex)
MIR_RECEIPT_FIELDS(OwnershipEvent, kind, place, before, after, reachable)
MIR_RECEIPT_FIELDS(OwnershipStateSet, bits)
#define PLACE_KEY_MEMBERS(idOf)                                                \
  domain, idOf(Symbol, root), receiver, projections
MIR_LABELED_RECORD(PlaceKey, PLACE_KEY_MEMBERS)
#undef PLACE_KEY_MEMBERS
#define PLACE_PROJECTION_MEMBERS(idOf)                                         \
  kind, idOf(Symbol, field), index, idOf(ProjectionSelection, selection)
MIR_LABELED_RECORD(PlaceProjection, PLACE_PROJECTION_MEMBERS)
#undef PLACE_PROJECTION_MEMBERS
#define RESTORED_BORROW_FIELD_MEMBERS(idOf) idOf(Symbol, fields), referenceType
MIR_LABELED_RECORD(RestoredBorrowField, RESTORED_BORROW_FIELD_MEMBERS)
#undef RESTORED_BORROW_FIELD_MEMBERS
#define SEMANTIC_TYPE_MEMBERS(idOf)                                            \
  kind, nativeCScalar, idOf(Class, classId), idOf(Enum, enumId),               \
      idOf(HostParameter, genericParameterId), idOf(Function, functionId), idOf(HostLambda, lambdaId),                \
      lambdaParameterCount, lambdaCaptureCount, arrayLength,                   \
      idOf(HostParameter, arrayLengthParameterId), referenceAccess, pointerAccess,                  \
      signatureReceiver, concretePack, projectionConcept, projectionMember,    \
      arguments, valueArguments, lambdaContext
MIR_LABELED_RECORD(SemanticType, SEMANTIC_TYPE_MEMBERS)
#undef SEMANTIC_TYPE_MEMBERS
MIR_RECEIPT_FIELDS(SemanticTypeTraits, ownership, drop, copyable, movable,
                   copyAssignable, moveAssignable, containsBorrowedState,
                   transferCapable, shareCapable, relocation)
MIR_RECEIPT_FIELDS(SourceDebugAnchor, id, scope, source)
#define SOURCE_DEBUG_SCOPE_MEMBERS(idOf) \
  id, parent, idOf(HostSource, sourceUnit), source, idOf(HostExpansion, \
      expansion)
MIR_LABELED_RECORD(SourceDebugScope, SOURCE_DEBUG_SCOPE_MEMBERS)
#undef SOURCE_DEBUG_SCOPE_MEMBERS
MIR_RECEIPT_FIELDS(SourceLocationLiteral, file, function, line, column)
MIR_RECEIPT_FIELDS(SourceSpan, source, start, end, line)
#define SWITCH_CASE_VALUE_MEMBERS(idOf) kind, type, value, idOf(Enum, enumOwner)
MIR_LABELED_RECORD(SwitchCaseValue, SWITCH_CASE_VALUE_MEMBERS)
#undef SWITCH_CASE_VALUE_MEMBERS
MIR_RECEIPT_FIELDS(SynchronizationOperation, kind, order, failureOrder)
MIR_RECEIPT_FIELDS(Token, kind, numericSuffix, sourceLength, lexeme, literal,
                   position, line, source, completion, generated, proceduralSource, expansion,
                   leadingDocumentationMarkdown, configurationFlagDefined,
                   configurationFlagReference)
#define CALLABLE_OWNED_TRANSPORT_MEMBERS(idOf) \
  kind, destinationType, idOf(HostSymbol, field)
MIR_LABELED_RECORD(CallableOwnedTransport, CALLABLE_OWNED_TRANSPORT_MEMBERS)
#undef CALLABLE_OWNED_TRANSPORT_MEMBERS
MIR_RECEIPT_FIELDS(CapabilityCondition, nodes)
MIR_RECEIPT_FIELDS(CapabilityConditionNode, kind, type, left, right)
MIR_RECEIPT_FIELDS(FunctionBorrowDependencySummary, dependencies,
                   possibleAlternatives)
MIR_RECEIPT_FIELDS(FunctionCodegenAttributes, inlining, cold)
MIR_RECEIPT_FIELDS(HirBaseInstance, instance, type, interface)
MIR_RECEIPT_FIELDS(HirVirtualDispatch, root, target, rootOwner, targetOwner,
                   rootPath, targetPath)
#define MIR_CABI_RECORD_FIELD_LAYOUT_MEMBERS(idOf) \
  idOf(HostSymbol, field), type, offsetBytes, sizeBytes, abiAlignmentBytes
MIR_LABELED_RECORD(MirCAbiRecordFieldLayout, MIR_CABI_RECORD_FIELD_LAYOUT_MEMBERS)
#undef MIR_CABI_RECORD_FIELD_LAYOUT_MEMBERS
MIR_RECEIPT_FIELDS(MirCAbiRecordLayout, sizeBytes, abiAlignmentBytes, fields)
MIR_RECEIPT_FIELDS(MirCallableForwarding, parameterIndex, functionTarget)
MIR_RECEIPT_FIELDS(MirCallableParameter, parameterIndex, callableType, access,
                   boundary, ownedTransport, signatures, forwardings, once)
MIR_RECEIPT_FIELDS(MirCallableSignature, returnType, parameterTypes,
                   requiredCapability, selectedCapability, functionTarget,
                   lambdaTarget, nativeCalleeType)
#define MIR_CLASS_FIELD_INFO_MEMBERS(idOf) \
  field, idOf(HostSymbol, symbol), type, access, dropKind, \
      requiresActiveCleanup, staticText
MIR_LABELED_RECORD(MirClassFieldInfo, MIR_CLASS_FIELD_INFO_MEMBERS)
#undef MIR_CLASS_FIELD_INFO_MEMBERS
#define MIR_CLASS_FIELD_LIFECYCLE_MEMBERS(idOf) \
  field, idOf(HostSymbol, symbol), type, dropKind, requiresActiveCleanup
MIR_LABELED_RECORD(MirClassFieldLifecycle, MIR_CLASS_FIELD_LIFECYCLE_MEMBERS)
#undef MIR_CLASS_FIELD_LIFECYCLE_MEMBERS
#define MIR_CLASS_INSTANCE_MEMBERS(idOf) \
  id, idOf(HostSource, sourceUnit), idOf(HostClass, declaration), type, \
      traits, transferPolicy, sharePolicy, transferCondition, \
      shareCondition, compilerCapability, syntaxKind, \
      lifecycleBoundBorrowCarrier, mutexGuardBorrowCarrier, \
      unobservedDrop, kind, bases, structuralBases, virtualDispatch, \
      abstract, polymorphic, cAbiRecord, cOpaqueHandle, cAbiLayout, \
      unionLayout, defaultConstructor, generatedDefaultRequiresSchedule, \
      copyConstructor, moveConstructor, copyAssignment, moveAssignment, \
      destructorStatus, destructor, requiresActiveDropState, \
      idOf(HostSymbol, inactiveDropPointerField), requiresActiveCleanup, \
      declaredFields, typeAliases, fields, fieldInitializers, \
      staticFieldInitializers, fieldDropOrder
MIR_LABELED_RECORD(MirClassInstance, MIR_CLASS_INSTANCE_MEMBERS)
#undef MIR_CLASS_INSTANCE_MEMBERS
#define MIR_CLASS_TYPE_ALIAS_MEMBERS(idOf) \
  idOf(HostAlias, declaration), type
MIR_LABELED_RECORD(MirClassTypeAlias, MIR_CLASS_TYPE_ALIAS_MEMBERS)
#undef MIR_CLASS_TYPE_ALIAS_MEMBERS
MIR_RECEIPT_FIELDS(MirConstructorDispatchState, activeClass,
                   afterBaseInitialization)
#define MIR_CONSTRUCTOR_INITIALIZER_MEMBERS(idOf) \
  kind, targetType, idOf(HostSymbol, field), base, constructorTarget, \
      arguments, explicitArgumentCount, storesReference, borrowAccess, \
      generatedDefault, ownedParameter
MIR_LABELED_RECORD(MirConstructorInitializer, MIR_CONSTRUCTOR_INITIALIZER_MEMBERS)
#undef MIR_CONSTRUCTOR_INITIALIZER_MEMBERS
MIR_RECEIPT_FIELDS(MirConstructorInstance, codegenAttributes, id, owner,
                   constexprConstructor, requiresUnsafe, generatedDefault,
                   typeArguments, valueArguments, parameterTypes,
                   parameterBindings, borrowOrigin, borrowParameter,
                   borrowAccess, borrowParameters, declaredStores,
                   completeBorrow, definitionKind, mayRaiseDefinedFailure,
                   effectSummary, initializers, dispatchState, body)
MIR_RECEIPT_FIELDS(MirDestructorDispatchState, activeClass)
MIR_RECEIPT_FIELDS(MirDestructorInstance, codegenAttributes, id, owner,
                   definitionKind, mayRaiseDefinedFailure, effectSummary,
                   dispatchState, body)
MIR_RECEIPT_FIELDS(MirEffectSummary, traits, receiverEscapes, argumentsEscape)
MIR_RECEIPT_FIELDS(MirEffectTraits, readsPlace, writesPlace, readsUnknownMemory,
                   writesUnknownMemory, allocates, invokesRuntime, mayTrap,
                   startsLoan, endsLoan, dependsOnLoan, copiesValue, movesValue,
                   initializesValue, dropsValue, invokesUserCode,
                   targetDependent, maySynchronize, speculatable,
                   removableWhenUnused, reorderable)
MIR_RECEIPT_FIELDS(MirEmbeddingExport, declaration, function, qualifiedName,
                   symbol, returnType, parameterTypes, requestSource)
MIR_RECEIPT_FIELDS(MirEmbeddingPlan, abiVersion, exports)
#define MIR_FIELD_DROP_MEMBERS(idOf) \
  field, idOf(HostSymbol, symbol), type, requiresActiveCleanup
MIR_LABELED_RECORD(MirFieldDrop, MIR_FIELD_DROP_MEMBERS)
#undef MIR_FIELD_DROP_MEMBERS
#define MIR_FUNCTION_CONTRACT_MEMBERS(idOf) \
  id, idOf(HostFunction, declaration), typeArguments, valueArguments, \
      owner, returnType, parameterTypes, publishedTextFields, \
      declaredStores, storedOnlyResultParameters, referenceResultSuppliers, dependentTextReturn, \
      parameterBindings, entryKind, \
      entryArgumentAppendTarget, staticMember, receiverMutability, \
      overloadedOperator, constexprFunction, proceduralFunction, \
      requiresUnsafe, neverReturns, tracksCaller, codegenAttributes, \
      cThreadOperation, threadConfinedCallback, unborrowedParameters, \
      processMemoryOperation, returnBorrowOrigin, \
      explicitReturnBorrowOrigin, returnBorrowParameter, \
      returnBorrowAccess, returnBorrowParameters, returnBorrowFields, \
      completeReturnBorrow, returnBorrowPlace, restoresReferenceResult, \
      restoredBorrowFields, ownedPointeeProjection, linkage, \
      externalSymbol, cArrayCountParameter, virtualMethod, pureVirtual, \
      overrideMethod, virtualRoots, callableParameters, definitionKind, \
      mayRaiseDefinedFailure, effectSummary, asyncCompletionTarget, async
MIR_LABELED_RECORD(MirFunctionContract, MIR_FUNCTION_CONTRACT_MEMBERS)
#undef MIR_FUNCTION_CONTRACT_MEMBERS
MIR_RECEIPT_FIELDS(MirHostedStartupOperation, id, kind, failureBehavior, block,
                   instruction, place, value, dropObligation, failureRecord,
                   cleanupBoundary, terminator)
MIR_RECEIPT_FIELDS(MirHostedStartupPlan, kind, entry, appendFunction,
                   vectorConstructor, stringConstructor, sourceAnchor,
                   programInitializationTarget, exitPolicy, argumentIndexPlace,
                   argumentVectorPlace, stabilizedCount, argumentVector,
                   entryResult, cThreadBegin, cThreadEnd, operations)
MIR_RECEIPT_FIELDS(MirHostedStartupSourceAnchor, sourceUnit, start, end, line)
#define MIR_INTEGRAL_ENUM_MEMBERS(idOf) \
  idOf(HostEnum, declaration), type, idOf(HostSource, sourceUnit), \
      underlyingType
MIR_LABELED_RECORD(MirIntegralEnum, MIR_INTEGRAL_ENUM_MEMBERS)
#undef MIR_INTEGRAL_ENUM_MEMBERS
#define MIR_LAMBDA_INSTANCE_MEMBERS(idOf) \
  id, definitionKind, importedMayRaise, \
      idOf(HostLambda, declaration), type, returnType, parameterTypes, parameterBindings, \
      captureTypes, captureModes, capability, idOf(Symbol, captureSymbols), \
      captureRequiresActiveCleanup, lifecycleBoundBorrowCarrier, \
      returnBorrowOrigin, returnBorrowParameter, returnBorrowAccess, \
      effectSummary, returnBorrowParameters, asyncCompletionTarget, async, \
      body
MIR_LABELED_RECORD(MirLambdaInstance, MIR_LAMBDA_INSTANCE_MEMBERS)
#undef MIR_LAMBDA_INSTANCE_MEMBERS
MIR_RECEIPT_FIELDS(MirNativeCallbackAdapter, id, target, type, cThreadCallback,
                   targetMayRaiseDefinedFailure, failurePolicy,
                   catchesNativeExceptions)
#define MIR_PAYLOAD_ENUM_MEMBERS(idOf) \
  idOf(HostEnum, declaration), idOf(HostSource, sourceUnit), type, traits, \
      variants, requiresActiveCleanup
MIR_LABELED_RECORD(MirPayloadEnum, MIR_PAYLOAD_ENUM_MEMBERS)
#undef MIR_PAYLOAD_ENUM_MEMBERS
#define MIR_PAYLOAD_ENUM_VARIANT_MEMBERS(idOf) \
  variantIndex, payloadTypes, idOf(Symbol, payloadSymbols), \
      payloadRequiresActiveCleanup, payloadStaticText
MIR_LABELED_RECORD(MirPayloadEnumVariant, MIR_PAYLOAD_ENUM_VARIANT_MEMBERS)
#undef MIR_PAYLOAD_ENUM_VARIANT_MEMBERS
#define MIR_PROGRAM_INITIALIZATION_LOCAL_MEMBERS(idOf) \
  binding, idOf(Symbol, symbol), place
MIR_LABELED_RECORD(MirProgramInitializationLocal, MIR_PROGRAM_INITIALIZATION_LOCAL_MEMBERS)
#undef MIR_PROGRAM_INITIALIZATION_LOCAL_MEMBERS
MIR_RECEIPT_FIELDS(MirProgramInitializationPlan, units, steps, terminalStep)
#define MIR_PROGRAM_INITIALIZATION_STEP_MEMBERS(idOf) \
  id, idOf(HostSource, sourceUnit), storageKind, role, idOf(Symbol, symbol), ownerClass, \
      requiresActiveCleanup, binding, \
      storagePlace, entryBlock, storageInitialization, dataInitialization, \
      dataConstant, statement, initializer, fullExpression, locals, \
      nestedFullExpressions
MIR_LABELED_RECORD(MirProgramInitializationStep, MIR_PROGRAM_INITIALIZATION_STEP_MEMBERS)
#undef MIR_PROGRAM_INITIALIZATION_STEP_MEMBERS
#define MIR_PROGRAM_INITIALIZATION_UNIT_MEMBERS(idOf) \
  idOf(HostSource, sourceUnit), steps
MIR_LABELED_RECORD(MirProgramInitializationUnit, MIR_PROGRAM_INITIALIZATION_UNIT_MEMBERS)
#undef MIR_PROGRAM_INITIALIZATION_UNIT_MEMBERS
#define MIR_THREAD_LOCAL_STORAGE_MEMBERS(idOf) \
  idOf(Symbol, symbol), idOf(HostSource, sourceUnit), type, traits, access, \
      requiresActiveCleanup, dataInitializer, cleanup, effectSummary, \
      initializer
MIR_LABELED_RECORD(MirThreadLocalStorage, MIR_THREAD_LOCAL_STORAGE_MEMBERS)
#undef MIR_THREAD_LOCAL_STORAGE_MEMBERS
MIR_RECEIPT_FIELDS(MirThreadTaskAdapter, id, taskType, resultType, spawnValue,
                   sourceBody, spawnInstruction, functionTarget, lambdaTarget,
                   targetInvocation, invocation, catchesWorkerFailure,
                   catchesNativeExceptions, scoped, scopeArgument)
#define MIR_UNION_FIELD_LAYOUT_MEMBERS(idOf) \
  idOf(HostSymbol, field), type, sizeBytes, abiAlignmentBytes
MIR_LABELED_RECORD(MirUnionFieldLayout, MIR_UNION_FIELD_LAYOUT_MEMBERS)
#undef MIR_UNION_FIELD_LAYOUT_MEMBERS
MIR_RECEIPT_FIELDS(MirUnionLayout, sizeBytes, abiAlignmentBytes, fields)
#define OWNED_POINTEE_PROJECTION_MEMBERS(idOf) \
  idOf(HostSymbol, fields), borrowIntrinsic
MIR_LABELED_RECORD(OwnedPointeeProjection, OWNED_POINTEE_PROJECTION_MEMBERS)
#undef OWNED_POINTEE_PROJECTION_MEMBERS
#define OWNERLESS_TEXT_FIELD_MEMBERS(idOf) \
  receiver, parameter, idOf(HostSymbol, field), idOf(HostSymbol, payload)
MIR_LABELED_RECORD(OwnerlessTextField, OWNERLESS_TEXT_FIELD_MEMBERS)
#undef OWNERLESS_TEXT_FIELD_MEMBERS
MIR_RECEIPT_FIELDS(DeclaredStore, destination, source, permitted, assumed,
                   referent)
MIR_RECEIPT_FIELDS(MirReferentStore, destination, source)
#define PUBLISHED_TEXT_FIELD_MEMBERS(idOf) \
  parameter, idOf(HostSymbol, field)
MIR_LABELED_RECORD(PublishedTextField, PUBLISHED_TEXT_FIELD_MEMBERS)
#undef PUBLISHED_TEXT_FIELD_MEMBERS
#define FOREIGN_STORAGE_INFO_MEMBERS(idOf) \
  idOf(HostSymbol, symbol), type, access, externalSymbol
MIR_LABELED_RECORD(ForeignStorageInfo, FOREIGN_STORAGE_INFO_MEMBERS)
#undef FOREIGN_STORAGE_INFO_MEMBERS
MIR_RECEIPT_FIELDS(TargetInfo, os, vendor, arch, dataLayout, executionProfile,
                   runtimeCapabilities, build)
MIR_RECEIPT_FIELDS(BuildFacts, profile, optimization, debugInfo, test)
MIR_RECEIPT_FIELDS(TargetInfo::RuntimeCapabilities, threads)
MIR_RECEIPT_FIELDS(TargetTypeLayout, sizeBytes, abiAlignmentBytes,
                   preferredAlignmentBytes)
MIR_RECEIPT_FIELDS(FailureArtifactIdentity, bytes)
MIR_RECEIPT_FIELDS(FailureSourceDescriptor, sourceUnit, logicalName,
                   packageName)
MIR_RECEIPT_FIELDS(FailureSiteDescriptor, id, logicalSource, packageSource,
                   line, start, end, outcomes)
MIR_RECEIPT_FIELDS(FailureOriginAssignment, sourceUnit, start, end, line,
                   outcomes, site)
MIR_RECEIPT_FIELDS(CallerLocationAssignment, origin, site)
