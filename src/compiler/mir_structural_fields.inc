// Complete logical field lists used by MIR receipts and staged program
// archives.
MIR_RECEIPT_FIELDS(SourceDebugRecord<MirSourceDebugTables>, collection, tables)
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
MIR_RECEIPT_FIELDS(DefinedFailureOrigin, outcomes, sourceUnit, start, end, line)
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
MIR_RECEIPT_FIELDS(MirAsyncCall, block, instruction, callee, placement, slot)
MIR_RECEIPT_FIELDS(MirAsyncFrame, slots, states, dispatchBlock, initialBlock,
                   calls)
MIR_RECEIPT_FIELDS(MirAsyncFunction, resultType, ramp, frame, completionTarget)
MIR_RECEIPT_FIELDS(MirAsyncRamp, parameterSlots)
MIR_RECEIPT_FIELDS(MirAsyncSlot, kind, binding, place, loan, value, callee,
                   instruction, type, storage)
#define MIR_ASYNC_STATE_MEMBERS(valueId, statementId, valueIds)                \
  index, valueId(await), suspendBlock, resumeBlock
MIR_LABELED_RECORD(MirAsyncState, MIR_ASYNC_STATE_MEMBERS)
#undef MIR_ASYNC_STATE_MEMBERS
#define MIR_AWAIT_LOCATION_MEMBERS(valueId, statementId, valueIds)             \
  valueId(await), sourceUnit, line
MIR_LABELED_RECORD(MirAwaitLocation, MIR_AWAIT_LOCATION_MEMBERS)
#undef MIR_AWAIT_LOCATION_MEMBERS
MIR_RECEIPT_FIELDS(MirBlock, id, programInitializationStep, failureParameter,
                   activeFailure, parameters, instructions, terminator,
                   reachable)
#define MIR_BLOCK_PARAMETER_MEMBERS(valueId, statementId, valueIds)            \
  value, type, valueId(sourceValue), statementId(sourceStatement)
MIR_LABELED_RECORD(MirBlockParameter, MIR_BLOCK_PARAMETER_MEMBERS)
#undef MIR_BLOCK_PARAMETER_MEMBERS
MIR_RECEIPT_FIELDS(MirBody, kind, hasCallerLocation,
                   compilerTrustedSynchronization, async, asyncResume,
                   awaitLocations, placeDomain, entry, returnType, blocks, places, loans,
                   fullExpressions, cleanupBoundaries, dropObligations,
                   failureRecords, programConstantSubstitutions,
                   rangeIterations, values, valueUses, sourceDebug)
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
MIR_RECEIPT_FIELDS(MirDropType, type, classInstance, lambdaInstance, destructor,
                   fixedArray, uniquePointeeClass, polymorphicCleanup,
                   uniqueOwnerField, uniqueOwnerBase, captureIndex,
                   payloadVariant, payloadField, recursiveCleanup, aggregate,
                   requiresActiveCleanup)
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
MIR_RECEIPT_FIELDS(MirLoanDependency, source, parent, designatedFields, access,
                   conditions)
MIR_RECEIPT_FIELDS(MirOperand, kind, value, place, loan, literal, type)
#define MIR_PLACE_MEMBERS(valueId, statementId, valueIds)                      \
  id, hostedStartupOperation, root, binding, symbol, capture, temporary,       \
      value, loan, projections, type, access, traits, valueId(sourceValue),    \
      key, foreignStorage, initiallyAvailable, frameSlot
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
MIR_LABELED_RECORD(MirRangeEndpointParking, MIR_RANGE_ENDPOINT_PARKING_MEMBERS)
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
MIR_RECEIPT_FIELDS(SemanticType, kind, nativeCScalar, arguments, valueArguments,
                   classId, enumId, genericParameterId, functionId, lambdaId,
                   lambdaParameterCount, lambdaCaptureCount, lambdaContext,
                   arrayLength, arrayLengthParameterId, referenceAccess,
                   pointerAccess, signatureReceiver, concretePack,
                   projectionConcept, projectionMember)
MIR_RECEIPT_FIELDS(SemanticTypeTraits, ownership, drop, copyable, movable,
                   copyAssignable, moveAssignable, containsBorrowedState,
                   transferCapable, shareCapable, relocation)
MIR_RECEIPT_FIELDS(SourceDebugAnchor, id, scope, source)
MIR_RECEIPT_FIELDS(SourceDebugScope, id, parent, sourceUnit, source, expansion)
MIR_RECEIPT_FIELDS(SourceLocationLiteral, file, function, line, column)
MIR_RECEIPT_FIELDS(SourceSpan, source, start, end, line)
MIR_RECEIPT_FIELDS(SwitchCaseValue, kind, type, value, enumOwner)
MIR_RECEIPT_FIELDS(SynchronizationOperation, kind, order, failureOrder)
MIR_RECEIPT_FIELDS(Token, kind, numericSuffix, sourceLength, lexeme, literal,
                   position, line, source, completion, generated, expansion,
                   leadingDocumentationMarkdown, configurationFlagDefined,
                   configurationFlagReference)
MIR_RECEIPT_FIELDS(CallableOwnedTransport, kind, destinationType, field)
MIR_RECEIPT_FIELDS(CapabilityCondition, nodes)
MIR_RECEIPT_FIELDS(CapabilityConditionNode, kind, type, left, right)
MIR_RECEIPT_FIELDS(FunctionBorrowDependencySummary, dependencies,
                   possibleAlternatives)
MIR_RECEIPT_FIELDS(FunctionCodegenAttributes, inlining, cold)
MIR_RECEIPT_FIELDS(HirBaseInstance, instance, type, interface)
MIR_RECEIPT_FIELDS(HirVirtualDispatch, root, target, rootOwner, targetOwner,
                   rootPath, targetPath)
MIR_RECEIPT_FIELDS(MirCAbiRecordFieldLayout, field, type, offsetBytes,
                   sizeBytes, abiAlignmentBytes)
MIR_RECEIPT_FIELDS(MirCAbiRecordLayout, sizeBytes, abiAlignmentBytes, fields)
MIR_RECEIPT_FIELDS(MirCallableForwarding, parameterIndex, functionTarget)
MIR_RECEIPT_FIELDS(MirCallableParameter, parameterIndex, callableType, access,
                   boundary, ownedTransport, signatures, forwardings)
MIR_RECEIPT_FIELDS(MirCallableSignature, returnType, parameterTypes,
                   requiredCapability, selectedCapability, functionTarget,
                   lambdaTarget, nativeCalleeType)
MIR_RECEIPT_FIELDS(MirClassFieldInfo, field, symbol, type, access, dropKind,
                   requiresActiveCleanup)
MIR_RECEIPT_FIELDS(MirClassFieldLifecycle, field, symbol, type, dropKind,
                   requiresActiveCleanup)
MIR_RECEIPT_FIELDS(MirClassInstance, id, sourceUnit, declaration, type, traits,
                   transferPolicy, sharePolicy, transferCondition,
                   shareCondition, compilerCapability, syntaxKind,
                   lifecycleBoundBorrowCarrier, mutexGuardBorrowCarrier, kind,
                   bases, structuralBases, virtualDispatch, abstract,
                   polymorphic, cAbiRecord, cOpaqueHandle, cAbiLayout,
                   unionLayout, defaultConstructor,
                   generatedDefaultRequiresSchedule, copyConstructor,
                   moveConstructor, copyAssignment, moveAssignment,
                   destructorStatus, destructor, requiresActiveDropState,
                   inactiveDropPointerField, requiresActiveCleanup,
                   declaredFields, typeAliases, fields, fieldInitializers,
                   staticFieldInitializers, fieldDropOrder)
MIR_RECEIPT_FIELDS(MirClassTypeAlias, declaration, type)
MIR_RECEIPT_FIELDS(MirConstructorDispatchState, activeClass,
                   afterBaseInitialization)
MIR_RECEIPT_FIELDS(MirConstructorInitializer, kind, targetType, field, base,
                   constructorTarget, arguments, explicitArgumentCount,
                   storesReference, borrowAccess, generatedDefault,
                   ownedParameter)
MIR_RECEIPT_FIELDS(MirConstructorInstance, codegenAttributes, id, owner,
                   constexprConstructor, requiresUnsafe, generatedDefault,
                   typeArguments, valueArguments, parameterTypes,
                   parameterBindings, borrowOrigin, borrowParameter,
                   borrowAccess, borrowParameters, completeBorrow,
                   definitionKind, mayRaiseDefinedFailure, effectSummary,
                   initializers, dispatchState, body)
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
MIR_RECEIPT_FIELDS(MirFieldDrop, field, symbol, type, requiresActiveCleanup)
MIR_RECEIPT_FIELDS(
    MirFunctionInstance, id, declaration, typeArguments, valueArguments, owner,
    returnType, parameterTypes, ownerlessTextParameters, ownerlessTextFields,
    publishedTextFields, dependentTextReturn, parameterBindings, entryKind,
    entryArgumentAppendTarget, staticMember, receiverMutability,
    overloadedOperator, constexprFunction, proceduralFunction, requiresUnsafe,
    neverReturns, tracksCaller, codegenAttributes, cThreadOperation,
    threadConfinedCallback, unborrowedParameters, processMemoryOperation,
    returnBorrowOrigin, explicitReturnBorrowOrigin, returnBorrowParameter,
    returnBorrowAccess, returnBorrowParameters, returnBorrowFields,
    completeReturnBorrow, returnBorrowPlace, restoresReferenceResult,
    restoredBorrowFields, ownedPointeeProjection, linkage, externalSymbol,
    cArrayCountParameter, virtualMethod, pureVirtual, overrideMethod,
    virtualRoots, callableParameters, definitionKind, mayRaiseDefinedFailure,
    effectSummary, asyncCompletionTarget, async, body)
MIR_RECEIPT_FIELDS(MirHostedStartupOperation, id, kind, failureBehavior, block,
                   instruction, place, value, dropObligation, failureRecord,
                   cleanupBoundary, terminator)
MIR_RECEIPT_FIELDS(MirHostedStartupPlan, kind, entry, appendFunction,
                   vectorConstructor, stringConstructor, sourceAnchor,
                   programInitializationTarget, exitPolicy, argumentIndexPlace,
                   argumentVectorPlace, stabilizedCount, argumentVector,
                   entryResult, cThreadBegin, cThreadEnd, operations)
MIR_RECEIPT_FIELDS(MirHostedStartupSourceAnchor, sourceUnit, start, end, line)
MIR_RECEIPT_FIELDS(MirIntegralEnum, declaration, type, sourceUnit,
                   underlyingType)
MIR_RECEIPT_FIELDS(MirLambdaInstance, id, declaration, type, returnType,
                   parameterTypes, parameterBindings, captureTypes,
                   captureModes, capability, captureSymbols,
                   captureRequiresActiveCleanup, lifecycleBoundBorrowCarrier,
                   returnBorrowOrigin, returnBorrowParameter,
                   returnBorrowAccess, effectSummary, returnBorrowParameters,
                   asyncCompletionTarget, async, body)
MIR_RECEIPT_FIELDS(MirNativeCallbackAdapter, id, target, type, cThreadCallback,
                   targetMayRaiseDefinedFailure, failurePolicy,
                   catchesNativeExceptions)
MIR_RECEIPT_FIELDS(MirPayloadEnum, declaration, sourceUnit, type, traits,
                   variants, requiresActiveCleanup)
MIR_RECEIPT_FIELDS(MirPayloadEnumVariant, variantIndex, payloadTypes,
                   payloadSymbols, payloadRequiresActiveCleanup)
MIR_RECEIPT_FIELDS(MirProgramInitializationLocal, binding, symbol, place)
MIR_RECEIPT_FIELDS(MirProgramInitializationPlan, units, steps, terminalStep)
MIR_RECEIPT_FIELDS(MirProgramInitializationStep, id, sourceUnit, storageKind,
                   role, symbol, ownerClass, requiresActiveCleanup,
                   nativeRetirement, sourceCleanup, binding, storagePlace,
                   entryBlock, storageInitialization, dataInitialization,
                   dataConstant, statement, initializer, fullExpression, locals,
                   nestedFullExpressions)
MIR_RECEIPT_FIELDS(MirProgramInitializationUnit, sourceUnit, steps)
MIR_RECEIPT_FIELDS(MirThreadLocalStorage, symbol, sourceUnit, type, traits,
                   access, requiresActiveCleanup, dataInitializer, cleanup,
                   effectSummary, initializer)
MIR_RECEIPT_FIELDS(MirThreadTaskAdapter, id, taskType, resultType, spawnValue,
                   sourceBody, spawnInstruction, functionTarget, lambdaTarget,
                   targetInvocation, invocation, catchesWorkerFailure,
                   catchesNativeExceptions, scoped, scopeArgument)
MIR_RECEIPT_FIELDS(MirUnionFieldLayout, field, type, sizeBytes,
                   abiAlignmentBytes)
MIR_RECEIPT_FIELDS(MirUnionLayout, sizeBytes, abiAlignmentBytes, fields)
MIR_RECEIPT_FIELDS(OwnedPointeeProjection, fields, borrowIntrinsic)
MIR_RECEIPT_FIELDS(OwnerlessTextField, receiver, parameter, field, payload)
MIR_RECEIPT_FIELDS(PublishedTextField, parameter, field)
MIR_RECEIPT_FIELDS(ForeignStorageInfo, symbol, type, access, externalSymbol)
MIR_RECEIPT_FIELDS(TargetInfo, os, vendor, arch, dataLayout, executionProfile,
                   runtimeCapabilities)
MIR_RECEIPT_FIELDS(TargetInfo::RuntimeCapabilities, threads)
MIR_RECEIPT_FIELDS(TargetTypeLayout, sizeBytes, abiAlignmentBytes,
                   preferredAlignmentBytes)
MIR_RECEIPT_FIELDS(FailureArtifactIdentity, bytes)
MIR_RECEIPT_FIELDS(FailureSourceDescriptor, sourceUnit, logicalName)
MIR_RECEIPT_FIELDS(FailureSiteDescriptor, id, logicalSource, line, start, end,
                   outcomes)
MIR_RECEIPT_FIELDS(FailureOriginAssignment, sourceUnit, start, end, line,
                   outcomes, site)
MIR_RECEIPT_FIELDS(CallerLocationAssignment, origin, site)
