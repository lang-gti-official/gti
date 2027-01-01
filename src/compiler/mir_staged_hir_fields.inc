// Exact resolved HIR inputs of a prepared procedural program.
#define BINDING_INFO_MEMBERS(idOf) \
  type, access, traits, constant, explicitlyMoved, idOf(Symbol, symbol), \
      foreignStorage, staticStorage, threadLocal, internalLinkage
MIR_LABELED_RECORD(BindingInfo, BINDING_INFO_MEMBERS)
#undef BINDING_INFO_MEMBERS
MIR_RECEIPT_FIELDS(CAbiRecordFieldLayout, declaration, type, offsetBytes,
                   sizeBytes, abiAlignmentBytes)
MIR_RECEIPT_FIELDS(CAbiRecordLayout, sizeBytes, abiAlignmentBytes, fields)
MIR_RECEIPT_FIELDS(ConstructorInitializer, target, arguments)
MIR_RECEIPT_FIELDS(EnumeratorDecl, name, initializer, payload)
MIR_RECEIPT_FIELDS(HirBinding, id, variable, parameter, payloadPattern,
                   structuredSource, switchSubject, info, dropObligation)
MIR_RECEIPT_FIELDS(HirBody, placeDomain, sourceDebug, bindings, fullExpressions,
                   dropObligations, values, directInitializations,
                   contextualConstructions, emptyReturnConstructions,
                   immediateVoidCompletions, sourceAliases, statements, roots)
MIR_RECEIPT_FIELDS(HirBody::SourceAlias, source, value)
MIR_RECEIPT_FIELDS(HirCallableForwarding, source, parameterIndex,
                   functionTarget)
MIR_RECEIPT_FIELDS(HirCallableParameter, parameterIndex, callableType, access,
                   boundary, ownedTransport, signatures, forwardings, once)
MIR_RECEIPT_FIELDS(HirCallableSignature, source, returnType, parameterTypes,
                   requiredCapability, selectedCapability, functionTarget,
                   lambdaTarget, nativeCalleeType)
MIR_RECEIPT_FIELDS(HirClassField, declaration, binding, initializer, info,
                   requiresActiveCleanup, staticText)
MIR_RECEIPT_FIELDS(
    HirClassInstance, id, sourceUnit, declaration, source, typeArguments,
    valueArguments, instantiationSite, type, traits, compilerCapability,
    syntaxKind, lifecycleBoundBorrowCarrier, mutexGuardBorrowCarrier,
    unobservedDrop, transferPolicy, sharePolicy, transferCondition, shareCondition, kind, bases,
    virtualDispatch, abstract, polymorphic, cAbiRecord, cOpaqueHandle,
    cAbiLayout, unionLayout, defaultConstructor,
    generatedDefaultRequiresSchedule, copyConstructor, moveConstructor,
    copyAssignment, moveAssignment, destructorStatus, fields, typeAliases,
    fieldInitializers, staticFields, staticFieldInitializers, destructor,
    requiresActiveDropState, inactiveDropPointerField, requiresActiveCleanup)
MIR_RECEIPT_FIELDS(HirClassTypeAlias, declaration, source, type)
MIR_RECEIPT_FIELDS(HirConstructorInitializer, source, kind, targetType, field,
                   base, constructorTarget, arguments, explicitArgumentCount,
                   storesReference, borrowAccess, generatedDefault,
                   ownedParameter)
MIR_RECEIPT_FIELDS(HirConstructorInstance, codegenAttributes, id, sourceUnit,
                   declaration, source, generatedDefault, constexprConstructor,
                   requiresUnsafe, owner, typeArguments, valueArguments,
                   parameterTypes, parameterBindings, borrowOrigin,
                   borrowParameter, borrowAccess, borrowParameters,
                   completeBorrow, declaredStores, initializers,
                   initializerValues, body, bodyOmitted, instantiationSite)
MIR_RECEIPT_FIELDS(HirContextualConstruction, source, value, constructionProof)
MIR_RECEIPT_FIELDS(HirDestructorInstance, codegenAttributes, id, sourceUnit,
                   source, owner, body, bodyOmitted)
MIR_RECEIPT_FIELDS(HirDirectInitialization, source, producer, value, type,
                   constructionProof)
MIR_RECEIPT_FIELDS(HirDropObligation, id, constructionOrder, kind, binding,
                   packElement, value, fullExpression, dropType,
                   initiallyActive)
MIR_RECEIPT_FIELDS(HirDropType, type, classInstance, lambdaInstance, destructor,
                   requiresActiveCleanup)
MIR_RECEIPT_FIELDS(HirEmbeddingExport, semanticFunction, function,
                   qualifiedName, symbol, returnType, parameterTypes,
                   requestSource)
MIR_RECEIPT_FIELDS(HirEmbeddingPlan, abiVersion, exports)
MIR_RECEIPT_FIELDS(HirEmptyReturnConstruction, source, value, constructionProof)
MIR_RECEIPT_FIELDS(HirEnum, declaration, type, sourceUnit, source,
                   qualifiedName, underlyingType, enumerators, traits,
                   requiresActiveCleanup, payload)
#define HIR_ENUMERATOR_MEMBERS(idOf) \
  source, value, variantIndex, payloadTypes, idOf(Symbol, payloadSymbols), \
      payloadRequiresActiveCleanup, payloadStaticText
MIR_LABELED_RECORD(HirEnumerator, HIR_ENUMERATOR_MEMBERS)
#undef HIR_ENUMERATOR_MEMBERS
MIR_RECEIPT_FIELDS(HirFullExpression, id, statement, constructorInitializer,
                   roots)
MIR_RECEIPT_FIELDS(
    HirFunctionInstance, id, sourceUnit, declaration, source, owner,
    typeArguments, valueArguments, returnType, parameterTypes,
    publishedTextFields,
    declaredStores, storedOnlyResultParameters, referenceResultSuppliers, dependentTextReturn,
    ownerlessTextContractProof, parameterBindings,
    entryKind, entryArgumentAppendTarget, returnBorrowOrigin,
    explicitReturnBorrowOrigin, returnBorrowParameter, returnBorrowAccess,
    returnBorrowParameters, returnBorrowFields, completeReturnBorrow,
    returnBorrowPlace, restoresReferenceResult, restoredBorrowFields,
    ownedPointeeProjection, async, asyncResultType, asyncCompletionTarget, body,
    bodyOmitted, instantiationSite, staticMember, receiverMutability,
    overloadedOperator, internalLinkage, constexprFunction, proceduralFunction, requiresUnsafe, neverReturns,
    tracksCaller, codegenAttributes, cThreadOperation, threadConfinedCallback,
    unborrowedParameters, processMemoryOperation, linkage, externalSymbol,
    cArrayCountParameter, virtualMethod, pureVirtual, overrideMethod,
    virtualRoots, callableParameters)
MIR_RECEIPT_FIELDS(HirHostedProgramEntryPlan, semanticEntry,
                   semanticAppendFunction, semanticVectorConstructor,
                   semanticStringConstructor, entry, appendFunction,
                   vectorConstructor, stringConstructor, kind, sourceUnit,
                   mainAnchor, validateCount, convertCount)
MIR_RECEIPT_FIELDS(HirImmediateVoidCompletion, source, completionProof)
MIR_RECEIPT_FIELDS(HirLambda, id, environment, declaration, source, type, returnType,
                   parameterTypes, parameterBindings, captures, capability,
                   captureRequiresActiveCleanup, traits,
                   lifecycleBoundBorrowCarrier, returnBorrowOrigin,
                   returnBorrowParameter, returnBorrowAccess, async,
                   asyncResultType, asyncCompletionTarget,
                   returnBorrowParameters, body, bodyOmitted, code)
MIR_RECEIPT_FIELDS(HirNativeCallbackAdapter, id, target, type, cThreadCallback)
MIR_RECEIPT_FIELDS(HirProgramInitializationPlan, unitOrder, steps)
#define HIR_PROGRAM_INITIALIZATION_STEP_MEMBERS(idOf) \
  id, sourceUnit, kind, role, source, idOf(Symbol, symbol), ownerClass, \
      requiresActiveCleanup, binding, \
      initializer, statement, dataConstant
MIR_LABELED_RECORD(HirProgramInitializationStep, HIR_PROGRAM_INITIALIZATION_STEP_MEMBERS)
#undef HIR_PROGRAM_INITIALIZATION_STEP_MEMBERS
MIR_RECEIPT_FIELDS(HirRangeIteration, consumingLowering, strategy, rangeType,
                   iteratorType, sentinelType, elementType, elementAccess,
                   owner, rangeCarrier, iterator, sentinel, element,
                   elementOwner, elementOwnerStatement, source, begin, end,
                   comparison, elementAccessValue, increment, coreLoop,
                   beginFunction, endFunction, compareFunction,
                   dereferenceFunction, incrementFunction, arrayLength,
                   ownsRangeTemporary, nonBorrowingEndpoint,
                   materializesElementValue, elementBorrowsCursorRegions,
                   disjointElements)
MIR_RECEIPT_FIELDS(HirStatement, id, kind, source, unsafeBlock, binding, value,
                   resultRegion, condition, increment, initializer, body,
                   elseBranch, statements, switchArms, exhaustiveSwitch,
                   conditionalPattern, structuredBindings, rangeIteration)
MIR_RECEIPT_FIELDS(HirStructuredBindingElement, binding, projection, field,
                   index)
MIR_RECEIPT_FIELDS(HirSwitchArm, labels, payloadBindings, statements)
MIR_RECEIPT_FIELDS(HirSwitchLabel, source, isDefault, value, constant)
#define HIR_THREAD_LOCAL_STORAGE_MEMBERS(idOf) \
  idOf(Symbol, symbol), sourceUnit, type, traits, access, source, \
      requiresActiveCleanup, dataInitializer, ensureFailure, initializer
MIR_LABELED_RECORD(HirThreadLocalStorage, HIR_THREAD_LOCAL_STORAGE_MEMBERS)
#undef HIR_THREAD_LOCAL_STORAGE_MEMBERS
MIR_RECEIPT_FIELDS(HirThreadTaskAdapter, id, taskType, spawnValue,
                   functionTarget, lambdaTarget, targetInvocation, invocation,
                   scoped, scopeArgument, scopeDependencies)
MIR_RECEIPT_FIELDS(DeclarationQuery, line, identity)
MIR_RECEIPT_FIELDS(HirWrittenUse, lexeme, source, position, callPosition,
                   callLine, functionItemParameter)
#define HIR_VALUE_MEMBERS(idOf) \
  id, kind, source, writtenUse, info, unsafeOperation, vouchedForeignCall, \
  idOf(Symbol, symbol), operands, \
      regionBody, defaultArguments, parameterTypes, operation, literal, \
      constant, programConstantSubstitution, declarationQuery, intrinsic, \
      intrinsicCallContractProof, objectLayoutType, neverReturns, \
      noNormalBorrowResultProof, tracksCaller, callerLocation, \
      callerLocationProof, sourceLocation, synchronization, definedFailure, \
      borrowOrigin, borrowArgument, borrowAccess, borrowArguments, \
      borrowFields, dependentTextPublication, provisionalTextRelays, \
      restoresReferenceResult, restoredBorrowFields, borrowPlace, \
      borrowDependencies, captureBorrowDependencies, storedReferenceAccess, \
      retainedReceiverProjection, retainedReceiverOwner, dispatch, \
      dispatchOwner, receiver, callPlan, propagation, await, sequencedInputs, \
      idOf(Symbol, packFoldSymbol), packFoldParameter, packFoldFunction, \
      packFoldArgument, packFoldElements, packElement, packExpansionElements, \
      functionTarget, functionPointerFunctionTarget, \
      functionPointerLambdaTarget, nativeCalleeType, nativeCallbackAdapter, \
      threadTaskAdapter, scopedThreadTasks, constructorTarget, \
      constructorKind, designatedConstruction, lambdaTarget, \
      callableArguments, callableBoundary, callableInvocation, enumOwner, \
      enumValue, enumVariant, payloadIndex, payloadExtractionKind, place, \
      ownership, fullExpression, dropObligation
MIR_LABELED_RECORD(HirValue, HIR_VALUE_MEMBERS)
#undef HIR_VALUE_MEMBERS
#define LAMBDA_CAPTURE_INFO_MEMBERS(idOf) \
  capture, declaration, initializer, type, traits, mode, \
      idOf(Symbol, sourceSymbol), idOf(Symbol, bindingSymbol), ownerlessText
MIR_LABELED_RECORD(LambdaCaptureInfo, LAMBDA_CAPTURE_INFO_MEMBERS)
#undef LAMBDA_CAPTURE_INFO_MEMBERS
MIR_RECEIPT_FIELDS(Parameter, type, name, mutability, pack, defaultArgument)
MIR_RECEIPT_FIELDS(
    ResolvedCallInfo, function, declaration, provisionalRequirement,
    nativeCalleeType, callableBoundary, returnType, parameterTypes,
    defaultArguments, typeArguments, valueArguments, requirements, intrinsic,
    neverReturns, noNormalBorrowResult, tracksCaller, synchronization,
    threadTaskEntry, functionPointerFunction, functionPointerLambda,
    restoresReferenceResult, restoredBorrowFields, scopedThreadTasks,
    borrowOrigin, borrowArgument, borrowAccess, borrowArguments, borrowFields,
    dependentTextPublication, dependentTextReturn, provisionalTextRelays,
    borrowPlace, returnedTextReference, dispatch, dispatchOwner, receiverMode,
    retainedReceiverProjection, retainedReceiverOwner, ephemeralBorrowArguments,
    callableArguments, argumentReceiver, checkedArguments)
MIR_RECEIPT_FIELDS(ResolvedConstructionInfo, constructor, declaration,
                   constructedType, typeArguments, valueArguments, requirements,
                   parameterTypes, ephemeralBorrowArguments, defaultArguments,
                   designatedArguments, borrowOrigin, borrowArgument,
                   borrowAccess, borrowArguments, borrowFields,
                   contextualBorrowDependencies, dependentTextPublication,
                   generatedDefault, kind, directInitialization)
MIR_RECEIPT_FIELDS(ResolvedScopedThreadTask, shape, dependencies)
MIR_RECEIPT_FIELDS(ResolvedThreadTaskEntry, function, lambda, capability)
MIR_RECEIPT_FIELDS(ScopedThreadTaskDependency, fields, reference)
MIR_RECEIPT_FIELDS(ScopedThreadTaskShape, taskType, entry, dependencies)
MIR_RECEIPT_FIELDS(SemanticBorrowDependencySet, dependencies,
                   possibleAlternatives)
MIR_RECEIPT_FIELDS(SemanticLoanDependency, place, designatedFields, access,
                   protectsStorage, parent, conditions)
MIR_RECEIPT_FIELDS(CompiledDeclarationFacts, noAmbientStorage,
                   relationPositions)
MIR_RECEIPT_FIELDS(SemanticSourceDependencySeal, source, target, kind,
                   directiveSource, directiveStart, directiveEnd, directiveLine,
                   includeSpelling, includeOccurrence)
MIR_RECEIPT_FIELDS(SemanticSourceGraphSeal, entry, preludeRoots, units,
                   dependencies)
MIR_RECEIPT_FIELDS(SemanticSourceUnitSeal, id, path, declarationStart,
                   declarationCount, standardLibraryName, packageIdentity,
                   packageRelativePath, role, entry, prelude,
                   compiledScalarInterface, compiledDeclarations, moduleName)
#define SYMBOL_RECORD_MEMBERS(idOf) \
  idOf(Symbol, id), kind, name, qualifiedName, sourceUnit, expansion, \
      nameSpan, declarationSpan, definitionSpan, type, traits, access, \
      mutableBinding, defaultLibrary, staticMember, threadLocal, \
      internalLinkage, generated, compilerPrivate, instanceDependentType, \
      documentationMarkdown
MIR_LABELED_RECORD(SymbolRecord, SYMBOL_RECORD_MEMBERS)
#undef SYMBOL_RECORD_MEMBERS
MIR_RECEIPT_FIELDS(UnionFieldLayout, declaration, type, sizeBytes,
                   abiAlignmentBytes)
MIR_RECEIPT_FIELDS(UnionLayout, sizeBytes, abiAlignmentBytes, fields)
MIR_RECEIPT_FIELDS(OperatorName, kind, keyword, symbol)
MIR_RECEIPT_FIELDS(RuntimeBinding, attribute, name)
MIR_RECEIPT_FIELDS(HirSwitchArm::PayloadBinding, binding, value)
MIR_RECEIPT_FIELDS(SwitchLabel, keyword, value, colon)
MIR_RECEIPT_FIELDS(HirPackExpansionElement, type, traits, kind)
MIR_RECEIPT_FIELDS(HirPackFoldElement, elementType, functionTarget,
                   parameterTypes, call)
MIR_RECEIPT_FIELDS(HirAwaitPlan, operand, movedPlace, waker, suspend,
                   resumeWaker, resume, location)
MIR_RECEIPT_FIELDS(HirPropagationPlan, operand, movedPlace, test, output,
                   residual, residualReturn, consumesOperand, exitWaits)
MIR_RECEIPT_FIELDS(HirCallPlan, receiver, arguments, designatedOrder)
MIR_RECEIPT_FIELDS(ParameterDefault, equal, expression)
MIR_RECEIPT_FIELDS(TypeRef, name, arguments, qualifiedOwner, pointers,
                   arrayExtents, reference, lifetimeArguments,
                   referenceLifetime, referenceMutability,
                   nativeFunctionParameterCount,
                   functionSignatureParameterCount, lifetimeBinder,
                   functionSignatureQualifier, packExpansion,
                   genericArgumentSyntax, genericValueExpression)
MIR_RECEIPT_FIELDS(NamePath, segments)
MIR_RECEIPT_FIELDS(LifetimeArgument, open, name, close)
MIR_RECEIPT_FIELDS(ArrayExtentExpr, token, left, right)
MIR_RECEIPT_FIELDS(HirCallArgument, parameterIndex, value, parameterType, kind,
                   defaultArgument)
MIR_RECEIPT_FIELDS(HirCallReceiver, value, kind, type)
MIR_RECEIPT_FIELDS(LifetimeBinder, keyword, open, parameters, close)
MIR_RECEIPT_FIELDS(TypeRef::PointerLayer, star, pointeeConst)
MIR_RECEIPT_FIELDS(LifetimeParameterSyntax, keyword, name)

MIR_RECEIPT_FIELDS(DeclarationAttribute, open, name, paren, arguments,
                   designators)
MIR_RECEIPT_FIELDS(NativeLinkNameAttribute, attribute, symbol)
