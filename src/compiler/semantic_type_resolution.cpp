#include "semantic_analyzer_impl.h"

namespace lang {
namespace {
// Compare resolved language contracts, not lowered LLVM types: pointer access,
// nominal records/callbacks and target C scalar identity must survive here.
// Source names, parameter names and optimization hints are not C identity.
bool compatibleExternCFunctions(const FunctionInfo &left,
                                const FunctionInfo &right) {
  return left.returnType == right.returnType &&
         left.parameterTypes == right.parameterTypes &&
         left.requiresUnsafe == right.requiresUnsafe &&
         left.neverReturns == right.neverReturns &&
         left.tracksCaller == right.tracksCaller &&
         left.cArrayCountParameter == right.cArrayCountParameter &&
         left.threadConfinedCallback == right.threadConfinedCallback &&
         left.cThreadOperation == right.cThreadOperation &&
         left.processMemoryOperation == right.processMemoryOperation &&
         left.intrinsic == right.intrinsic &&
         left.returnBorrowOrigin == right.returnBorrowOrigin &&
         left.returnBorrowParameter == right.returnBorrowParameter &&
         left.returnBorrowAccess == right.returnBorrowAccess &&
         left.returnBorrowParameters == right.returnBorrowParameters &&
         left.returnBorrowFields == right.returnBorrowFields &&
         left.completeReturnBorrow == right.completeReturnBorrow &&
         left.returnBorrowPlace == right.returnBorrowPlace &&
         left.rawBorrowContracts == right.rawBorrowContracts;
}
} // namespace

auto SemanticVisitor::Impl::isContextualArrayArgument(
    const ExprPtr &expression) const -> bool {
  return expression != nullptr &&
         exprAs<ArrayInitializer>(expression.get()) != nullptr;
}

auto SemanticVisitor::Impl::nativeFunctionCandidateIsEligible(
    const CallableCandidate &candidate) -> bool {
  if (candidate.ownerClass != 0 || candidate.declaration == nullptr ||
      candidate.id == 0 || !candidate.record().genericParameters.empty() ||
      candidate.record().parameterPack || !candidate.requirements.empty() ||
      candidate.virtualMethod || candidate.pureVirtual ||
      candidate.overrideMethod ||
      candidate.record().intrinsic != IntrinsicKind::None ||
      candidate.record().requiresUnsafe) {
    return false;
  }
  const FunctionDecl &declaration = *candidate.declaration;
  return declaration.body() != nullptr && !declaration.isConsteval() &&
         !declaration.runtimeBinding() && !declaration.hasCLinkage() &&
         !declaration.operatorName() && !candidate.record().macroExpansion;
}

auto SemanticVisitor::Impl::functionItemCandidateIsEligible(
    const CallableCandidate &candidate) -> bool {
  if (candidate.ownerClass != 0 || candidate.declaration == nullptr ||
      candidate.id == 0 || !candidate.record().genericParameters.empty() ||
      candidate.record().parameterPack || !candidate.requirements.empty() ||
      candidate.virtualMethod || candidate.pureVirtual ||
      candidate.overrideMethod || candidate.compilerPrivate ||
      candidate.record().intrinsic != IntrinsicKind::None ||
      candidate.record().requiresUnsafe) {
    return false;
  }
  const FunctionDecl &declaration = *candidate.declaration;
  return declaration.body() != nullptr && !declaration.isConsteval() &&
         !declaration.runtimeBinding() && !declaration.hasCLinkage() &&
         !declaration.operatorName() && !candidate.record().macroExpansion &&
         !candidate.record().entryPoint;
}

auto SemanticVisitor::Impl::nativeFunctionCandidateMatches(
    const CallableCandidate &candidate, const SemanticType &expectedType) const
    -> bool {
  if (!nativeFunctionCandidateIsEligible(candidate) ||
      !expectedType.hasNativeFunctionShape()) {
    return false;
  }
  const FunctionInfo *function = semanticModel.findFunction(candidate.id);
  if (function == nullptr && instanceBaseModel != nullptr) {
    function = instanceBaseModel->findFunction(candidate.id);
  }
  if (function == nullptr || function->entryPoint ||
      function->linkage != LanguageLinkage::Gti) {
    return false;
  }
  const SemanticType *returnType = expectedType.nativeFunctionReturnType();
  const std::span<const SemanticType> parameterTypes =
      expectedType.nativeFunctionParameterTypes();
  return returnType != nullptr && candidate.returnType == *returnType &&
         candidate.parameterTypes.size() == parameterTypes.size() &&
         std::equal(candidate.parameterTypes.begin(),
                    candidate.parameterTypes.end(), parameterTypes.begin());
}

auto SemanticVisitor::Impl::matchingNativeFunctionCandidates(
    const Symbol &symbol, const SemanticType &expectedType) const
    -> std::vector<const CallableCandidate *> {
  std::vector<const CallableCandidate *> matches;
  for (const CallableCandidate &candidate : symbol.overloads) {
    if (nativeFunctionCandidateMatches(candidate, expectedType)) {
      matches.push_back(&candidate);
    }
  }
  return matches;
}

auto SemanticVisitor::Impl::analyzeNativeFunctionItem(
    const Expr &expression, const Symbol &symbol,
    const SemanticType &expectedType, const Token &location) -> SemanticType {
  const bool concurrent =
      target.executionProfile == ExecutionProfile::Concurrent;
  const std::vector<const CallableCandidate *> matches =
      matchingNativeFunctionCandidates(symbol, expectedType);
  const bool confined =
      matches.size() == 1 && matches.front()->record().threadConfinedCallback;
  if (concurrent && !confined &&
      expectedType.cThreadCallbackKind() == CThreadCallbackKind::None) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2076", DiagnosticPhase::Semantics, location,
        "Concurrent GTI callbacks require a registered C-thread entry "
        "'(void*) -> int32_t', once initializer '() -> void', or an explicit "
        "[[thread_confined_callback]] target.");
    diagnostic.hints.emplace_back(
        "Use std::thrd_create for a worker or std::call_once for an "
        "initializer; "
        "other signatures require a thread-confined callback contract.");
    diagnostics.emplace_back(std::move(diagnostic));
    return SemanticType::Unknown;
  }
  if (concurrent &&
      !validateConcurrentSurfaceAvailability(location, "This C-thread entry")) {
    return SemanticType::Unknown;
  }
  if (concurrent &&
      (sourceGraph == nullptr ||
       std::none_of(sourceGraph->sourceUnits().begin(),
                    sourceGraph->sourceUnits().end(),
                    [](const SourceUnit &unit) {
                      return unit.role == SourceUnitRole::StandardLibrary &&
                             unit.standardLibraryName == "std/cthread";
                    }))) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2076", DiagnosticPhase::Semantics, location,
        "A concurrent GTI callback requires the C-thread runtime boundary.");
    diagnostic.hints.emplace_back(
        "Include <std/cthread> and invoke the callback only through "
        "std::thrd_create, std::call_once, or its explicit thread-confined "
        "boundary; general foreign-thread attachment "
        "is unavailable.");
    diagnostics.emplace_back(std::move(diagnostic));
    return SemanticType::Unknown;
  }

  if (matches.size() != 1) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2076", DiagnosticPhase::Semantics, location,
        matches.empty()
            ? "No eligible free GTI function exactly matches native "
              "function type '" +
                  typeSpelling(expectedType) + "'."
            : "Function conversion is ambiguous; " +
                  std::to_string(matches.size()) +
                  " overloads exactly match native function type '" +
                  typeSpelling(expectedType) + "'.");
    diagnostic.hints.emplace_back(
        "Callback targets must be non-generic namespace-scope GTI "
        "functions with bodies and an exact parameter and return type "
        "match. An unsafe function cannot become a safe callback.");
    for (const CallableCandidate &candidate : symbol.overloads) {
      if (candidate.declaration != nullptr) {
        diagnostic.related.push_back(
            {tokenSpan(candidate.declaration->name()),
             "Candidate: " + functionSignatureSpelling(candidate)});
      }
    }
    diagnostics.emplace_back(std::move(diagnostic));
    return SemanticType::Unknown;
  }

  const CallableCandidate &selected = *matches.front();
  if (selected.record().tracksCaller) {
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::InvalidFunctionContract, location,
        {"A [[track_caller]] function cannot be converted to a native "
         "callback; "
         "the callback signature cannot carry its caller location."});
    diagnostic.related.push_back({tokenSpan(selected.declaration->name()),
                                  "Caller-tracked function declared here."});
    diagnostic.hints.emplace_back(
        "Use an ordinary GTI wrapper that directly calls the tracked function; "
        "the wrapper call site becomes the reported location.");
    diagnostics.emplace_back(std::move(diagnostic));
    return SemanticType::Unknown;
  }
  semanticModel.recordNativeFunctionConversion(
      expression,
      NativeFunctionConversionInfo{
          .function = selected.id,
          .declaration = selected.declaration,
          .type = expectedType,
          .cThreadCallback =
              concurrent ? (confined ? CThreadCallbackKind::ThreadConfined
                                     : expectedType.cThreadCallbackKind())
                         : CThreadCallbackKind::None});
  requestSession.ownerlessTextCallableUses.push_back(
      {.target = selected.id, .location = location});
  return expectedType;
}

auto SemanticVisitor::Impl::analyzeFunctionItem(
    const Expr &expression, const Symbol &symbol,
    const SemanticType &expectedType, const Token &location) -> SemanticType {
  if (!symbol.overloads.empty() &&
      std::all_of(symbol.overloads.begin(), symbol.overloads.end(),
                  [](const CallableCandidate &candidate) {
                    return candidate.record().macroExpansion;
                  })) {
    diagnostics.push_back(makeDiagnostic(
        DiagnosticId::MacroExpansion, location,
        {"Typed macros are statement templates, not callable values."}));
    return SemanticType::Unknown;
  }
  const CallableCandidate *selected = nullptr;
  for (const CallableCandidate &candidate : symbol.overloads) {
    const bool exactContext =
        candidate.id == expectedType.functionId &&
        expectedType.hasFunctionItemShape() &&
        expectedType.functionItemReturnType() != nullptr &&
        candidate.returnType == *expectedType.functionItemReturnType() &&
        candidate.parameterTypes.size() ==
            expectedType.functionItemParameterTypes().size() &&
        std::equal(candidate.parameterTypes.begin(),
                   candidate.parameterTypes.end(),
                   expectedType.functionItemParameterTypes().begin());
    if (functionItemCandidateIsEligible(candidate) &&
        (expectedType == SemanticType::Unknown || exactContext)) {
      if (selected != nullptr) {
        Diagnostic diagnostic =
            makeDiagnostic("GTI-S2090", DiagnosticPhase::Semantics, location,
                           "The function item is ambiguous without an exact "
                           "callable context.");
        diagnostic.hints.emplace_back(
            "Use a uniquely named namespace function or an explicitly typed "
            "lambda that calls the intended overload.");
        for (const CallableCandidate &overload : symbol.overloads) {
          if (functionItemCandidateIsEligible(overload))
            diagnostic.related.push_back(
                {tokenSpan(overload.declaration->name()),
                 "Candidate: " + functionSignatureSpelling(overload)});
        }
        diagnostics.emplace_back(std::move(diagnostic));
        return SemanticType::Unknown;
      }
      selected = &candidate;
    }
  }
  if (selected == nullptr) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2090", DiagnosticPhase::Semantics, location,
        expectedType == SemanticType::Unknown
            ? "This name does not identify an eligible namespace-scope GTI "
              "function item."
            : "The selected function-item context no longer names one exact "
              "eligible namespace-scope GTI function.");
    diagnostic.hints.emplace_back(
        "Function items require a non-generic namespace-scope GTI function "
        "with a body and an exact callable signature, without an unsafe "
        "caller contract.");
    for (const CallableCandidate &candidate : symbol.overloads) {
      if (candidate.declaration != nullptr)
        diagnostic.related.push_back(
            {tokenSpan(candidate.declaration->name()),
             "Candidate: " + functionSignatureSpelling(candidate)});
    }
    diagnostics.emplace_back(std::move(diagnostic));
    return SemanticType::Unknown;
  }
  const SemanticType itemType = SemanticType::functionItemType(
      selected->id, selected->returnType, selected->parameterTypes);
  semanticModel.recordFunctionItemSelection(
      expression, FunctionItemSelectionInfo{
                      .function = selected->id,
                      .declaration = selected->declaration,
                      .type = itemType,
                      .capability = CallableInvocationCapability::Read});
  requestSession.ownerlessTextCallableUses.push_back(
      {.target = selected->id, .location = location});
  return itemType;
}

auto SemanticVisitor::Impl::isContextualNativeFunctionArgument(
    const ExprPtr &expression) const -> bool {
  if (!expression) {
    return false;
  }
  const Symbol *symbol = nullptr;
  if (const auto *variable = exprAs<Variable>(expression.get())) {
    symbol = resolve(variable->name());
  } else if (const auto *qualified = exprAs<QualifiedName>(expression.get())) {
    symbol = resolveQualified(qualified->name());
  }
  return symbol != nullptr && symbol->type == SemanticType::Function;
}

auto SemanticVisitor::Impl::contextualizeFunctionItemArguments(
    const CallableCandidate &target,
    const std::vector<SemanticType> &explicitTypeArguments,
    const std::vector<CompileTimeValue> &explicitValueArguments,
    const ExprList &arguments, ContextualCallArguments &analysis, bool diagnose)
    -> bool {
  if (arguments.size() != analysis.types.size() ||
      arguments.size() != analysis.deferred.size()) {
    return false;
  }
  if (std::none_of(arguments.begin(), arguments.end(),
                   [&](const ExprPtr &argument) {
                     return isContextualNativeFunctionArgument(argument);
                   })) {
    return true;
  }

  GenericSubstitution baseSubstitution;
  std::size_t explicitType = 0;
  std::size_t explicitValue = 0;
  for (const GenericParameterInfo &parameter :
       target.record().genericParameters) {
    if (parameter.value) {
      if (explicitValue < explicitValueArguments.size()) {
        baseSubstitution.values.emplace(
            parameter.id, explicitValueArguments[explicitValue++]);
      }
    } else if (parameter.pack && explicitType < explicitTypeArguments.size()) {
      std::vector<SemanticType> elements(
          explicitTypeArguments.begin() +
              static_cast<std::ptrdiff_t>(explicitType),
          explicitTypeArguments.end());
      baseSubstitution.types.emplace(
          parameter.id,
          SemanticType::concreteTypePack(parameter.id, std::move(elements)));
      explicitType = explicitTypeArguments.size();
    } else if (explicitType < explicitTypeArguments.size()) {
      baseSubstitution.types.emplace(parameter.id,
                                     explicitTypeArguments[explicitType++]);
    }
  }
  const GenericSubstitution explicitSubstitution = baseSubstitution;
  if (target.ownerClass != 0 &&
      target.dispatchOwner.kind == SemanticType::Class) {
    const GenericSubstitution owner = classSubstitution(target.dispatchOwner);
    baseSubstitution.types.insert(owner.types.begin(), owner.types.end());
    baseSubstitution.values.insert(owner.values.begin(), owner.values.end());
  }

  const auto isTargetTypeParameter = [&](GenericParameterId id) {
    return std::any_of(target.record().genericParameters.begin(),
                       target.record().genericParameters.end(),
                       [&](const GenericParameterInfo &parameter) {
                         return !parameter.value && parameter.id == id;
                       });
  };
  const auto isTargetValueParameter = [&](GenericParameterId id) {
    return std::any_of(target.record().genericParameters.begin(),
                       target.record().genericParameters.end(),
                       [&](const GenericParameterInfo &parameter) {
                         return parameter.value && parameter.id == id;
                       });
  };

  const auto inferOuter = [&](const auto &self, const SemanticType &pattern,
                              const SemanticType &argument,
                              GenericSubstitution &substitution) -> bool {
    if (argument == SemanticType::Unknown) {
      return true;
    }
    if (pattern.kind == SemanticType::Reference &&
        pattern.arguments.size() == 1) {
      return self(self, pattern.arguments.front(), argument, substitution);
    }
    if (pattern.kind == SemanticType::TypeParameter &&
        isTargetTypeParameter(pattern.genericParameterId)) {
      const auto found = substitution.types.find(pattern.genericParameterId);
      if (found == substitution.types.end()) {
        substitution.types.emplace(pattern.genericParameterId, argument);
        return true;
      }
      return found->second == argument ||
             explicitSubstitution.types.contains(pattern.genericParameterId);
    }
    if (pattern.kind == SemanticType::Array &&
        pattern.arrayLengthParameterId != 0 &&
        isTargetValueParameter(pattern.arrayLengthParameterId) &&
        argument.kind == SemanticType::Array &&
        argument.arrayLengthParameterId == 0) {
      const CompileTimeValue length =
          CompileTimeValue::uint64(argument.arrayLength);
      const auto found =
          substitution.values.find(pattern.arrayLengthParameterId);
      if (found == substitution.values.end()) {
        substitution.values.emplace(pattern.arrayLengthParameterId, length);
      } else if (found->second != length &&
                 !explicitSubstitution.values.contains(
                     pattern.arrayLengthParameterId)) {
        return false;
      }
    }
    if (pattern.kind != argument.kind ||
        pattern.nativeCScalar != argument.nativeCScalar ||
        pattern.classId != argument.classId ||
        pattern.enumId != argument.enumId ||
        pattern.arguments.size() != argument.arguments.size()) {
      return true;
    }
    for (std::size_t index = 0; index < pattern.arguments.size(); ++index) {
      if (!self(self, pattern.arguments[index], argument.arguments[index],
                substitution)) {
        return false;
      }
    }
    return true;
  };

  for (std::size_t index = 0;
       index < analysis.types.size() && index < fixedParameterCount(target);
       ++index) {
    if (isContextualNativeFunctionArgument(arguments[index])) {
      continue;
    }
    if (!inferOuter(inferOuter, target.parameterTypes[index],
                    analysis.types[index], baseSubstitution)) {
      return false;
    }
  }
  if (target.parameterPack) {
    const GenericParameterInfo *pack = packGenericParameter(target);
    const std::size_t fixed = fixedParameterCount(target);
    if (pack != nullptr && !baseSubstitution.types.contains(pack->id)) {
      if (analysis.types.size() < fixed) {
        return false;
      }
      std::vector<SemanticType> elements;
      for (std::size_t index = fixed; index < analysis.types.size(); ++index) {
        SemanticType::appendExpandedArgument(elements, analysis.types[index]);
      }
      baseSubstitution.types.emplace(
          pack->id,
          elements.size() == 1 &&
                  elements.front().kind == SemanticType::TypePack &&
                  !elements.front().concretePack
              ? elements.front()
              : SemanticType::concreteTypePack(pack->id, std::move(elements)));
    }
  }

  const auto exactMatch = [&](const auto &self, const SemanticType &pattern,
                              const SemanticType &actual,
                              GenericSubstitution &substitution) -> bool {
    if (pattern.kind == SemanticType::TypeParameter &&
        isTargetTypeParameter(pattern.genericParameterId)) {
      const auto found = substitution.types.find(pattern.genericParameterId);
      if (found == substitution.types.end()) {
        substitution.types.emplace(pattern.genericParameterId, actual);
        return true;
      }
      return found->second == actual;
    }
    const bool targetArrayExtent =
        pattern.kind == SemanticType::Array &&
        pattern.arrayLengthParameterId != 0 &&
        isTargetValueParameter(pattern.arrayLengthParameterId);
    if (pattern.kind != actual.kind ||
        pattern.nativeCScalar != actual.nativeCScalar ||
        pattern.classId != actual.classId || pattern.enumId != actual.enumId ||
        pattern.genericParameterId != actual.genericParameterId ||
        pattern.functionId != actual.functionId ||
        pattern.lambdaId != actual.lambdaId ||
        pattern.lambdaParameterCount != actual.lambdaParameterCount ||
        pattern.lambdaCaptureCount != actual.lambdaCaptureCount ||
        pattern.lambdaContext != actual.lambdaContext ||
        pattern.referenceAccess != actual.referenceAccess ||
        pattern.pointerAccess != actual.pointerAccess ||
        pattern.projectionConcept != actual.projectionConcept ||
        pattern.projectionMember != actual.projectionMember ||
        (!targetArrayExtent && pattern.arrayLength != actual.arrayLength) ||
        pattern.valueArguments != actual.valueArguments ||
        pattern.concretePack != actual.concretePack ||
        pattern.arguments.size() != actual.arguments.size()) {
      return false;
    }
    if (targetArrayExtent) {
      if (actual.arrayLengthParameterId != 0) {
        return false;
      }
      const CompileTimeValue length =
          CompileTimeValue::uint64(actual.arrayLength);
      const auto found =
          substitution.values.find(pattern.arrayLengthParameterId);
      if (found == substitution.values.end()) {
        substitution.values.emplace(pattern.arrayLengthParameterId, length);
      } else if (found->second != length) {
        return false;
      }
    } else if (pattern.arrayLengthParameterId !=
               actual.arrayLengthParameterId) {
      return false;
    }
    for (std::size_t index = 0; index < pattern.arguments.size(); ++index) {
      if (!self(self, pattern.arguments[index], actual.arguments[index],
                substitution)) {
        return false;
      }
    }
    return true;
  };

  // Disjoint definitions of one class name form a family; concrete
  // arguments select one definition, whose members are its own.
  const auto selectsOtherClassDefinition = [&](const SemanticType &owner,
                                               ClassId declared) {
    if (owner.kind != SemanticType::Class || owner.classId == 0 ||
        owner.classId > classes.size() || declared == 0 ||
        declared > classes.size() || owner.classId == declared)
      return false;
    const auto family = [&](ClassId id) {
      const ClassId primary = classInfo(id).definitionFamilyPrimary;
      return primary == 0 ? id : primary;
    };
    return family(owner.classId) == family(declared);
  };

  // A forwarding wrapper has the same invocation constraints as its checked
  // callee, expressed in the wrapper's substitution. Preserve the selected
  // call identities: looking up a helper by spelling would make overload
  // selection depend on a different declaration from the one body analysis
  // actually selected. This is contextual selection only; concrete callable
  // instances still undergo their ordinary boundary and body checks.
  const auto contextualRequirements = [&](FunctionId root,
                                          std::size_t parameter,
                                          const GenericSubstitution
                                              &rootSubstitution) {
    std::vector<CallableSignatureRequirement> signatures;
    std::vector<std::pair<FunctionId, std::size_t>> visiting;
    const auto collect = [&](const auto &self, FunctionId function,
                             std::size_t parameterIndex,
                             const GenericSubstitution &substitution) -> bool {
      const std::pair key{function, parameterIndex};
      if (std::find(visiting.begin(), visiting.end(), key) != visiting.end())
        return false;
      const FunctionInfo *info = semanticModel.findFunction(function);
      if (info == nullptr && instanceBaseModel != nullptr)
        info = instanceBaseModel->findFunction(function);
      if (info == nullptr)
        return false;
      // The contract is a body-derived fact: resolve the body first so
      // a deferred or later declaration cannot change which items match.
      requireBodyFacts(*info);
      const CallableParameterContract *current =
          callableParameterContract(function, parameterIndex);
      if (current != nullptr && current->boundary != CallableBoundary::Confined)
        return false;
      visiting.push_back(key);
      std::vector<CallableForwardingRequirement> edges;
      if (current != nullptr) {
        for (auto signature : current->signatures) {
          signature.returnType =
              substituteType(signature.returnType, substitution);
          for (SemanticType &type : signature.parameterTypes)
            type = substituteType(type, substitution);
          signatures.push_back(std::move(signature));
        }
        edges = current->forwardings;
      }
      // Primary body analysis can select a caller before the final
      // forwarding fixed point. Use those same exact pending edges, not
      // an inferred body shape or a library-name exception.
      const auto appendPending = [&](const SemanticModel &model) {
        for (const auto &pending : model.pendingCallableForwardings) {
          if ((pending.source != info->declaration &&
               pending.source != info->bodyDeclaration()) ||
              pending.sourceParameterIndex != parameterIndex)
            continue;
          if (std::none_of(edges.begin(), edges.end(), [&](const auto &edge) {
                return edge.source == pending.call &&
                       edge.function == pending.target &&
                       edge.parameterIndex == pending.targetParameterIndex;
              }))
            edges.push_back(
                {pending.call, pending.target, pending.targetParameterIndex});
        }
      };
      appendPending(semanticModel);
      if (instanceBaseModel != nullptr)
        appendPending(*instanceBaseModel);
      for (const auto &edge : edges) {
        const ResolvedCallInfo *resolved =
            edge.source == nullptr ? nullptr
                                   : semanticModel.findCall(*edge.source);
        if (resolved == nullptr && edge.source != nullptr &&
            instanceBaseModel != nullptr)
          resolved = instanceBaseModel->findCall(*edge.source);
        const CallableForwardingInstance *call = edge.recorded.get();
        std::optional<CallableForwardingInstance> selected;
        if (resolved != nullptr && resolved->function == edge.function)
          call = &selected.emplace(resolved->dispatchOwner,
                                   resolved->typeArguments,
                                   resolved->valueArguments);
        const FunctionInfo *callee = semanticModel.findFunction(edge.function);
        if (callee == nullptr && instanceBaseModel != nullptr)
          callee = instanceBaseModel->findFunction(edge.function);
        if (call == nullptr || callee == nullptr)
          return false;
        const SemanticType owner =
            substituteType(call->dispatchOwner, substitution);
        // A member selected in one class definition belongs to that
        // definition. When the substituted owner selects another definition
        // of the same name, the call reaches a different member whose
        // requirements this edge does not record.
        if (selectsOtherClassDefinition(owner, callee->ownerClass))
          return false;
        GenericSubstitution next = classSubstitution(owner);
        std::size_t typeIndex = 0;
        std::size_t valueIndex = 0;
        for (const auto &generic : callee->genericParameters) {
          if (generic.value) {
            if (valueIndex >= call->valueArguments.size())
              return false;
            next.values.emplace(
                generic.id,
                substituteCompileTimeValue(call->valueArguments[valueIndex++],
                                           substitution.values));
          } else if (generic.pack) {
            std::vector<SemanticType> elements;
            while (typeIndex < call->typeArguments.size())
              elements.push_back(substituteType(
                  call->typeArguments[typeIndex++], substitution));
            next.types.emplace(
                generic.id,
                elements.size() == 1 &&
                        elements.front().kind == SemanticType::TypePack &&
                        !elements.front().concretePack
                    ? elements.front()
                    : SemanticType::concreteTypePack(generic.id,
                                                     std::move(elements)));
          } else {
            if (typeIndex >= call->typeArguments.size())
              return false;
            next.types.emplace(
                generic.id,
                substituteType(call->typeArguments[typeIndex++], substitution));
          }
        }
        if (!self(self, edge.function, edge.parameterIndex, next))
          return false;
      }
      visiting.pop_back();
      return true;
    };
    // Incomplete or cyclic graphs cannot use a partial signature subset
    // to disambiguate. The ordinary unique-item fallback is still valid;
    // its concrete body and invocation are checked before HIR admission.
    if (!collect(collect, root, parameter, rootSubstitution))
      signatures.clear();
    return signatures;
  };

  bool valid = true;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if (!isContextualNativeFunctionArgument(arguments[index])) {
      continue;
    }
    if (index < target.parameterTypes.size() &&
        target.parameterTypes[index].kind == SemanticType::NativeFunction) {
      continue;
    }
    if (const FunctionInfo *info = semanticModel.findFunction(target.id)) {
      requireBodyFacts(*info);
    } else if (instanceBaseModel != nullptr) {
      if (const FunctionInfo *base =
              instanceBaseModel->findFunction(target.id)) {
        requireBodyFacts(*base);
      }
    }
    const CallableParameterContract *contract =
        callableParameterContract(target.id, index);
    const bool threadTask = contract != nullptr &&
                            contract->boundary == CallableBoundary::Owned &&
                            contract->ownedTransport &&
                            contract->ownedTransport->kind ==
                                CallableOwnedTransportKind::ThreadTask;

    const std::optional<Symbol> source =
        resolveExpressionSymbol(arguments[index]);
    std::vector<std::pair<const CallableCandidate *, GenericSubstitution>>
        matches;
    if (source) {
      for (const CallableCandidate &candidate : source->overloads) {
        if (!functionItemCandidateIsEligible(candidate)) {
          continue;
        }
        GenericSubstitution substitution = baseSubstitution;
        // The candidate's exact item type is known before checking a result
        // projection which may itself depend on that callable parameter.
        // Bind it first, then compare the fully substituted contract. This
        // does not infer a callable from its desired return type.
        const SemanticType candidateItem = SemanticType::functionItemType(
            candidate.id, candidate.returnType, candidate.parameterTypes);
        if (!target.parameterPack && index < target.parameterTypes.size() &&
            !inferOuter(inferOuter, target.parameterTypes[index], candidateItem,
                        substitution)) {
          continue;
        }
        bool matchesContract = true;
        if (threadTask) {
          SemanticType result = contract->ownedTransport->destinationType;
          result = substituteType(result, substitution);
          matchesContract = candidate.parameterTypes.empty() &&
                            exactMatch(exactMatch, result, candidate.returnType,
                                       substitution);
        } else {
          for (const CallableSignatureRequirement &signature :
               contextualRequirements(target.id, index, substitution)) {
            const SemanticType requiredResult =
                substituteType(signature.returnType, substitution);
            if (!callableCapabilitySatisfies(CallableInvocationCapability::Read,
                                             signature.capability) ||
                (!signature.inferResultFromInstantiation &&
                 !exactMatch(exactMatch, requiredResult, candidate.returnType,
                             substitution) &&
                 !callableReferenceResultReadsValue(requiredResult,
                                                    candidate.returnType))) {
              matchesContract = false;
              break;
            }
            std::vector<SemanticType> substitutedArguments;
            for (const SemanticType &parameter : signature.parameterTypes) {
              substitutedArguments.push_back(
                  substituteType(parameter, substitution));
            }
            // A recorded call has no expressions here, only their places.
            const bool recorded =
                signature.source == nullptr &&
                signature.places.size() == substitutedArguments.size();
            std::vector<std::size_t> written;
            auto concreteArguments =
                signature.source == nullptr
                    ? std::nullopt
                    : concreteCallArguments(substitutedArguments,
                                            signature.source->arguments());
            if (recorded) {
              static const ExprPtr unchecked;
              concreteArguments.emplace();
              for (std::size_t at = 0; at < substitutedArguments.size(); ++at) {
                if (!appendConcreteCallArgument(substitutedArguments[at],
                                                unchecked,
                                                *concreteArguments)) {
                  concreteArguments.reset();
                  break;
                }
                written.resize(concreteArguments->size(), at);
              }
            }
            if (!concreteArguments &&
                (signature.source != nullptr || recorded) &&
                std::any_of(substitutedArguments.begin(),
                            substitutedArguments.end(),
                            [](const SemanticType &argument) {
                              return argument.kind == SemanticType::TypePack &&
                                     !argument.concretePack;
                            })) {
              // An open forwarding pack cannot select among overloads by
              // arity. Only a unique eligible item can survive this primary
              // check; its concrete invocation is revalidated per instance,
              // exactly as when the item is first bound to an auto local.
              continue;
            }
            if (!concreteArguments ||
                concreteArguments->size() != candidate.parameterTypes.size()) {
              matchesContract = false;
              break;
            }
            for (std::size_t parameter = 0;
                 parameter < concreteArguments->size(); ++parameter) {
              const auto &argument = (*concreteArguments)[parameter];
              if (!(argument.forwardedPackElement
                        ? forwardedPackArgumentMatches(
                              candidate.parameterTypes[parameter],
                              argument.type)
                    : recorded
                        ? callArgumentMatches(
                              candidate.parameterTypes[parameter],
                              argument.type, nullptr,
                              signature.places[written[parameter]], false)
                        : callArgumentMatches(
                              candidate.parameterTypes[parameter],
                              argument.type, *argument.expression))) {
                matchesContract = false;
                break;
              }
            }
            if (!matchesContract) {
              break;
            }
          }
        }
        if (!matchesContract) {
          continue;
        }
        const SemanticType item = SemanticType::functionItemType(
            candidate.id, candidate.returnType, candidate.parameterTypes);
        if (target.parameterPack && index >= fixedParameterCount(target)) {
          // A contextual name supplies one concrete pack element, not a new
          // formal parameter. Preserve the other independently deduced items
          // and account for preceding expanded source arguments.
          const GenericParameterInfo *pack = packGenericParameter(target);
          if (pack == nullptr)
            continue;
          auto found = substitution.types.find(pack->id);
          if (found == substitution.types.end() ||
              found->second.kind != SemanticType::TypePack ||
              !found->second.concretePack)
            continue;
          std::vector<SemanticType> preceding;
          for (std::size_t before = fixedParameterCount(target); before < index;
               ++before)
            SemanticType::appendExpandedArgument(preceding,
                                                 analysis.types[before]);
          if (preceding.size() >= found->second.arguments.size())
            continue;
          SemanticType &element = found->second.arguments[preceding.size()];
          if (element != SemanticType::Unknown && element != item)
            continue;
          element = item;
        } else {
          if (index >= target.parameterTypes.size() ||
              !inferOuter(inferOuter, target.parameterTypes[index], item,
                          substitution))
            continue;
        }
        matches.emplace_back(&candidate, std::move(substitution));
      }
    }
    if (matches.size() != 1) {
      if (diagnose) {
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2090", DiagnosticPhase::Semantics,
            expressionToken(arguments[index]),
            matches.empty()
                ? "No eligible namespace-scope GTI function overload "
                  "exactly matches the required callable signature."
                : "The function item is ambiguous; " +
                      std::to_string(matches.size()) +
                      " overloads exactly match the required callable "
                      "signature.");
        diagnostic.hints.emplace_back(
            "Use one non-generic namespace-scope GTI function whose exact "
            "parameters and result match the selected callable contract. "
            "An unsafe function cannot become a safe function item.");
        if (source) {
          for (const CallableCandidate &candidate : source->overloads) {
            if (candidate.declaration != nullptr) {
              diagnostic.related.push_back(
                  {tokenSpan(candidate.declaration->name()),
                   "Candidate: " + functionSignatureSpelling(candidate)});
            }
          }
        }
        diagnostics.emplace_back(std::move(diagnostic));
      }
      valid = false;
      continue;
    }
    const CallableCandidate &selected = *matches.front().first;
    baseSubstitution = std::move(matches.front().second);
    analysis.types[index] = SemanticType::functionItemType(
        selected.id, selected.returnType, selected.parameterTypes);
  }
  return valid;
}

auto SemanticVisitor::Impl::isContextualCallableResultArgument(
    const ExprPtr &expression) const -> bool {
  const Call *call = directCall(expression);
  if (call == nullptr)
    return false;

  // Inspect declaration types only. Evaluating the receiver here would move
  // ownership or create loans before the selected call analyzes its arguments.
  const auto receiverType = [&](const auto &self,
                                const ExprPtr &receiver) -> SemanticType {
    if (receiver == nullptr)
      return SemanticType::Unknown;
    if (const auto *group = exprAs<Grouping>(receiver.get()))
      return self(self, group->expression());
    if (const Call *move = directCall(receiver)) {
      const auto candidate = intrinsicCandidate(move->callee());
      if (candidate && candidate->record().intrinsic == IntrinsicKind::Move &&
          move->arguments().size() == 1)
        return self(self, move->arguments().front());
      return SemanticType::Unknown;
    }
    if (isThisObject(receiver) && currentClass)
      return SemanticType::classType(*currentClass);
    if (const auto *member = exprAs<Get>(receiver.get());
        member && member->access().kind == TokenKind::DOT) {
      SemanticType owner = self(self, member->object());
      if (owner.kind == SemanticType::Reference &&
          owner.arguments.size() == 1) {
        SemanticType referent = owner.arguments.front();
        owner = std::move(referent);
      }
      if (const MemberInfo *field = findMember(owner, member->name()))
        return substituteSymbol(field->symbol, owner).type;
      return SemanticType::Unknown;
    }
    const auto symbol = resolveExpressionSymbol(receiver);
    return symbol ? symbol->type : SemanticType::Unknown;
  };
  const SemanticType type = receiverType(receiverType, call->callee());
  return type.kind == SemanticType::TypeParameter ||
         (type.kind == SemanticType::Reference && type.arguments.size() == 1 &&
          type.arguments.front().kind == SemanticType::TypeParameter);
}

auto SemanticVisitor::Impl::analyzeContextualCallArguments(
    const ExprList &arguments,
    std::span<const std::optional<ResultUseStep>> uses)
    -> ContextualCallArguments {
  ContextualCallArguments result;
  result.types.reserve(arguments.size());
  result.deferred.reserve(arguments.size());
  bool deferred = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const ExprPtr &argument = arguments[index];
    // A known struct destination can be checked now. In particular a
    // later argument may still supply an unrelated generic parameter.
    if (!deferred && isDesignatedArgument(argument) && index < uses.size() &&
        uses[index]) {
      const auto &targets = uses[index]->targets;
      if (!targets.empty() && targets.front().kind == SemanticType::Class &&
          !containsOpenTypeParameter(targets.front()) &&
          std::all_of(targets.begin(), targets.end(), [&](const auto &target) {
            return target == targets.front();
          })) {
        result.types.push_back(analyzeInitializer(argument, targets.front()));
        result.deferred.push_back(false);
        continue;
      }
    }
    deferred = deferred || isDesignatedArgument(argument) ||
               isContextualArrayArgument(argument) ||
               isContextualCallableResultArgument(argument);
    // A namespace function name has no evaluation effects. Its selection may
    // wait for the exact signature without postponing later ordinary arguments
    // whose types are needed to deduce a pack. Effectful contextual producers
    // still defer their entire suffix; HIR/MIR retain source evaluation order.
    const bool argumentDeferred =
        deferred || isContextualNativeFunctionArgument(argument);
    result.deferred.emplace_back(argumentDeferred);
    if (argumentDeferred) {
      result.types.emplace_back(SemanticType::Unknown);
      continue;
    }
    std::optional<ResultUseScope> argumentUse;
    if (index < uses.size() && uses[index] && consultsResultUse(argument.get()))
      argumentUse.emplace(*this, argument.get(),
                          std::vector<ResultUseStep>{*uses[index]},
                          ResultUseAccess::Unknown);
    result.types.emplace_back(analyze(argument));
  }
  return result;
}

bool SemanticVisitor::Impl::resumeDeferredConstructorArguments(
    const Call &expr, ContextualCallArguments &analysis) {
  bool contextualArrayTail = false;
  for (std::size_t index = 0; index < expr.arguments().size(); ++index) {
    contextualArrayTail =
        contextualArrayTail || isDesignatedArgument(expr.arguments()[index]) ||
        isContextualArrayArgument(expr.arguments()[index]) ||
        isContextualCallableResultArgument(expr.arguments()[index]);
    if (!contextualArrayTail && analysis.deferred[index])
      analysis.types[index] = analyze(expr.arguments()[index]);
  }
  return contextualArrayTail;
}

auto SemanticVisitor::Impl::contextualCallArgumentPotentiallyMatches(
    const SemanticType &parameter, const SemanticType &argument,
    const ExprPtr &expression, bool deferred) const -> bool {
  if (!deferred) {
    return callArgumentMatches(parameter, argument, expression);
  }
  // Do not evaluate fields speculatively or use their names to rank
  // overloads. Only a by-value struct parameter can supply this context.
  if (isDesignatedArgument(expression)) {
    const auto *record =
        parameter.kind == SemanticType::Class ? classInfo(parameter) : nullptr;
    return record && record->kind == ClassKind::Struct &&
           record->designatedConstructor.has_value();
  }
  if (isContextualArrayArgument(expression)) {
    const auto *initializer = exprAs<ArrayInitializer>(expression.get());
    return parameter.kind == SemanticType::Array &&
           parameter.arrayLengthParameterId == 0 &&
           (initializer == nullptr || initializer->elements().empty() ||
            initializer->elements().size() == parameter.arrayLength);
  }
  if (isContextualNativeFunctionArgument(expression)) {
    if (parameter.kind != SemanticType::NativeFunction &&
        parameter.kind != SemanticType::FunctionItem) {
      return false;
    }
    if (parameter.kind == SemanticType::FunctionItem) {
      const std::optional<Symbol> symbol = resolveExpressionSymbol(expression);
      return symbol && parameter.hasFunctionItemShape() &&
             std::any_of(symbol->overloads.begin(), symbol->overloads.end(),
                         [&](const CallableCandidate &candidate) {
                           return candidate.id == parameter.functionId &&
                                  functionItemCandidateIsEligible(candidate);
                         });
    }
    const std::optional<Symbol> symbol = resolveExpressionSymbol(expression);
    return symbol &&
           matchingNativeFunctionCandidates(*symbol, parameter).size() == 1;
  }
  return true;
}

auto SemanticVisitor::Impl::finishContextualCallArguments(
    const std::vector<SemanticType> &parameterTypes, const ExprList &arguments,
    ContextualCallArguments &analysis, const Token &location,
    std::string_view callable) -> bool {
  if (parameterTypes.size() < arguments.size() ||
      analysis.types.size() != arguments.size() ||
      analysis.deferred.size() != arguments.size()) {
    return false;
  }
  bool valid = true;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if (!analysis.deferred[index]) {
      continue;
    }
    const SemanticType &parameter = parameterTypes[index];
    const bool freshFunctionItem =
        parameter.kind == SemanticType::Reference &&
        parameter.referenceAccess == AccessMode::ReadOnly &&
        parameter.arguments.size() == 1 &&
        parameter.arguments.front().kind == SemanticType::FunctionItem &&
        parameter.arguments.front() == analysis.types[index] &&
        isContextualNativeFunctionArgument(arguments[index]);
    if (isDesignatedArgument(arguments[index])) {
      analysis.types[index] = analyzeInitializer(arguments[index], parameter);
      if (analysis.types[index] == SemanticType::Unknown)
        valid = false;
    } else if (isContextualArrayArgument(arguments[index])) {
      if (parameter.kind != SemanticType::Array ||
          parameter.arrayLengthParameterId != 0) {
        report(expressionToken(arguments[index]),
               "A brace argument requires one exact fixed-array parameter "
               "type from the selected callable.",
               "GTI-S2015");
        analysis.types[index] = SemanticType::Unknown;
        valid = false;
        continue;
      }
      analysis.types[index] = analyzeInitializer(arguments[index], parameter);
    } else if (isContextualNativeFunctionArgument(arguments[index])) {
      if (parameter.kind != SemanticType::NativeFunction &&
          parameter.kind != SemanticType::FunctionItem && !freshFunctionItem) {
        report(expressionToken(arguments[index]),
               "A function name argument requires one exact callable or "
               "named native-function context from the selected target.",
               "GTI-S2090");
        analysis.types[index] = SemanticType::Unknown;
        valid = false;
        continue;
      }
      analysis.types[index] = analyzeInitializer(
          arguments[index],
          freshFunctionItem ? parameter.arguments.front() : parameter);
    } else if (const std::optional<IntegerConstant> literal =
                   isInteger(parameter) &&
                           isContextualIntegerLiteral(arguments[index].get())
                       ? integerConstant(arguments[index].get())
                       : std::nullopt;
               literal && integerFits(parameter, *literal)) {
      // A literal deferred behind a brace argument matched every candidate;
      // it adopts the selected parameter type as a direct argument would.
      analysis.types[index] =
          analyzeContextualIntegerOperand(arguments[index], parameter);
    } else if (isInteger(parameter) &&
               isContextualIntegerArithmetic(arguments[index].get())) {
      analysis.types[index] = analyzeInitializer(arguments[index], parameter);
    } else {
      analysis.types[index] =
          analyzeExpectedCallableResult(arguments[index], parameter);
    }
    if (analysis.types[index] != SemanticType::Unknown &&
        parameter != SemanticType::Unknown &&
        !callArgumentMatches(parameter, analysis.types[index],
                             arguments[index]) &&
        !(freshFunctionItem &&
          analysis.types[index] == parameter.arguments.front() &&
          freshTemporaryValue(arguments[index]).eligible)) {
      reportCallArgumentMismatch(index, parameter, analysis.types[index],
                                 arguments[index], callable);
      valid = false;
    }
  }
  (void)location;
  return valid;
}

auto SemanticVisitor::Impl::callArgumentRejectedByOwnership(
    const SemanticType &parameter, const SemanticType &argument,
    const ExprPtr &expression) const -> bool {
  if (expression == nullptr || parameter != argument ||
      parameter.kind == SemanticType::Reference ||
      parameter.kind == SemanticType::TypePack) {
    return false;
  }
  const ExpressionInfo *info = semanticModel.findExpression(*expression);
  if (info == nullptr) {
    return false;
  }
  const SemanticTypeTraits traits = typeTraits(argument);
  return (info->category == ValueCategory::Value && !traits.movable) ||
         (info->category == ValueCategory::Place && !traits.copyable);
}

auto SemanticVisitor::Impl::callArgumentMatches(const SemanticType &parameter,
                                                const SemanticType &argument,
                                                const ExprPtr &expression,
                                                bool allowValueAssignment) const
    -> bool {
  const ExpressionInfo *info =
      expression ? semanticModel.findExpression(*expression) : nullptr;
  return callArgumentMatches(
      parameter, argument, expression.get(),
      info ? std::optional(CallableArgumentPlace{info->category, info->access})
           : std::nullopt,
      allowValueAssignment);
}

auto SemanticVisitor::Impl::callArgumentMatches(
    const SemanticType &parameter, const SemanticType &argument,
    const Expr *expression, const std::optional<CallableArgumentPlace> &place,
    bool allowValueAssignment) const -> bool {
  if (parameter == SemanticType::Unknown || argument == SemanticType::Unknown) {
    return true;
  }
  if (parameter.kind == SemanticType::TypePack &&
      argument.kind == SemanticType::TypePack && parameter.concretePack &&
      argument.concretePack &&
      parameter.arguments.size() == argument.arguments.size()) {
    for (std::size_t index = 0; index < parameter.arguments.size(); ++index)
      if (!forwardedPackArgumentMatches(parameter.arguments[index],
                                        argument.arguments[index]))
        return false;
    return true;
  }
  if (parameter.kind != SemanticType::Reference) {
    if (parameter == SemanticType::CString) {
      return argument == SemanticType::CString ||
             argument == SemanticType::StringView ||
             argument == SemanticType::NullPtr;
    }
    if (parameter.kind == SemanticType::RawPointer) {
      return isAssignable(parameter, argument, expression);
    }
    if (parameter.kind == SemanticType::NativeFunction) {
      return isAssignable(parameter, argument, expression);
    }
    if (parameter == argument && place &&
        parameter.kind != SemanticType::TypePack) {
      const SemanticTypeTraits traits = typeTraits(parameter);
      if ((place->category == ValueCategory::Value && !traits.movable) ||
          (place->category == ValueCategory::Place && !traits.copyable)) {
        return false;
      }
    }
    return allowValueAssignment ? isAssignable(parameter, argument, expression)
                                : parameter == argument;
  }
  if (parameter.arguments.size() != 1) {
    return false;
  }
  const SemanticType &referent = parameter.arguments[0];
  if (referent != argument && !isPublicBaseConversion(argument, referent)) {
    return false;
  }
  if (!place || place->category != ValueCategory::Place) {
    return false;
  }
  return parameter.referenceAccess != AccessMode::Mutable ||
         place->access == AccessMode::Mutable;
}

auto SemanticVisitor::Impl::ephemeralBorrowResultSupported(
    const CallableCandidate &function,
    std::optional<std::size_t> temporaryParameter) const -> bool {
  // Untracked addresses never establish a safe escape boundary.
  if (function.returnType.kind == SemanticType::RawPointer ||
      function.returnType.kind == SemanticType::NativeFunction ||
      function.returnType.kind == SemanticType::CString)
    return false;
  const bool borrowed = function.returnBorrowOrigin != BorrowOriginKind::None ||
                        function.returnType.kind == SemanticType::Reference ||
                        function.returnType.kind == SemanticType::StringView ||
                        containsBorrowedState(function.returnType);
  if (!borrowed)
    return true;
  if (!temporaryParameter)
    return false;
  if (function.returnBorrowOrigin == BorrowOriginKind::None) {
    const FunctionInfo *declaration = semanticModel.findFunction(function.id);
    if (!declaration && instanceBaseModel)
      declaration = instanceBaseModel->findFunction(function.id);
    if (!declaration)
      return false;
    // Use the same concrete return contract query as instance analysis and
    // selected call publication. A generic moved result transports exactly
    // its by-value parameter's dependencies, not the observer parameters.
    const auto summary = functionReturnBorrowSummary(
        function.returnType, function.parameterTypes, function.ownerClass,
        function.staticMember, function.record().intrinsic,
        exactMovedReturnParameter(*declaration), false, function.declaration);
    if (summary.origin == BorrowOriginKind::None)
      return false;
    CallableCandidate concrete = function;
    concrete.returnBorrowOrigin = summary.origin;
    concrete.returnBorrowParameter = summary.parameter;
    concrete.returnBorrowParameters = summary.parameters;
    concrete.returnBorrowFields = summary.fields;
    return ephemeralBorrowResultSupported(concrete, temporaryParameter);
  }
  // Results may retain other caller-owned inputs, never this argument's
  // full-expression temporary storage.
  if (function.returnBorrowOrigin == BorrowOriginKind::Argument &&
      (function.returnBorrowParameter == *temporaryParameter ||
       std::find(function.returnBorrowParameters.begin(),
                 function.returnBorrowParameters.end(),
                 *temporaryParameter) != function.returnBorrowParameters.end()))
    return false;
  return std::none_of(function.returnBorrowFields.begin(),
                      function.returnBorrowFields.end(),
                      [&](const auto &field) {
                        return field.origin == BorrowOriginKind::None ||
                               (field.origin == BorrowOriginKind::Argument &&
                                field.parameter == *temporaryParameter);
                      });
}

auto SemanticVisitor::Impl::ephemeralBorrowTargetSupported(
    const CallableCandidate &function,
    std::optional<std::size_t> temporaryParameter) const -> bool {
  if (function.id == 0 || function.declaration == nullptr ||
      function.bodyDeclaration()->body() == nullptr ||
      function.declaration->runtimeBinding() ||
      function.declaration->hasCLinkage() ||
      function.record().intrinsic != IntrinsicKind::None ||
      !ephemeralBorrowResultSupported(function, temporaryParameter)) {
    return false;
  }
  const FunctionInfo *target = semanticModel.findFunction(function.id);
  if (target == nullptr && instanceBaseModel != nullptr) {
    target = instanceBaseModel->findFunction(function.id);
  }
  return target != nullptr && target->linkage == LanguageLinkage::Gti &&
         target->declaration != nullptr &&
         target->bodyDeclaration()->body() != nullptr;
}

auto SemanticVisitor::Impl::ephemeralTemporaryArgumentMatches(
    const CallableCandidate &function, const SemanticType &parameter,
    const SemanticType &argument, const ExprPtr &expression,
    std::size_t parameterIndex) -> bool {
  // Borrowed generic results may transport a moved by-value parameter.
  // Resolve its body before asking the shared return-contract query, just
  // as selected-call publication does, so import and call order cannot
  // decide whether the temporary observer parameter is accepted.
  if (function.returnBorrowOrigin == BorrowOriginKind::None &&
      containsBorrowedState(function.returnType)) {
    const FunctionInfo *target = semanticModel.findFunction(function.id);
    if (!target && instanceBaseModel)
      target = instanceBaseModel->findFunction(function.id);
    if (target) {
      requireBodyFacts(*target);
    }
  }
  return ephemeralBorrowTargetSupported(function, parameterIndex) &&
         temporaryReadBorrowArgumentMatches(parameter, argument, expression);
}

auto SemanticVisitor::Impl::temporaryReadBorrowArgumentMatches(
    const SemanticType &parameter, const SemanticType &argument,
    const ExprPtr &expression) -> bool {
  if (parameter.kind != SemanticType::Reference ||
      parameter.referenceAccess != AccessMode::ReadOnly ||
      parameter.arguments.size() != 1 ||
      parameter.arguments.front() != argument ||
      !isTemporaryBorrowReferentType(argument) || !expression) {
    return false;
  }
  if (argument.kind == SemanticType::FunctionItem &&
      isContextualNativeFunctionArgument(expression)) {
    // Overload viability carries the selected item type locally. Do not publish
    // a selection into the shared model until the enclosing call is selected.
    // Only an actual namespace function name can supply this fresh item; a
    // stored item, explicit move, or factory result is not a fresh producer.
    const auto source = resolveExpressionSymbol(expression);
    if (!source || source->type != SemanticType::Function)
      return false;
    return std::any_of(source->overloads.begin(), source->overloads.end(),
                       [&](const CallableCandidate &candidate) {
                         return functionItemCandidateIsEligible(candidate) &&
                                SemanticType::functionItemType(
                                    candidate.id, candidate.returnType,
                                    candidate.parameterTypes) == argument;
                       });
  }
  if (semanticModel.findContextualConstruction(*expression)) {
    const auto assessment = freshTemporaryBorrowValue(expression, true);
    return assessment.eligible && assessment.type == argument;
  }
  // An explicit move transfers a whole local into a temporary owned by the
  // enclosing full expression, exactly as a moved receiver is; the call
  // borrows that temporary.
  if (const ExprPtr *moved = explicitMoveSource(expression)) {
    const Expr *source = moved->get();
    while (const auto *grouping = exprAs<Grouping>(source))
      source = grouping->expression().get();
    const ExpressionInfo *info = semanticModel.findExpression(*expression);
    const ClassInfo *record =
        argument.kind == SemanticType::Class ? classInfo(argument) : nullptr;
    return exprAs<Variable>(source) != nullptr && info != nullptr &&
           info->category == ValueCategory::Value && info->type == argument &&
           info->traits.movable && !info->traits.containsBorrowedState &&
           (isPassiveScalarValueType(argument) ||
            argument.kind == SemanticType::Enum ||
            argument.kind == SemanticType::Lambda ||
            (record != nullptr && (record->kind == ClassKind::Class ||
                                   record->kind == ClassKind::Struct)));
  }
  const FreshTemporaryValueAssessment assessment =
      freshTemporaryBorrowValue(expression, true);
  return assessment.eligible && assessment.type == argument;
}

auto SemanticVisitor::Impl::functionCallArgumentMatch(
    const CallableCandidate &function, std::size_t index,
    const SemanticType &argument, const ExprPtr &expression, bool deferred)
    -> CallArgumentMatchKind {
  if (index >= function.parameterTypes.size()) {
    return CallArgumentMatchKind::Mismatch;
  }
  const SemanticType &parameter = function.parameterTypes[index];
  if (function.record().macroExpansion) {
    const SemanticType &value = argument.kind == SemanticType::Reference &&
                                        argument.arguments.size() == 1
                                    ? argument.arguments.front()
                                    : argument;
    // Expression parameters are not an eager copy/move boundary. Their
    // actual uses in the expansion perform ordinary ownership checking.
    if (parameter == value || parameter == SemanticType::Unknown ||
        value == SemanticType::Unknown ||
        (value.kind == SemanticType::TypePack &&
         forwardedPackArgumentMatches(parameter, value)))
      return CallArgumentMatchKind::Exact;
    if (!deferred &&
        contextualIntegerLiteralArgumentFits(parameter, value, expression))
      return CallArgumentMatchKind::ContextualIntegerLiteral;
    return CallArgumentMatchKind::Mismatch;
  }
  if (contextualCallArgumentPotentiallyMatches(parameter, argument, expression,
                                               deferred)) {
    return CallArgumentMatchKind::Exact;
  }
  const auto *itemContract = argument.kind == SemanticType::FunctionItem
                                 ? callableParameterContract(function.id, index)
                                 : nullptr;
  // A fresh item binds for the call as a lambda does: a contract that is
  // not yet final is provisional, and finalization proves it confined.
  if ((!deferred || argument.kind == SemanticType::FunctionItem) &&
      (argument.kind != SemanticType::FunctionItem || itemContract == nullptr ||
       itemContract->boundary == CallableBoundary::Confined) &&
      ephemeralTemporaryArgumentMatches(function, parameter, argument,
                                        expression, index)) {
    return CallArgumentMatchKind::EphemeralReadBorrow;
  }
  if (!deferred &&
      contextualIntegerLiteralArgumentFits(parameter, argument, expression)) {
    return CallArgumentMatchKind::ContextualIntegerLiteral;
  }
  return CallArgumentMatchKind::Mismatch;
}

auto SemanticVisitor::Impl::contextualIntegerLiteralArgumentFits(
    const SemanticType &parameter, const SemanticType &argument,
    const ExprPtr &expression) -> bool {
  if (!expression || semanticModel.findMacroIntegerLiteralType(*expression) ||
      parameter == argument || !isInteger(parameter) || !isInteger(argument))
    return false;
  const auto value = contextualIntegerConstant(expression.get());
  return value && integerFits(parameter, *value);
}

auto SemanticVisitor::Impl::adoptContextualIntegerLiteralArgument(
    const ExprPtr &expression, const SemanticType &parameter) -> SemanticType {
  // The selected candidate's parameter type is the literal's type. The same
  // operand retyping that `value == 0` uses records it for HIR; the value was
  // proved to fit when the candidate became viable.
  return analyzeContextualIntegerOperand(expression, parameter);
}

auto SemanticVisitor::Impl::adoptContextualIntegerLiteralArguments(
    std::span<const SemanticType> parameterTypes, const ExprList &arguments,
    std::vector<SemanticType> &argumentTypes,
    std::span<const std::size_t> indices) -> void {
  for (const std::size_t index : indices) {
    if (index >= parameterTypes.size() || index >= arguments.size() ||
        index >= argumentTypes.size()) {
      continue;
    }
    argumentTypes[index] = adoptContextualIntegerLiteralArgument(
        arguments[index], parameterTypes[index]);
  }
}

auto SemanticVisitor::Impl::adoptFittingContextualIntegerLiteralArguments(
    std::span<const SemanticType> parameterTypes, const ExprList &arguments,
    std::vector<SemanticType> &argumentTypes, const std::vector<bool> *deferred)
    -> void {
  // A callee with one signature has no candidate tiers: each literal argument
  // that fits its parameter adopts that parameter type.
  const std::size_t count =
      std::min({parameterTypes.size(), arguments.size(), argumentTypes.size()});
  for (std::size_t index = 0; index < count; ++index) {
    if ((deferred != nullptr && index < deferred->size() &&
         (*deferred)[index]) ||
        !contextualIntegerLiteralArgumentFits(
            parameterTypes[index], argumentTypes[index], arguments[index])) {
      continue;
    }
    argumentTypes[index] = adoptContextualIntegerLiteralArgument(
        arguments[index], parameterTypes[index]);
  }
}

auto SemanticVisitor::Impl::appendContextualIntegerLiteralAmbiguityHint(
    std::span<const std::size_t> indices) -> void {
  if (diagnostics.empty() || indices.empty()) {
    return;
  }
  std::string positions;
  for (const std::size_t index : indices) {
    if (!positions.empty()) {
      positions += ", ";
    }
    positions += std::to_string(index + 1);
  }
  diagnostics.back().hints.emplace_back(
      "Integer literal argument " + positions +
      " fits more than one candidate parameter type; GTI does not rank "
      "candidates, so convert the literal explicitly, such as "
      "'uint64_t(value)'.");
}

auto SemanticVisitor::Impl::reportCallArgumentMismatch(
    std::size_t index, const SemanticType &parameter,
    const SemanticType &argument, const ExprPtr &expression,
    std::string_view callable, const CallableCandidate *function) -> void {
  const std::string argumentLabel = callable == "Function"
                                        ? "Argument "
                                        : std::string(callable) + " argument ";
  if (parameter.kind == SemanticType::NativeFunction &&
      isContextualNativeFunctionArgument(expression)) {
    if (const auto symbol = resolveExpressionSymbol(expression);
        symbol && symbol->type == SemanticType::Function) {
      (void)analyzeNativeFunctionItem(*expression, *symbol, parameter,
                                      expressionToken(expression));
      return;
    }
  }
  if (parameter.kind == SemanticType::Reference &&
      parameter.arguments.size() == 1 && parameter.arguments[0] == argument &&
      expression) {
    const ExpressionInfo *info = semanticModel.findExpression(*expression);
    if (info == nullptr || info->category != ValueCategory::Place) {
      std::string reason = argumentLabel + std::to_string(index + 1) +
                           " cannot bind a reference to a temporary.";
      if (parameter.referenceAccess == AccessMode::Mutable) {
        reason = argumentLabel + std::to_string(index + 1) +
                 " cannot bind a mutable reference to a temporary.";
      } else if (isTemporaryBorrowReferentType(argument)) {
        const FreshTemporaryValueAssessment assessment =
            freshTemporaryBorrowValue(expression, true);
        if (assessment.eligible && function != nullptr &&
            !ephemeralBorrowTargetSupported(*function, index)) {
          reason = !ephemeralBorrowResultSupported(*function, index)
                       ? argumentLabel + std::to_string(index + 1) +
                             " cannot borrow a temporary because the "
                             "selected function may retain this argument in "
                             "its returned reference or borrowed value."
                       : argumentLabel + std::to_string(index + 1) +
                             " cannot borrow a temporary through a native, "
                             "callback, unresolved, or declaration-only "
                             "call target.";
        } else {
          switch (assessment.failure) {
          case FreshTemporaryValueFailure::ExplicitMove:
            reason = argumentLabel + std::to_string(index + 1) +
                     " is an explicit move from existing storage, not a "
                     "fresh temporary value.";
            break;
          case FreshTemporaryValueFailure::BorrowedState:
          case FreshTemporaryValueFailure::UnstableBorrowOwner:
            reason = argumentLabel + std::to_string(index + 1) +
                     " contains tracked borrowed state and cannot be "
                     "borrowed as a temporary argument.";
            break;
          case FreshTemporaryValueFailure::NonConcreteRecord:
            reason = argumentLabel + std::to_string(index + 1) +
                     " is not a concrete class or struct temporary.";
            break;
          case FreshTemporaryValueFailure::UnsupportedProducer:
            reason = argumentLabel + std::to_string(index + 1) +
                     " is not a supported fresh value producer with a "
                     "proven lifetime and dependency contract.";
            break;
          case FreshTemporaryValueFailure::None:
          case FreshTemporaryValueFailure::NotClassValue:
            break;
          }
        }
      }
      Diagnostic diagnostic =
          makeDiagnostic("GTI-S2017", DiagnosticPhase::Semantics,
                         expressionToken(expression), std::move(reason));
      if (function != nullptr && function->declaration != nullptr &&
          !ephemeralBorrowTargetSupported(*function, index)) {
        diagnostic.related.push_back(
            {tokenSpan(function->declaration->name()),
             "Selected function's result and linkage contract is declared "
             "here."});
      }
      diagnostic.hints.emplace_back(
          "Bind the value to a local before passing it when it must outlive "
          "one call or falls outside the bounded fresh-value producer "
          "family.");
      diagnostics.emplace_back(std::move(diagnostic));
      return;
    }
    if (parameter.referenceAccess == AccessMode::Mutable &&
        info->access != AccessMode::Mutable) {
      report(expressionToken(expression),
             argumentLabel + std::to_string(index + 1) +
                 " requires a mutable value for parameter '" +
                 typeSpelling(parameter) + "'.",
             "GTI-S2017");
      return;
    }
  }
  // A named value reaching a by-value parameter is copied. Relate the
  // parameter that takes it by value and, when that parameter's type is
  // deduced from the argument and the value's type offers a public read-only
  // view, name that borrowing alternative.
  const auto annotateByValueCopy = [&]() {
    Diagnostic &diagnostic = diagnostics.back();
    const FunctionDecl *declaration =
        function != nullptr ? function->declaration : nullptr;
    bool deduced = false;
    if (declaration != nullptr && !declaration->parameters().empty()) {
      const auto &parameters = declaration->parameters();
      const std::size_t declaredIndex =
          parameters.back().pack && index + 1 >= parameters.size()
              ? parameters.size() - 1
              : index;
      const Parameter *declared = declaredIndex < parameters.size()
                                      ? &parameters[declaredIndex]
                                      : nullptr;
      if (declared != nullptr && function->declarationRecord != nullptr &&
          declaredIndex < function->record().parameterTypes.size()) {
        const SemanticType::Kind kind =
            function->record().parameterTypes[declaredIndex].kind;
        deduced = kind == SemanticType::TypeParameter ||
                  kind == SemanticType::TypePack;
      }
      if (declared != nullptr)
        diagnostic.related.push_back(
            {tokenSpan(declared->name),
             declared->pack ? "Parameter pack '" + declared->name.lexeme +
                                  "' takes each argument by value, so a named "
                                  "argument is copied into it."
                            : "Parameter '" + declared->name.lexeme +
                                  "' takes its argument by value."});
    }
    const ClassInfo *owner = deduced ? classInfo(argument) : nullptr;
    if (owner == nullptr)
      return;
    const auto member = owner->members.find("view");
    if (member == owner->members.end() ||
        member->second.access != AccessModifier::Public)
      return;
    const Symbol concrete = substituteSymbol(member->second.symbol, argument);
    const bool readOnlyView = std::any_of(
        concrete.overloads.begin(), concrete.overloads.end(),
        [](const CallableCandidate &candidate) {
          return candidate.declarationRecord != nullptr &&
                 candidate.parameterTypes.empty() && !candidate.staticMember &&
                 candidate.record().genericParameters.empty() &&
                 !candidate.record().requiresUnsafe &&
                 candidate.receiverMutability == ReceiverMutability::ReadOnly;
        });
    if (!readOnlyView)
      return;
    const Expr *source = expression.get();
    while (const auto *grouping = exprAs<Grouping>(source))
      source = grouping->expression().get();
    const auto *variable = exprAs<Variable>(source);
    const std::string spelling =
        variable != nullptr ? variable->name().lexeme : std::string("value");
    diagnostic.hints.emplace_back("Pass '" + spelling +
                                  ".view()' to borrow the value instead when "
                                  "the callee accepts its view type.");
  };
  if (isMoveOnlyOwnerType(parameter) && parameter == argument) {
    const ClassInfo *owner = classInfo(parameter);
    if (owner != nullptr && owner->copyConstructor &&
        owner->copyConstructor->declaration != nullptr &&
        owner->copyConstructor->declaration->specifier() &&
        owner->copyConstructor->declaration->specifier()->kind ==
            SpecialMemberSpecifierKind::Deleted) {
      report(expressionToken(expression),
             argumentLabel + std::to_string(index + 1) +
                 " would call the deleted copy constructor of '" +
                 typeSpelling(parameter) + "'.",
             "GTI-S2018");
      if (typeTraits(parameter).movable)
        diagnostics.back().hints.emplace_back(
            "Pass the argument with std::move(...) when this call should "
            "transfer ownership.");
      annotateByValueCopy();
      return;
    }
    std::string copyDescription =
        " would copy a move-only value; use std::move(owner) to ";
    if (typeTraits(parameter).ownership == OwnershipKind::Unique) {
      copyDescription = " would copy a unique owner; use std::move(owner) to ";
    }
    report(expressionToken(expression),
           argumentLabel + std::to_string(index + 1) + copyDescription +
               "transfer ownership.",
           "GTI-S2018");
    annotateByValueCopy();
    return;
  }
  if (parameter == argument && parameter.kind != SemanticType::TypePack &&
      expression) {
    const ExpressionInfo *info = semanticModel.findExpression(*expression);
    const SemanticTypeTraits traits = typeTraits(parameter);
    if (info != nullptr && info->category == ValueCategory::Place &&
        !traits.copyable) {
      report(expressionToken(expression),
             argumentLabel + std::to_string(index + 1) +
                 " requires copying type '" + typeSpelling(parameter) +
                 "', but copy construction is unavailable.",
             "GTI-S2018");
      annotateByValueCopy();
      return;
    }
    if (info != nullptr && info->category == ValueCategory::Value &&
        !traits.movable) {
      report(expressionToken(expression),
             argumentLabel + std::to_string(index + 1) +
                 " requires moving type '" + typeSpelling(parameter) +
                 "', but move construction is unavailable.",
             "GTI-S2018");
      return;
    }
  }
  if (expression && reportTypeUsedAsValue(*expression, argument))
    return;
  Diagnostic diagnostic = makeDiagnostic(
      "GTI-S2003", DiagnosticPhase::Semantics, expressionToken(expression),
      argumentLabel + std::to_string(index + 1) + " has type '" +
          typeSpelling(argument) + "' but the parameter requires '" +
          typeSpelling(parameter) + "'.");
  if (parameter.kind == SemanticType::RawPointer) {
    diagnostic.hints.emplace_back(
        argument.kind == SemanticType::Array
            ? "Fixed arrays do not decay to raw pointers; inside an unsafe "
              "block, pass an element address such as '&values[0]' when "
              "the callee's bounds and lifetime contract are satisfied."
            : "Raw pointer casts are not available; pass nullptr or an "
              "exact compatible pointer, with only T* to const T* "
              "qualification permitted.");
  } else if (parameter.kind != SemanticType::Reference) {
    bool hasView = false;
    if (const auto *owner = classInfo(argument)) {
      if (const auto member = owner->members.find("view");
          member != owner->members.end() &&
          member->second.access == AccessModifier::Public) {
        const Symbol concrete =
            substituteSymbol(member->second.symbol, argument);
        hasView =
            concrete.overloads.size() == 1 &&
            concrete.overloads.front().returnType == parameter &&
            concrete.overloads.front().parameterTypes.empty() &&
            concrete.overloads.front().record().genericParameters.empty() &&
            concrete.overloads.front().requirements.empty() &&
            !concrete.overloads.front().staticMember &&
            !concrete.overloads.front().record().requiresUnsafe &&
            concrete.overloads.front().receiverMutability ==
                ReceiverMutability::ReadOnly;
      }
    }
    const std::optional<IntegerConstant> literal =
        isInteger(parameter) && isInteger(argument)
            ? contextualIntegerConstant(expression.get())
            : std::nullopt;
    if (literal && !integerFits(parameter, *literal)) {
      diagnostic.hints.emplace_back(
          std::string(isContextualIntegerLiteral(expression.get())
                          ? "Integer literal '"
                          : "Constant integer expression '") +
          std::string(literal->negative ? "-" : "") +
          std::to_string(literal->magnitude) +
          "' does not fit the parameter type '" + typeSpelling(parameter) +
          (isContextualIntegerLiteral(expression.get())
               ? "'; a literal adopts an integer parameter type only when its "
                 "value is representable."
               : "'; a constant arithmetic result converts only when its value "
                 "is representable."));
    } else if (isInteger(parameter) &&
               isContextualIntegerArithmetic(expression.get())) {
      auto context = makeConstexprInterpreter();
      context.dispensable = true; // It only serves a hint.
      context.requireMir = true;
      context.recordValues = false;
      const auto evaluated = evaluateConstexprExpression(expression, context);
      diagnostic.hints.emplace_back(
          "Constant arithmetic must evaluate successfully in its original "
          "operand types before its result can convert.");
      if (evaluated.failure == ConstantEvaluationFailure::IntegerOverflow)
        diagnostic.hints.emplace_back(
            "An intermediate integer operation overflows.");
      else if (evaluated.failure == ConstantEvaluationFailure::DivisionByZero ||
               evaluated.failure == ConstantEvaluationFailure::ModuloByZero)
        diagnostic.hints.emplace_back(
            "Constant arithmetic encountered a zero divisor.");
      if (!evaluated.detail.empty())
        diagnostic.hints.push_back(evaluated.detail);
      if (!evaluated.limitHint.empty())
        diagnostic.hints.push_back(evaluated.limitHint);
    } else {
      diagnostic.hints.emplace_back(
          hasView
              ? "Pass 'value.view()' to obtain the exact parameter type; keep "
                "the "
                "source value alive while the view is used."
              : "Pass the required type or provide one eligible implicit "
                "constructor; argument construction does not chain "
                "conversions.");
    }
  }
  diagnostics.emplace_back(std::move(diagnostic));
}

auto SemanticVisitor::Impl::resolveClassArguments(
    ClassId classId, const std::vector<TypeRef> &arguments, const Token &site,
    std::string diagnosticCode) -> ResolvedClassArguments {
  ResolvedClassArguments result;
  if (classId == 0 || classId > classes.size()) {
    result.valid = false;
    return result;
  }
  if (!validateNestedClassAccess(classId, site)) {
    result.valid = false;
    return result;
  }

  if (arguments.size() < classInfo(classId).genericParameters.size())
    resolveClassGenericDefaults(classId);
  const ClassInfo &owner = classInfo(classId);
  if (!owner.declaration->genericArgumentPatterns().empty() ||
      !owner.definitionFamilyMembers.empty() ||
      owner.definitionFamilyPrimary != 0) {
    resolveClassArgumentPatterns(classId);
    for (const TypeRef &argument : arguments) {
      const std::size_t before = diagnostics.size();
      validateType(argument);
      if (argument.genericArgumentSyntax == GenericArgumentSyntax::Value) {
        report(argument.name.last(),
               "A class type pattern requires a type argument.",
               diagnosticCode);
      }
      result.types.push_back(typeOf(argument));
      result.valid = result.valid && diagnostics.size() == before;
    }
    const ClassId selected = selectClassDefinition(classId, result.types);
    resolveClassArgumentPatterns(selected);
    // A selected family component is an implementation of the already
    // resolved nominal declaration. Registration permits a family only within
    // one logical module, so this does not publish another private name.
    if (classInfo(selected).declaration->genericArgumentPatterns().empty()) {
      auto ordinary = resolveNominalArguments(
          classInfo(selected).genericParameters, classInfo(selected).name,
          arguments, site, std::move(diagnosticCode));
      ordinary.valid = ordinary.valid && result.valid;
      return ordinary;
    }
    if (!classArgumentPatternsMatch(classInfo(selected), result.types)) {
      Diagnostic diagnostic =
          makeDiagnostic("GTI-S2023", DiagnosticPhase::Semantics, site,
                         "Type arguments do not match the generic class "
                         "argument pattern for '" +
                             owner.name.lexeme + "'.");
      diagnostic.related.push_back(
          {tokenSpan(classInfo(selected).name),
           "Generic class argument pattern declared here."});
      diagnostics.emplace_back(std::move(diagnostic));
      result.valid = false;
    }
    return result;
  }
  return resolveNominalArguments(owner.genericParameters, owner.name, arguments,
                                 site, std::move(diagnosticCode));
}

auto SemanticVisitor::Impl::resolveNominalArguments(
    const std::vector<GenericParameterInfo> &parameters, const Token &name,
    const std::vector<TypeRef> &arguments, const Token &site,
    std::string diagnosticCode) -> ResolvedClassArguments {
  ResolvedClassArguments result;
  if (!parameters.empty() && parameters.back().pack) {
    const std::size_t fixed = parameters.size() - 1;
    if (arguments.size() < fixed) {
      report(site,
             "Type '" + name.lexeme + "' requires at least " +
                 std::to_string(fixed) + " generic type arguments.",
             diagnosticCode);
      result.valid = false;
    }
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      const TypeRef &argument = arguments[index];
      const GenericParameterInfo &parameter =
          parameters[std::min(index, fixed)];
      const bool enclosingAllowPack = allowPackTypeReference;
      allowPackTypeReference = argument.packExpansion && index >= fixed &&
                               index + 1 == arguments.size();
      const std::size_t before = diagnostics.size();
      validateType(argument);
      allowPackTypeReference = enclosingAllowPack;
      if (typeOf(argument).kind == SemanticType::Reference) {
        validateReferencePlacement(argument, true, "generic type argument",
                                   false, true);
      }
      if (argument.genericArgumentSyntax == GenericArgumentSyntax::Value) {
        report(argument.name.last(),
               "A generic type pack requires type arguments.", diagnosticCode);
      }
      std::vector<SemanticType> expanded;
      SemanticType::appendExpandedArgument(expanded, typeOf(argument));
      for (const SemanticType &type : expanded) {
        const SemanticType constrained =
            type.kind == SemanticType::TypePack
                ? SemanticType::typeParameter(type.genericParameterId)
                : type;
        if (const auto failure =
                firstConstraintFailure({parameter}, {constrained})) {
          reportConstraintFailure(argument.name.last(), *failure);
        }
      }
      result.types.insert(result.types.end(), expanded.begin(), expanded.end());
      result.valid = result.valid && diagnostics.size() == before;
    }
    return result;
  }
  result.types.reserve(genericTypeParameterCount(parameters));
  result.values.reserve(genericValueParameterCount(parameters));
  const std::size_t requiredArguments = static_cast<std::size_t>(
      std::count_if(parameters.begin(), parameters.end(),
                    [](const GenericParameterInfo &parameter) {
                      return parameter.value ? !parameter.defaultValue
                                             : !parameter.defaultType;
                    }));
  if (arguments.size() < requiredArguments ||
      arguments.size() > parameters.size()) {
    const bool typeOnly = genericValueParameterCount(parameters) == 0;
    const std::string arity =
        requiredArguments == parameters.size()
            ? std::to_string(requiredArguments)
            : "between " + std::to_string(requiredArguments) + " and " +
                  std::to_string(parameters.size());
    report(site,
           "Type '" + name.lexeme + "' requires " + arity +
               (typeOnly ? " generic type argument" : " generic argument") +
               (parameters.size() == 1 ? "." : "s."),
           diagnosticCode);
    result.valid = false;
  }

  GenericSubstitution substitution;
  const std::size_t count = std::min(arguments.size(), parameters.size());
  for (std::size_t index = 0; index < count; ++index) {
    const GenericParameterInfo &parameter = parameters[index];
    const TypeRef &argument = arguments[index];
    if (parameter.value) {
      const std::optional<CompileTimeValue> value =
          genericValueArgument(argument);
      if (!value) {
        if (!reportGenericValueArgumentFailure(
                argument,
                "Generic value argument for '" + parameter.name.lexeme + "'")) {
          report(argument.name.last(),
                 "Generic parameter '" + parameter.name.lexeme +
                     "' requires a uint64_t compile-time value.",
                 diagnosticCode);
        }
        result.values.emplace_back();
        result.valid = false;
      } else {
        substitution.values.emplace(parameter.id, *value);
        if (argument.genericValueExpression) {
          recordArrayExtentUses(*argument.genericValueExpression);
        }
      }
      continue;
    }

    if (argument.genericArgumentSyntax == GenericArgumentSyntax::Value) {
      report(argument.name.last(),
             "Generic parameter '" + parameter.name.lexeme +
                 "' requires a type argument.",
             diagnosticCode);
      result.valid = false;
      continue;
    }
    const bool enclosingAllowPack = allowPackTypeReference;
    allowPackTypeReference = false;
    validateType(argument);
    allowPackTypeReference = enclosingAllowPack;
    const SemanticType type = typeOf(argument);
    if (type.kind == SemanticType::Reference) {
      validateReferencePlacement(argument, true, "generic type argument", false,
                                 true);
    }
    if (const auto failure = firstConstraintFailure({parameter}, {type})) {
      reportConstraintFailure(argument.name.last(), *failure);
      result.valid = false;
    }
    substitution.types.emplace(parameter.id, type);
  }
  if (!applyGenericDefaults(parameters, substitution, site, true)) {
    result.valid = false;
  }
  result.types.clear();
  result.values.clear();
  for (const GenericParameterInfo &parameter : parameters) {
    if (parameter.value) {
      const auto found = substitution.values.find(parameter.id);
      if (found == substitution.values.end()) {
        result.valid = false;
      } else {
        result.values.emplace_back(found->second);
      }
    } else {
      const auto found = substitution.types.find(parameter.id);
      if (found == substitution.types.end()) {
        result.valid = false;
      } else {
        result.types.emplace_back(found->second);
      }
    }
  }
  for (std::size_t index = count; index < arguments.size(); ++index) {
    if (arguments[index].genericArgumentSyntax !=
        GenericArgumentSyntax::Value) {
      validateType(arguments[index]);
    }
  }
  return result;
}

auto SemanticVisitor::Impl::analyzeConstructorCall(
    const Expr &construction, ClassId classId,
    const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &valueArguments,
    const std::vector<SemanticType> &argumentTypes, const ExprList &arguments,
    const Token &paren) -> void {
  if (classId && compilerTypeClasses.contains(CompilerTypeKind::SyntaxTokens)) {
    const auto *record = semanticModel.findClassType(classId);
    const bool containsSyntax =
        (record && record->containsSyntax) ||
        std::any_of(typeArguments.begin(), typeArguments.end(),
                    [&](const SemanticType &type) {
                      return semanticModel.containsProceduralSyntax(type);
                    });
    if (classInfo(classId).compilerType >= CompilerTypeKind::SyntaxTokens ||
        (containsSyntax && !allowProceduralSyntaxType)) {
      report(paren,
             "Syntax capabilities cannot be constructed as runtime values.",
             "GTI-S2124");
      currentType = SemanticType::Unknown;
      return;
    }
    if (containsSyntax && functionDepth > 0)
      recordProceduralUse(paren);
  }
  std::vector<AnalyzedCallArgument> analyzedArguments;
  analyzedArguments.reserve(argumentTypes.size());
  bool deferred = false;
  for (std::size_t index = 0; index < argumentTypes.size(); ++index) {
    const ExprPtr *expression =
        index < arguments.size() ? &arguments[index] : nullptr;
    deferred =
        deferred || (expression != nullptr &&
                     (isDesignatedArgument(*expression) ||
                      isContextualArrayArgument(*expression) ||
                      (argumentTypes[index] == SemanticType::Unknown &&
                       isContextualCallableResultArgument(*expression))));
    if (expression != nullptr &&
        argumentTypes[index].kind == SemanticType::TypePack &&
        argumentTypes[index].concretePack) {
      if (!appendConcreteCallArgument(argumentTypes[index], *expression,
                                      analyzedArguments)) {
        currentType = SemanticType::Unknown;
        return;
      }
    } else {
      analyzedArguments.push_back({.type = argumentTypes[index],
                                   .expression = expression,
                                   .deferred = deferred});
    }
  }
  analyzeConstructorCallArguments(construction, classId, typeArguments,
                                  valueArguments, analyzedArguments, paren);
}

auto SemanticVisitor::Impl::forwardedPackArgumentMatches(
    const SemanticType &parameter, const SemanticType &argument) const -> bool {
  if (parameter == SemanticType::Unknown || argument == SemanticType::Unknown) {
    return true;
  }
  if (argument.kind == SemanticType::Reference) {
    return parameter == argument ||
           (parameter.kind == SemanticType::Reference &&
            parameter.referenceAccess == AccessMode::ReadOnly &&
            parameter.arguments == argument.arguments);
  }
  if (parameter.kind != SemanticType::Reference) {
    if (parameter.kind == SemanticType::RawPointer) {
      return isAssignable(parameter, argument, nullptr);
    }
    return parameter == argument;
  }
  return parameter.arguments.size() == 1 &&
         parameter.arguments.front() == argument &&
         parameter.referenceAccess == AccessMode::ReadOnly;
}

auto SemanticVisitor::Impl::analyzeConstructorCallArguments(
    const Expr &construction, ClassId classId,
    const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &valueArguments,
    std::vector<AnalyzedCallArgument> arguments, const Token &paren,
    bool requireExactNullParameter, bool contextualConstruction,
    std::vector<const ConstructorInfo *> *candidateProbe, bool checkedArgument,
    bool ownerTrackedStorage) -> void {
  selectConstructorCallArguments(&construction, nullptr, classId, typeArguments,
                                 valueArguments, std::move(arguments), paren,
                                 requireExactNullParameter,
                                 contextualConstruction, candidateProbe,
                                 checkedArgument, ownerTrackedStorage);
}

auto SemanticVisitor::Impl::selectConstructorCallArguments(
    const Expr *construction, const ReturnStmt *emptyReturn, ClassId classId,
    const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &valueArguments,
    std::vector<AnalyzedCallArgument> arguments, const Token &paren,
    bool requireExactNullParameter, bool contextualConstruction,
    std::vector<const ConstructorInfo *> *candidateProbe, bool checkedArgument,
    bool ownerTrackedStorage) -> void {
  if ((construction == nullptr) == (emptyReturn == nullptr) ||
      (emptyReturn != nullptr &&
       (emptyReturn->value() || !arguments.empty() || !contextualConstruction ||
        candidateProbe != nullptr))) {
    currentType = SemanticType::Unknown;
    return;
  }
  // A probe collects the constructors whose parameter types take these
  // arguments, whatever access or ownership the selection would then
  // require. It reports nothing and records nothing.
  if (candidateProbe != nullptr)
    candidateProbe->clear();
  const SemanticType selectedClass = selectExactClassSpecialization(
      SemanticType::classType(classId, typeArguments, valueArguments));
  classId = selectedClass.classId;
  if (classId == 0 || classId > classes.size()) {
    currentType = SemanticType::Unknown;
    return;
  }

  const ClassInfo &owner = classInfo(classId);
  if (candidateProbe == nullptr &&
      !validateSelectedBases(selectedClass, paren)) {
    currentType = SemanticType::Unknown;
    return;
  }
  const GenericSubstitution substitution = classSubstitution(selectedClass);
  const SemanticType constructedType = selectedClass;
  if (owner.compilerCapability == CompilerCapabilityTypeKind::ErasedObject ||
      (owner.compilerCapability ==
           CompilerCapabilityTypeKind::FunctionPointer &&
       (arguments.size() != 1 || arguments.front().type != constructedType))) {
    report(paren,
           "This opaque capability cannot be constructed as an object; "
           "use its checked reference or invocation factory.",
           "GTI-S2019");
    currentType = SemanticType::Unknown;
    return;
  }
  if (candidateProbe == nullptr && containsBorrowedState(constructedType) &&
      storedReferencePaths(constructedType).empty()) {
    const bool fieldAlreadyRejected = std::any_of(
        owner.fields.begin(), owner.fields.end(), [&](const FieldInfo &field) {
          return field.declaration != nullptr &&
                 std::any_of(diagnostics.begin(), diagnostics.end(),
                             [&](const Diagnostic &diagnostic) {
                               return diagnostic.code == "GTI-S2045" &&
                                      diagnostic.primary ==
                                          tokenSpan(field.declaration->name());
                             });
        });
    if (!fieldAlreadyRejected) {
      report(paren,
             "A borrowed aggregate must contain checked stored-reference "
             "paths through ordinary nominal fields and cannot declare a "
             "custom destructor.",
             "GTI-S2045");
    }
    currentType = SemanticType::Unknown;
    return;
  }
  if (candidateProbe == nullptr && !isCompilerTrustedRequester(paren) &&
      typeRequiresConcurrentProfile(constructedType) &&
      !validateConcurrentSurfaceAvailability(paren, "This concurrent value")) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (candidateProbe == nullptr && owner.abstract) {
    report(paren,
           "Cannot construct abstract " +
               std::string(classKindSpelling(owner.kind)) + " '" +
               owner.name.lexeme + "'.",
           "GTI-S2044");
  }

  // A same-type fresh result already denotes the destination object. Unlike
  // std::move(place), its Value category does not request a lifecycle move.
  // Resolve this before converting-constructor overload selection, including
  // deleted/private special members. The producer owns all actual execution.
  const auto *direct = exprAs<DirectInitializer>(construction);
  const bool designated = direct && !direct->designators().empty() &&
                          owner.designatedConstructor &&
                          !contextualConstruction;
  const ExprPtr *writtenSource = nullptr;
  if (const auto *call = exprAs<Call>(construction);
      call != nullptr && call->arguments().size() == 1)
    writtenSource = &call->arguments().front();
  else if (direct != nullptr && direct->arguments().size() == 1)
    writtenSource = &direct->arguments().front();
  if (candidateProbe == nullptr && !requireExactNullParameter && !designated &&
      !contextualConstruction && arguments.size() == 1 &&
      arguments.front().type == constructedType &&
      !arguments.front().forwardedPackElement && writtenSource != nullptr &&
      arguments.front().expression == writtenSource &&
      semanticModel.isFreshClassResult(**arguments.front().expression)) {
    semanticModel.record(
        *construction,
        ResolvedConstructionInfo{.constructedType = constructedType,
                                 .parameterTypes = {constructedType},
                                 .borrowOrigin =
                                     containsBorrowedState(constructedType)
                                         ? BorrowOriginKind::Argument
                                         : BorrowOriginKind::None,
                                 .borrowAccess = borrowAccess(constructedType),
                                 .directInitialization = true});
    recordSelectedConstructionOccurrence(*construction);
    currentType = constructedType;
    return;
  }

  struct ViableConstructor {
    const ConstructorInfo *constructor = nullptr;
    std::vector<SemanticType> parameterTypes;
    std::vector<SemanticType> typeArguments;
    std::vector<CompileTimeValue> valueArguments;
    bool generatedDefault = false;
    ConstructorKind kind = ConstructorKind::Ordinary;
    std::vector<AppliedConceptRequirement> requirements;
    // Argument positions whose written integer literal adopts this
    // candidate's parameter type. Non-empty places the candidate in the
    // fallback tier behind every exact candidate.
    std::vector<std::size_t> contextualIntegerLiteralArguments;
    std::vector<std::size_t> ephemeralBorrowArguments;
  };
  struct RejectedConstructorArgument {
    const ConstructorInfo *constructor = nullptr;
    std::vector<SemanticType> parameterTypes;
    std::size_t argumentIndex = 0;
  };
  struct RejectedConstructorInference {
    const ConstructorInfo *constructor = nullptr;
    const GenericParameterInfo *parameter = nullptr;
    Token site;
    bool conflicting = false;
  };
  std::vector<ViableConstructor> viable;
  std::vector<const ConstructorInfo *> privateViable;
  std::vector<RejectedConstructorArgument> rejectedArguments;
  std::vector<RejectedConstructorInference> rejectedInferences;
  std::optional<ConstraintFailure> rejectedConstraint;
  // std::meta::construct selects the generated designated constructor, which
  // ordinary positional construction never considers.
  std::vector<const ConstructorInfo *> candidates;
  if (designated) {
    candidates.push_back(&*owner.designatedConstructor);
  } else if (selectingDesignatedConstructor &&
             owner.reversedDesignatedConstructor) {
    candidates.push_back(&*owner.reversedDesignatedConstructor);
  } else {
    for (const ConstructorInfo &constructor : owner.constructors) {
      candidates.push_back(&constructor);
    }
  }
  for (const ConstructorInfo *candidatePointer : candidates) {
    const ConstructorInfo &constructor = *candidatePointer;
    if (checkedArgument &&
        (!constructor.implicitConstruction || !constructor.declaration))
      continue;
    // A declaration constructs only through a constructor declared implicit.
    if (contextualConstruction && !constructor.implicitConstruction) {
      continue;
    }
    const std::size_t fixedCount =
        constructor.parameterPack && !constructor.parameterTypes.empty()
            ? constructor.parameterTypes.size() - 1
            : constructor.parameterTypes.size();
    if (arguments.size() < constructor.requiredParameterCount ||
        (!constructor.parameterPack &&
         arguments.size() > constructor.parameterTypes.size()) ||
        (!arguments.empty() &&
         arguments.back().type.kind == SemanticType::TypePack &&
         (!constructor.parameterPack || arguments.size() <= fixedCount))) {
      continue;
    }
    const bool referencePack =
        constructor.parameterPack && !constructor.parameterTypes.empty() &&
        constructor.parameterTypes.back().kind == SemanticType::Reference;
    const auto packObjectType = [&](const SemanticType &type) {
      return referencePack && type.kind == SemanticType::Reference &&
                     type.arguments.size() == 1
                 ? type.arguments.front()
                 : type;
    };
    GenericSubstitution constructorSubstitution = substitution;
    bool inferred = true;
    GenericParameterId conflictingParameter = 0;
    bool conflictingValueParameter = false;
    Token conflictingSite = paren;
    for (std::size_t index = 0; index < std::min(fixedCount, arguments.size());
         ++index) {
      const SemanticType pattern =
          substituteType(constructor.parameterTypes[index], substitution);
      GenericParameterId currentConflict = 0;
      bool currentValueConflict = false;
      const bool currentInferred = tryInferTypeArguments(
          pattern, arguments[index].type, constructor.genericParameters,
          constructorSubstitution, arguments[index].expression,
          &currentConflict, &currentValueConflict);
      if (!currentInferred && conflictingParameter == 0) {
        conflictingParameter = currentConflict;
        conflictingValueParameter = currentValueConflict;
        if (arguments[index].expression != nullptr) {
          conflictingSite = expressionToken(*arguments[index].expression);
        }
      }
      inferred = currentInferred && inferred;
    }
    std::vector<SemanticType> constructorTypeArguments;
    std::vector<CompileTimeValue> constructorValueArguments;
    const GenericParameterInfo *missingParameter = nullptr;
    for (const GenericParameterInfo &parameter :
         constructor.genericParameters) {
      if (parameter.pack) {
        for (std::size_t index = fixedCount; index < arguments.size();
             ++index) {
          constructorTypeArguments.push_back(
              packObjectType(arguments[index].type));
        }
      } else if (parameter.value) {
        const auto found = constructorSubstitution.values.find(parameter.id);
        if (found == constructorSubstitution.values.end()) {
          inferred = false;
          if (missingParameter == nullptr) {
            missingParameter = &parameter;
          }
        } else {
          constructorValueArguments.emplace_back(found->second);
        }
      } else {
        const auto found = constructorSubstitution.types.find(parameter.id);
        if (found == constructorSubstitution.types.end()) {
          inferred = false;
          if (missingParameter == nullptr) {
            missingParameter = &parameter;
          }
        } else {
          constructorTypeArguments.emplace_back(found->second);
        }
      }
    }
    if (!inferred) {
      const GenericParameterInfo *conflicting =
          conflictingParameter == 0
              ? nullptr
              : findGenericParameter(constructor.genericParameters,
                                     conflictingParameter);
      const GenericParameterInfo *failed =
          conflicting != nullptr ? conflicting : missingParameter;
      if (failed != nullptr &&
          (isCompilerTrustedRequester(paren) || !constructor.compilerPrivate) &&
          canAccessMember(constructor.access, classId, constructedType)) {
        rejectedInferences.push_back(
            {.constructor = &constructor,
             .parameter = failed,
             .site = conflicting != nullptr ? conflictingSite : paren,
             .conflicting = conflicting != nullptr});
      }
      static_cast<void>(conflictingValueParameter);
      continue;
    }
    if (const std::optional<ConstraintFailure> failure = firstConstraintFailure(
            constructor.genericParameters, constructorTypeArguments)) {
      if (!rejectedConstraint) {
        rejectedConstraint = *failure;
      }
      continue;
    }
    std::vector<AppliedConceptRequirement> requirements =
        constructor.requirements;
    for (AppliedConceptRequirement &requirement : requirements) {
      for (SemanticType &argument : requirement.arguments) {
        argument = substituteType(argument, constructorSubstitution);
      }
    }
    if (const std::optional<ConstraintFailure> failure =
            firstRequirementFailure(requirements)) {
      if (!rejectedConstraint) {
        rejectedConstraint = *failure;
      }
      continue;
    }
    std::vector<SemanticType> parameterTypes;
    parameterTypes.reserve(constructor.parameterPack ? arguments.size()
                                                     : fixedCount);
    for (std::size_t index = 0; index < fixedCount; ++index) {
      parameterTypes.push_back(substituteType(constructor.parameterTypes[index],
                                              constructorSubstitution));
    }
    if (constructor.parameterPack) {
      for (std::size_t index = fixedCount; index < arguments.size(); ++index) {
        const auto &pattern = constructor.parameterTypes.back();
        parameterTypes.push_back(
            pattern.kind == SemanticType::Reference &&
                    arguments[index].type.kind != SemanticType::TypePack
                ? SemanticType::referenceTo(
                      packObjectType(arguments[index].type),
                      pattern.referenceAccess)
                : arguments[index].type);
      }
    }
    if (checkedArgument) {
      if (arguments.size() != 1 || parameterTypes.empty())
        continue;
      const auto &parameter = parameterTypes.front();
      const auto &observed =
          parameter.kind == SemanticType::Reference &&
                  parameter.referenceAccess == AccessMode::ReadOnly &&
                  parameter.arguments.size() == 1
              ? parameter.arguments.front()
              : parameter;
      if (observed != arguments.front().type)
        continue;
    }
    bool exact = true;
    std::vector<std::size_t> ephemeralBorrowArguments;
    std::optional<std::size_t> rejectedArgument;
    std::vector<std::size_t> literalArguments;
    for (std::size_t index = 0; index < parameterTypes.size(); ++index) {
      const SemanticType &parameterType = parameterTypes[index];
      if (index >= arguments.size()) {
        continue;
      }
      const AnalyzedCallArgument &argument = arguments[index];
      bool matches =
          checkedArgument && constructor.declaration &&
                  constructor.declaration->isConsteval() &&
                  parameterType.kind == SemanticType::Reference &&
                  parameterType.referenceAccess == AccessMode::ReadOnly &&
                  parameterType.arguments.size() == 1 &&
                  parameterType.arguments.front() == argument.type
              ? true
          : requireExactNullParameter
              ? parameterType == SemanticType::NullPtr &&
                    argument.type == SemanticType::NullPtr
          : argument.forwardedPackElement ||
                  parameterType.kind == SemanticType::TypePack
              ? forwardedPackArgumentMatches(parameterType, argument.type)
              : argument.expression != nullptr &&
                    contextualCallArgumentPotentiallyMatches(
                        parameterType, argument.type, *argument.expression,
                        argument.deferred);
      if (!matches && !requireExactNullParameter && !argument.deferred &&
          !argument.forwardedPackElement && argument.expression &&
          constructor.kind == ConstructorKind::Ordinary &&
          constructor.declaration && constructor.declaration->body() &&
          !containsBorrowedState(constructedType) &&
          argument.type.kind != SemanticType::Lambda &&
          argument.type.kind != SemanticType::FunctionItem &&
          temporaryReadBorrowArgumentMatches(parameterType, argument.type,
                                             *argument.expression)) {
        matches = true;
        ephemeralBorrowArguments.push_back(index);
      }
      if (!matches && !requireExactNullParameter &&
          !argument.forwardedPackElement && !argument.deferred &&
          argument.expression != nullptr &&
          contextualIntegerLiteralArgumentFits(parameterType, argument.type,
                                               *argument.expression)) {
        literalArguments.push_back(index);
        continue;
      }
      if (!matches) {
        if (argument.forwardedPackElement || argument.deferred ||
            argument.expression == nullptr ||
            !callArgumentRejectedByOwnership(parameterType, argument.type,
                                             *argument.expression)) {
          exact = false;
          rejectedArgument.reset();
          break;
        }
        exact = false;
        if (!rejectedArgument) {
          rejectedArgument = index;
        }
      }
    }
    if (candidateProbe != nullptr) {
      if (exact || rejectedArgument)
        candidateProbe->push_back(&constructor);
      continue;
    }
    if (exact) {
      if (!isCompilerTrustedRequester(paren) && constructor.compilerPrivate) {
        privateViable.push_back(&constructor);
        continue;
      }
      viable.push_back({&constructor, std::move(parameterTypes),
                        std::move(constructorTypeArguments),
                        std::move(constructorValueArguments),
                        requestsStructuralDefaultConstruction(constructor),
                        ConstructorKind::Ordinary, std::move(requirements),
                        std::move(literalArguments),
                        std::move(ephemeralBorrowArguments)});
    } else if (rejectedArgument &&
               (isCompilerTrustedRequester(paren) ||
                !constructor.compilerPrivate) &&
               canAccessMember(constructor.access, classId, constructedType)) {
      rejectedArguments.push_back(
          {&constructor, std::move(parameterTypes), *rejectedArgument});
    }
  }

  if (owner.kind == ClassKind::Union && arguments.size() == 1 &&
      !owner.fields.empty() && owner.fields.front().declaration != nullptr) {
    const auto firstMember =
        owner.members.find(owner.fields.front().declaration->name().lexeme);
    if (firstMember != owner.members.end()) {
      const SemanticType firstType = firstMember->second.symbol.type;
      const AnalyzedCallArgument &argument = arguments.front();
      const bool exact =
          argument.forwardedPackElement
              ? forwardedPackArgumentMatches(firstType, argument.type)
              : argument.expression != nullptr &&
                    contextualCallArgumentPotentiallyMatches(
                        firstType, argument.type, *argument.expression,
                        argument.deferred);
      if (exact && candidateProbe != nullptr) {
        candidateProbe->push_back(nullptr);
      } else if (exact) {
        viable.push_back(
            {nullptr, {firstType}, {}, {}, false, ConstructorKind::Ordinary});
      }
    }
  }
  if (candidateProbe != nullptr) {
    return;
  }

  if (!contextualConstruction && arguments.empty() &&
      defaultConstructor(owner) == nullptr &&
      classCanGenerateDefaultConstructor(constructedType)) {
    viable.push_back({nullptr, {}, {}, {}, true, ConstructorKind::Ordinary});
  }

  std::optional<ConstructorKind> attemptedSpecial;
  if (!designated && arguments.size() == 1 &&
      arguments.front().type == constructedType) {
    std::optional<bool> moving;
    if (arguments.front().forwardedPackElement) {
      moving = !typeTraits(constructedType).copyable;
    } else if (arguments.front().expression != nullptr) {
      const ExpressionInfo *argumentInfo =
          semanticModel.findExpression(**arguments.front().expression);
      if (argumentInfo != nullptr) {
        moving = argumentInfo->category == ValueCategory::Value;
      }
    }
    if (moving) {
      attemptedSpecial =
          *moving ? ConstructorKind::Move : ConstructorKind::Copy;
      const SemanticTypeTraits traits = typeTraits(constructedType);
      const bool available = *moving ? traits.movable : traits.copyable;
      if (available) {
        const std::optional<ConstructorInfo> &declared =
            *moving ? owner.moveConstructor : owner.copyConstructor;
        std::vector<SemanticType> parameterTypes;
        if (declared && !declared->parameterTypes.empty()) {
          parameterTypes.push_back(
              substituteType(declared->parameterTypes.front(), substitution));
        } else {
          parameterTypes.push_back(SemanticType::referenceTo(constructedType));
        }
        viable.push_back({declared ? &*declared : nullptr,
                          std::move(parameterTypes),
                          {},
                          {},
                          false,
                          *attemptedSpecial});
      }
    }
  }

  std::vector<SemanticType> argumentTypes;
  if (attemptedSpecial) {
    // A generic converting constructor instantiated with its own owner type
    // cannot hijack that owner's copy/move lifecycle operation. Preserve the
    // selected (including deleted/private) lifecycle policy before ordinary
    // by-value matching can outrank its reference-shaped formal.
    std::erase_if(viable, [&](const ViableConstructor &candidate) {
      return candidate.kind == ConstructorKind::Ordinary &&
             candidate.constructor != nullptr &&
             !candidate.constructor->genericParameters.empty() &&
             !candidate.parameterTypes.empty() &&
             candidate.parameterTypes.front() == constructedType;
    });
  }
  argumentTypes.reserve(arguments.size());
  for (const AnalyzedCallArgument &argument : arguments) {
    argumentTypes.emplace_back(argument.type);
  }
  // Exact candidates form the first tier. A candidate reached only through
  // a call-only temporary borrow or a written integer literal's adopted type
  // is considered when no exact candidate exists, and selection still
  // requires one unique constructor; neither mismatch kind ranks candidates.
  const auto fallbackCandidate = [](const ViableConstructor &candidate) {
    return !candidate.contextualIntegerLiteralArguments.empty() ||
           !candidate.ephemeralBorrowArguments.empty();
  };
  if (std::any_of(viable.begin(), viable.end(),
                  [&](const ViableConstructor &candidate) {
                    return !fallbackCandidate(candidate);
                  })) {
    std::erase_if(viable, fallbackCandidate);
  }
  // A fallback position is a viability decision, never a ranking conversion.
  std::vector<SemanticType> rankingArgumentTypes = argumentTypes;
  for (const ViableConstructor &candidate : viable) {
    for (const auto *fallback : {&candidate.contextualIntegerLiteralArguments,
                                 &candidate.ephemeralBorrowArguments}) {
      for (const std::size_t index : *fallback) {
        if (index < rankingArgumentTypes.size())
          rankingArgumentTypes[index] = SemanticType::Unknown;
      }
    }
  }
  if (!checkedArgument)
    retainBestCallConversionMatches(viable, rankingArgumentTypes,
                                    [](const ViableConstructor &candidate)
                                        -> const std::vector<SemanticType> & {
                                      return candidate.parameterTypes;
                                    });

  bool hasUnknownArgument = std::any_of(
      argumentTypes.begin(), argumentTypes.end(),
      [](const SemanticType &type) { return type == SemanticType::Unknown; });
  const bool hasDeferredArgument = std::any_of(
      arguments.begin(), arguments.end(),
      [](const AnalyzedCallArgument &argument) { return argument.deferred; });
  if (viable.empty() && !privateViable.empty() && !hasUnknownArgument) {
    Diagnostic diagnostic =
        makeDiagnostic("GTI-S2058", DiagnosticPhase::Semantics, paren,
                       "Compiler-private constructor of '" + owner.name.lexeme +
                           "' is unavailable to application source.");
    for (const ConstructorInfo *candidate : privateViable) {
      if (candidate != nullptr && candidate->declaration != nullptr) {
        diagnostic.related.push_back(
            {tokenSpan(candidate->declaration->name()),
             "Compiler-private constructor declared here."});
      }
    }
    diagnostic.hints.emplace_back(
        "Use the public factory or default construction surface instead.");
    diagnostics.emplace_back(std::move(diagnostic));
    currentType = constructedType;
    return;
  }
  if (viable.size() != 1) {
    if (!hasUnknownArgument || hasDeferredArgument) {
      if (viable.empty() && rejectedInferences.size() == 1) {
        const RejectedConstructorInference &rejected =
            rejectedInferences.front();
        const bool value = rejected.parameter->value;
        Diagnostic diagnostic = makeDiagnostic(
            value ? "GTI-S2026" : "GTI-S2023", DiagnosticPhase::Semantics,
            rejected.site,
            rejected.conflicting
                ? "Conflicting " + std::string(value ? "values" : "types") +
                      " were inferred for constructor-local " +
                      std::string(value ? "value" : "type") + " parameter '" +
                      rejected.parameter->name.lexeme + "'."
                : "Cannot infer constructor-local " +
                      std::string(value ? "value" : "type") + " parameter '" +
                      rejected.parameter->name.lexeme +
                      "' from the supplied constructor arguments.");
        diagnostic.related.push_back(
            {tokenSpan(rejected.parameter->name),
             "Constructor-local generic parameter declared here."});
        diagnostic.hints.emplace_back(
            "Constructor-local generic arguments are inference-only; the "
            "parameter must occur in an exactly matching constructor "
            "parameter type.");
        diagnostics.emplace_back(std::move(diagnostic));
        currentType = constructedType;
        return;
      }
      if (viable.empty() && rejectedConstraint) {
        reportConstraintFailure(paren, *rejectedConstraint);
        currentType = constructedType;
        return;
      }
      if (viable.empty() && attemptedSpecial) {
        const bool moving = *attemptedSpecial == ConstructorKind::Move;
        const std::optional<ConstructorInfo> &declared =
            moving ? owner.moveConstructor : owner.copyConstructor;
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2020", DiagnosticPhase::Semantics, paren,
            std::string(moving ? "Move" : "Copy") + " construction of '" +
                owner.name.lexeme + "' is deleted.");
        if (declared && declared->declaration != nullptr) {
          diagnostic.related.push_back(
              {tokenSpan(declared->declaration->name()),
               std::string(moving ? "Move" : "Copy") +
                   " constructor policy declared here."});
        }
        diagnostic.hints.emplace_back(
            moving ? "Remove std::move only if the type remains copyable."
                   : "Transfer the value with std::move only if the type "
                     "remains movable.");
        diagnostics.emplace_back(std::move(diagnostic));
        currentType = constructedType;
        return;
      }
      if (viable.empty() && rejectedArguments.size() == 1) {
        const RejectedConstructorArgument &rejected = rejectedArguments.front();
        const std::size_t index = rejected.argumentIndex;
        // A return that initializes its declared type from a named move-only
        // value copies that value as any other return would; no constructor
        // call is written, so no constructor argument is reported.
        if (contextualReturnValue != nullptr && arguments.size() == 1 &&
            arguments[index].expression != nullptr &&
            arguments[index].expression->get() == contextualReturnValue &&
            rejected.parameterTypes[index] == arguments[index].type &&
            isMoveOnlyOwnerType(arguments[index].type)) {
          reportMoveOnlyReturnCopy(*arguments[index].expression,
                                   arguments[index].type);
          currentType = constructedType;
          return;
        }
        const std::size_t diagnosticCount = diagnostics.size();
        reportCallArgumentMismatch(index, rejected.parameterTypes[index],
                                   arguments[index].type,
                                   *arguments[index].expression, "Constructor");
        if (diagnostics.size() > diagnosticCount &&
            rejected.constructor != nullptr &&
            rejected.constructor->declaration != nullptr) {
          diagnostics.back().related.push_back(
              {tokenSpan(rejected.constructor->declaration->name()),
               "Exact-type candidate: " +
                   constructorSignatureSpelling(*rejected.constructor)});
          const std::string transfer =
              "Pass the argument with std::move(...) when this call should "
              "transfer ownership.";
          if (diagnostics.back().code == "GTI-S2018" &&
              diagnostics.back().message.find("std::move") ==
                  std::string::npos &&
              typeTraits(rejected.parameterTypes[index]).movable &&
              std::find(diagnostics.back().hints.begin(),
                        diagnostics.back().hints.end(),
                        transfer) == diagnostics.back().hints.end()) {
            diagnostics.back().hints.emplace_back(transfer);
          }
        }
        currentType = constructedType;
        return;
      }
      std::string argumentsSpelling;
      for (std::size_t index = 0; index < arguments.size(); ++index) {
        if (index != 0) {
          argumentsSpelling += ", ";
        }
        argumentsSpelling += typeSpelling(arguments[index].type);
      }
      const bool literalAmbiguity =
          !viable.empty() &&
          std::all_of(
              viable.begin(), viable.end(),
              [](const ViableConstructor &candidate) {
                return !candidate.contextualIntegerLiteralArguments.empty();
              });
      Diagnostic diagnostic = makeDiagnostic(
          viable.empty() ? "GTI-S2012" : "GTI-S2013",
          DiagnosticPhase::Semantics, paren,
          viable.empty() ? "No constructor of '" + owner.name.lexeme +
                               "' exactly matches argument types (" +
                               argumentsSpelling + ")."
          : literalAmbiguity
              ? "Construction of '" + owner.name.lexeme +
                    "' is ambiguous; multiple constructors accept the written "
                    "integer literal."
              : "Construction of '" + owner.name.lexeme +
                    "' is ambiguous; multiple constructors exactly match.");
      diagnostic.constructorOverloadFailure = true;
      if (viable.empty() && arguments.empty() &&
          (owner.kind == ClassKind::Class || owner.kind == ClassKind::Struct) &&
          !owner.cAbiRecord && !owner.cOpaqueHandle && !owner.compilerPrivate &&
          defaultConstructorCandidateCount(owner) == 0) {
        diagnostic.related.push_back(
            {tokenSpan(owner.name),
             "Type declared here without a zero-argument constructor."});
        diagnostic.hints.emplace_back(
            "Default construction requires an explicitly declared constructor. "
            "Pass the required constructor arguments, or declare '" +
            owner.name.lexeme +
            "() = default;' if an empty/default state is intended.");
      } else {
        diagnostic.hints.emplace_back(
            "Constructor calls do not perform implicit conversions; convert "
            "an argument explicitly with syntax such as 'uint64_t(value)'.");
      }
      if (viable.empty() && arguments.size() == 1 &&
          !conversionOperatorCandidates(arguments.front().type, constructedType,
                                        false)
               .empty()) {
        diagnostic.hints.emplace_back(
            "'" + typeSpelling(arguments.front().type) + "' converts to '" +
            typeSpelling(constructedType) +
            "' through its conversion operator, which brace construction "
            "never calls; write '" +
            typeSpelling(constructedType) + "(value)' to use it.");
      }
      for (const ConstructorInfo *candidatePointer : candidates) {
        const ConstructorInfo &candidate = *candidatePointer;
        if (candidate.declaration != nullptr &&
            (isCompilerTrustedRequester(paren) || !candidate.compilerPrivate)) {
          diagnostic.related.push_back(
              {tokenSpan(candidate.declaration->name()),
               "Candidate: " + constructorSignatureSpelling(candidate)});
        }
      }
      if (viable.empty()) {
        // Name the literal value that no integer parameter can represent.
        bool hinted = false;
        for (const ConstructorInfo *candidatePointer : candidates) {
          const ConstructorInfo &candidate = *candidatePointer;
          if (hinted || arguments.size() < candidate.requiredParameterCount ||
              arguments.size() > candidate.parameterTypes.size()) {
            continue;
          }
          for (std::size_t index = 0; index < arguments.size(); ++index) {
            const AnalyzedCallArgument &argument = arguments[index];
            const SemanticType &parameter = candidate.parameterTypes[index];
            const std::optional<IntegerConstant> literal =
                !argument.forwardedPackElement && !argument.deferred &&
                        argument.expression != nullptr &&
                        isInteger(parameter) && isInteger(argument.type)
                    ? contextualIntegerConstant(argument.expression->get())
                    : std::nullopt;
            if (!literal || integerFits(parameter, *literal)) {
              continue;
            }
            diagnostic.hints.emplace_back(
                std::string(
                    isContextualIntegerLiteral(argument.expression->get())
                        ? "Integer literal '"
                        : "Constant integer expression '") +
                std::string(literal->negative ? "-" : "") +
                std::to_string(literal->magnitude) +
                "' does not fit the parameter type '" +
                typeSpelling(parameter) +
                "'; a literal adopts an integer parameter type only when its "
                "value is representable.");
            hinted = true;
            break;
          }
        }
      }
      diagnostics.emplace_back(std::move(diagnostic));
      if (literalAmbiguity) {
        appendContextualIntegerLiteralAmbiguityHint(
            viable.front().contextualIntegerLiteralArguments);
      }
    }
    currentType = constructedType;
    return;
  }

  const ViableConstructor &selected = viable.front();
  const bool selectedReferencePack =
      selected.constructor && selected.constructor->parameterPack &&
      selected.constructor->declaration &&
      !selected.constructor->declaration->parameters().empty() &&
      selected.constructor->declaration->parameters().back().type.reference;
  if (selectedReferencePack && containsBorrowedState(constructedType)) {
    report(paren,
           "A reference parameter pack cannot construct a result with "
           "borrowed state; pack elements cannot escape the call.",
           "GTI-S2023");
    currentType = constructedType;
    return;
  }
  for (const std::size_t index : selected.contextualIntegerLiteralArguments) {
    if (index >= arguments.size() || arguments[index].expression == nullptr) {
      continue;
    }
    arguments[index].type = adoptContextualIntegerLiteralArgument(
        *arguments[index].expression, selected.parameterTypes[index]);
    argumentTypes[index] = arguments[index].type;
  }
  if (hasDeferredArgument) {
    bool valid = true;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      AnalyzedCallArgument &argument = arguments[index];
      if (!argument.deferred || argument.expression == nullptr) {
        continue;
      }
      const SemanticType &parameter = selected.parameterTypes[index];
      ResultUseScope argumentUse(*this, argument.expression->get(),
                                 std::vector{bindResultUseStep({parameter})},
                                 ResultUseAccess::Unknown);
      if (isDesignatedArgument(*argument.expression)) {
        argument.type = analyzeInitializer(*argument.expression, parameter);
        if (argument.type == SemanticType::Unknown)
          valid = false;
      } else if (isContextualArrayArgument(*argument.expression)) {
        if (parameter.kind != SemanticType::Array ||
            parameter.arrayLengthParameterId != 0) {
          report(expressionToken(*argument.expression),
                 "A brace argument requires one exact fixed-array "
                 "constructor parameter type.",
                 "GTI-S2015");
          argument.type = SemanticType::Unknown;
          valid = false;
          continue;
        }
        argument.type = analyzeInitializer(*argument.expression, parameter);
      } else {
        argument.type =
            analyzeExpectedCallableResult(*argument.expression, parameter);
      }
      if (argument.type != SemanticType::Unknown &&
          !callArgumentMatches(parameter, argument.type,
                               *argument.expression)) {
        reportCallArgumentMismatch(index, parameter, argument.type,
                                   *argument.expression, "Constructor");
        valid = false;
      }
    }
    if (!valid) {
      currentType = constructedType;
      return;
    }
    argumentTypes.clear();
    argumentTypes.reserve(arguments.size());
    for (const AnalyzedCallArgument &argument : arguments) {
      argumentTypes.emplace_back(argument.type);
    }
    hasUnknownArgument = std::any_of(
        argumentTypes.begin(), argumentTypes.end(),
        [](const SemanticType &type) { return type == SemanticType::Unknown; });
  }

  // An earlier argument diagnostic owns recovery. Do not select or expose a
  // constructor merely because Unknown is treated as a wildcard afterward.
  if (hasUnknownArgument) {
    currentType = constructedType;
    return;
  }

  if (selected.constructor != nullptr && selected.constructor->requiresUnsafe) {
    if (!contextualConstruction && construction != nullptr &&
        semanticModel.unsafeOperation(*construction) ==
            UnsafeOperationKind::ObjectLifetime) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2055", DiagnosticPhase::Semantics, paren,
          "Raw in-place construction cannot invoke an unsafe constructor; "
          "its lifetime contract does not establish constructor-specific "
          "caller obligations.");
      diagnostic.hints.emplace_back(
          "Construct the value explicitly inside an unsafe block, then move "
          "the completed value into storage.");
      diagnostic.related.push_back(
          {tokenSpan(*selected.constructor->declaration->unsafeKeyword()),
           "Unsafe constructor declared here."});
      diagnostics.emplace_back(std::move(diagnostic));
      currentType = constructedType;
      return;
    }
    const bool missing = unsafeDepth == 0;
    if (construction != nullptr)
      requireUnsafe(*construction,
                    UnsafeOperationKind::DeclaredUnsafeConstruction, paren,
                    "Calling an unsafe constructor");
    else if (missing)
      report(paren, "Calling an unsafe constructor requires an unsafe block.",
             "GTI-S2055");
    if (missing && selected.constructor->declaration != nullptr) {
      diagnostics.back().related.push_back(
          {tokenSpan(*selected.constructor->declaration->unsafeKeyword()),
           "This constructor requires the caller to uphold its unsafe "
           "contract."});
    }
  }

  if (selected.constructor != nullptr &&
      !canAccessMember(selected.constructor->access, classId,
                       constructedType)) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2007", DiagnosticPhase::Semantics, paren,
        "Constructor of '" + owner.name.lexeme + "' is " +
            std::string(accessModifierSpelling(selected.constructor->access)) +
            ".");
    diagnostic.related.push_back(
        {tokenSpan(selected.constructor->declaration->name()),
         "Constructor declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  for (std::size_t index = 0;
       index < selected.parameterTypes.size() && index < arguments.size();
       ++index) {
    const SemanticType &parameter = selected.parameterTypes[index];
    const AnalyzedCallArgument &argument = arguments[index];
    if (parameter.kind != SemanticType::Reference ||
        parameter.referenceAccess != AccessMode::Mutable ||
        argument.forwardedPackElement || argument.expression == nullptr) {
      continue;
    }
    const SemanticLoanPlace place = transientLoanPlace(*argument.expression);
    recordMutableAccess(semanticPlace(*argument.expression),
                        std::span(&place, 1));
  }
  std::vector<SemanticType> concreteParameterTypes;
  std::vector<const ExprPtr *> concreteArguments;
  const std::size_t concreteCount =
      std::min(selected.parameterTypes.size(), arguments.size());
  concreteParameterTypes.reserve(concreteCount);
  concreteArguments.reserve(concreteCount);
  for (std::size_t index = 0; index < concreteCount; ++index) {
    if (arguments[index].forwardedPackElement ||
        arguments[index].expression == nullptr) {
      continue;
    }
    concreteParameterTypes.push_back(selected.parameterTypes[index]);
    concreteArguments.push_back(arguments[index].expression);
  }
  validateCallPlaceExclusivityImpl(concreteParameterTypes, concreteArguments,
                                   paren);
  std::vector<const Expr *> defaultArguments =
      selected.constructor == nullptr ||
              selected.constructor->declaration == nullptr ||
              selected.constructor->parameterPack
          ? std::vector<const Expr *>{}
          : omittedDefaultArguments(
                selected.constructor->declaration->parameters(),
                arguments.size());
  recordDefaultArgumentDependencies(defaultArguments);
  const auto storedPaths = storedReferencePaths(constructedType);
  std::vector<BorrowedFieldOrigin> textOrigins;
  if (selected.constructor != nullptr) {
    const auto textInputs = ownerlessTextConstructorInputs(
        constructedType, selected.constructor->declaration,
        selected.parameterTypes);
    for (const auto &input : textInputs) {
      const std::size_t index = input.parameter;
      const ConstructorInitializer *initializer = input.initializer;
      // A relay names the one text field its formal stores.
      const bool soleField = std::count_if(textInputs.begin(), textInputs.end(),
                                           [index](const auto &other) {
                                             return other.parameter == index;
                                           }) == 1;
      const ExprPtr *argument = nullptr;
      bool potentialPackView = false;
      if (index < arguments.size()) {
        // A concrete by-value pack element is a callee parameter, so its text
        // storage may be dynamic even though the pack expression has no single
        // text-owner trait. Open packs never reach constructor selection.
        potentialPackView = arguments[index].forwardedPackElement;
        argument = arguments[index].expression;
      } else if (index <
                 selected.constructor->declaration->parameters().size()) {
        const auto &parameter =
            selected.constructor->declaration->parameters()[index];
        if (parameter.defaultArgument)
          argument = &parameter.defaultArgument->expression;
      }
      if (argument == nullptr || !*argument)
        continue;
      const bool conditionalText =
          index < selected.parameterTypes.size() &&
          selected.parameterTypes[index].kind == SemanticType::TypeParameter;
      // A retained reference and a by-value text view use separate origin
      // contracts. Never discard an unproven text owner when the reference
      // contract occupies the result. This applies to both written and
      // generated constructors, including aliases of an owner's view.
      if (!storedPaths.empty() && !conditionalText &&
          !ownerlessTextOrigin(argument->get())) {
        report(expressionToken(**argument),
               "A value storing references cannot also retain a text view "
               "without proof that the text is static.",
               "GTI-S2045");
        continue;
      }
      // A class formal whose text field the constructor stores re-roots the
      // argument's owner dependency at that field to the stored path, and
      // one it stores whole nests every path under it (L-OWN-02).
      if (input.sourceField != 0 || input.wholeValue) {
        if (!potentialPackView && index < arguments.size())
          relayConstructorTextField(
              constructedType, *selected.constructor->declaration, input,
              *argument, textOrigins, contextualConstruction);
        // A fresh value this function returns relays a class formal its
        // constructor stores whole in a field (L-OWN-02 phase 3).
        if (input.wholeValue && input.payload == 0 && !potentialPackView &&
            index < arguments.size() && construction != nullptr &&
            initializer->target.name.segments.size() == 1)
          if (const ClassInfo *owner = classInfo(constructedType)) {
            const auto member =
                owner->members.find(initializer->target.name.last().lexeme);
            if (member != owner->members.end())
              (void)relayReturnedTextFormal(
                  *construction, constructedType,
                  selected.constructor->declaration, *argument,
                  toolingSymbolFor(member->second.symbol));
          }
        continue;
      }
      if (!conditionalText && !potentialPackView &&
          !isOwnerDependentTextExpression(*argument)) {
        noteLocalTextEscape(*argument, LocalTextEscapeKind::Storage,
                            "passed to a constructor that stores it in a "
                            "field");
        continue;
      }
      // In-place owner-tracked construction has no returned value on which
      // to publish a field loan. Its typed MIR initializer store instead
      // transfers the concrete pack lane into the explicit destination owner.
      // Keep the existing passive publication boundary until reads during
      // construction/destruction have their own checked field contracts.
      if (ownerTrackedStorage && potentialPackView && !conditionalText &&
          soleField && input.payload == 0 &&
          index < selected.parameterTypes.size() &&
          (selected.parameterTypes[index].kind == SemanticType::StringView ||
           selected.parameterTypes[index].kind == SemanticType::CString) &&
          textPublicationOwner(constructedType) &&
          constructionKeepsPublishedText(constructedType,
                                         selected.constructor->declaration) &&
          initializer->target.name.segments.size() == 1) {
        const auto member =
            owner.members.find(initializer->target.name.last().lexeme);
        if (member != owner.members.end() &&
            directTextField(constructedType,
                            toolingSymbolFor(member->second.symbol)))
          continue;
      }
      // A forwarded pack lane has no independent expression or result
      // loan. Only the explicit owner-tracked transfer above can retain it.
      if (potentialPackView && !conditionalText) {
        report(expressionToken(**argument),
               "This construction cannot retain a borrowed argument without "
               "a checked destination owner.",
               "GTI-S2045");
        continue;
      }
      // A fresh value this function returns relays a formal stored in its
      // text field: each call publishes its own argument's owner there.
      if (!potentialPackView && soleField && input.payload == 0 &&
          index < arguments.size() &&
          initializer->target.name.segments.size() == 1)
        if (const ClassInfo *owner = classInfo(constructedType)) {
          const auto member =
              owner->members.find(initializer->target.name.last().lexeme);
          if (member != owner->members.end() && construction != nullptr &&
              relayReturnedTextFormal(*construction, constructedType,
                                      selected.constructor->declaration,
                                      *argument,
                                      toolingSymbolFor(member->second.symbol)))
            continue;
        }
      // A consteval constructor's argument is checked as a constant.
      if (selected.constructor->declaration->isConsteval())
        continue;
      // An open non-forwarding expression is checked when its exact text
      // instantiation is analyzed; no reusable caller obligation was proved.
      if (conditionalText)
        continue;
      // A temporary receiver's lifetime ends at the full expression.
      // A field of the result cannot extend that lifetime.
      if (const auto *call =
              exprAs<Call>(transparentTemporaryProducer(*argument)))
        if (const auto *member = exprAs<Get>(call->callee().get());
            member && member->object() &&
            freshTemporaryReceiverValue(member->object()).eligible) {
          report(expressionToken(**argument),
                 "The stored view borrows a temporary owner that ends with "
                 "this statement.",
                 "GTI-S2045");
          continue;
        }
      // The fresh value's text field carries this argument's read-only owner
      // dependency, as a reference field carries its referent's (L-OWN-02).
      if (!potentialPackView && index < arguments.size()) {
        const auto dependencies = textFieldInitializerDependencies(
            constructedType, *initializer, *argument, input.payload);
        if (!dependencies.empty() && textPublicationOwner(constructedType) &&
            constructionKeepsPublishedText(constructedType,
                                           selected.constructor->declaration))
          textOrigins.push_back(
              {.resultFields = dependencies.front().designatedFields,
               .origin = BorrowOriginKind::Argument,
               .parameter = index,
               .access = AccessMode::ReadOnly});
        else if (construction && contextualReturnValue == construction &&
                 initializer->target.name.segments.size() == 1) {
          const auto member =
              owner.members.find(initializer->target.name.last().lexeme);
          if (member != owner.members.end() &&
              !staticTextSymbol(input.payload
                                    ? input.payload
                                    : toolingSymbolFor(member->second.symbol)))
            report(expressionToken(**argument),
                   "The returned field holds a view without a declared owner "
                   "in the result lifetime.",
                   "GTI-S2017");
        }
      }
      // Other stores, including base initializers, flow through MIR.
    }
  }
  std::optional<std::size_t> storedParameter =
      selected.constructor == nullptr ? std::nullopt
                                      : selected.constructor->borrowParameter;
  AccessMode storedAccess = selected.constructor == nullptr
                                ? AccessMode::ReadOnly
                                : selected.constructor->borrowAccess;
  std::vector<std::size_t> storedParameters;
  const bool conditionalFields =
      std::any_of(storedPaths.begin(), storedPaths.end(),
                  [](const auto &path) { return !path.conditions.empty(); });
  if (!storedPaths.empty() && !conditionalFields &&
      selected.kind == ConstructorKind::Ordinary) {
    storedParameters = selected.constructor == nullptr
                           ? std::vector<std::size_t>{}
                           : storedCarrierConstructorParameters(
                                 constructedType, *selected.constructor,
                                 selected.parameterTypes);
    storedParameter =
        storedParameters.empty()
            ? std::nullopt
            : std::optional<std::size_t>(storedParameters.front());
    storedAccess = borrowAccess(constructedType);
    if (!storedParameter) {
      report(paren,
             "Construction of a stored-reference carrier must bind every "
             "borrowed field from an exact compatible constructor parameter.",
             "GTI-S2045");
      currentType = constructedType;
      return;
    }
  }
  if (storedPaths.size() <= 1) {
    storedParameters.clear();
  }
  // A constructor whose lifetimes let it keep a borrow of what a read-only
  // reference parameter refers to, as `Idx(int&<a> x)` may push `View<a>(x)`
  // into a container field, makes the object borrow each such argument, as
  // a call of a method with that declared store keeps its argument borrowed.
  if (!storedParameter && storedPaths.empty() &&
      selected.kind == ConstructorKind::Ordinary &&
      selected.constructor != nullptr) {
    auto referents = selected.constructor->declaredReferentParameters(
        selected.parameterTypes.size());
    if (!referents.empty()) {
      storedParameter = referents.front();
      storedAccess = AccessMode::ReadOnly;
      if (referents.size() > 1)
        storedParameters = std::move(referents);
    }
  }
  std::vector<BorrowedFieldOrigin> storedFields;
  if (!storedParameters.empty() && selected.constructor != nullptr)
    for (const auto &binding : storedCarrierConstructorBindings(
             constructedType, selected.constructor->declaration,
             selected.parameterTypes))
      storedFields.push_back(
          {.resultFields =
               storedFieldSymbols(constructedType, binding.destination.fields),
           .origin = BorrowOriginKind::Argument,
           .parameter = binding.parameter,
           .sourceFields =
               storedFieldSymbols(selected.parameterTypes[binding.parameter],
                                  binding.sourceFields),
           .access = binding.destination.reference.referenceAccess});
  ResolvedConstructionInfo resolved{
      .constructor =
          selected.constructor == nullptr ? 0 : selected.constructor->id,
      .declaration = selected.constructor == nullptr
                         ? nullptr
                         : selected.constructor->declaration,
      .constructedType = constructedType,
      .typeArguments = selected.typeArguments,
      .valueArguments = selected.valueArguments,
      .requirements = selected.requirements,
      .parameterTypes = selected.parameterTypes,
      .ephemeralBorrowArguments = selected.ephemeralBorrowArguments,
      .defaultArguments = std::move(defaultArguments),
      .borrowOrigin = storedParameter
                          ? BorrowOriginKind::Argument
                          : (selected.kind != ConstructorKind::Ordinary &&
                                     containsBorrowedState(constructedType)
                                 ? BorrowOriginKind::Argument
                                 : BorrowOriginKind::None),
      .borrowArgument = storedParameter.value_or(0),
      .borrowAccess = storedAccess,
      .borrowArguments = std::move(storedParameters),
      .borrowFields = std::move(storedFields),
      .generatedDefault = selected.generatedDefault,
      .kind = selected.kind};
  if (designated)
    for (const auto &argument : arguments)
      resolved.designatedArguments.push_back(argument.expression->get());
  // A constructor parameter written `static` requires a static argument.
  if (selected.constructor != nullptr &&
      selected.constructor->declaration != nullptr) {
    std::vector<const ExprPtr *> inputs;
    for (const auto &argument : arguments)
      inputs.push_back(argument.expression);
    validateCallLifetimeRequirements(
        {}, selected.constructor->declaration->parameters(), inputs, paren);
  }
  if (conditionalFields && selected.kind == ConstructorKind::Ordinary &&
      !containsOpenTypeParameter(constructedType)) {
    const auto summary = completeConstructorBorrow(resolved, tokenSpan(paren));
    ResolvedCallInfo publication;
    publication.returnType = constructedType;
    publication.parameterTypes = selected.parameterTypes;
    std::vector<const ExprPtr *> inputs;
    for (const auto &argument : arguments)
      inputs.push_back(argument.expression);
    const auto dependencies =
        summary
            ? instantiateCompleteBorrowArguments(publication, *summary, inputs)
            : std::nullopt;
    if (!dependencies) {
      report(paren,
             "Construction requires a complete checked dependency contract "
             "for every active borrowed field and alternative.",
             "GTI-S2045");
    } else {
      resolved.borrowFields = summary->dependencies;
      if (!summary->dependencies.empty()) {
        resolved.borrowOrigin = BorrowOriginKind::Argument;
        resolved.borrowArgument = summary->dependencies.front().parameter;
      }
      if (contextualConstruction && construction != nullptr)
        resolved.contextualBorrowDependencies = *dependencies;
      else if (construction != nullptr)
        semanticModel.recordBorrowDependencySet(*construction, *dependencies);
      else if (!dependencies->dependencies.empty())
        report(paren,
               "An empty return cannot retain dependencies from constructor "
               "default arguments.",
               "GTI-S2045");
    }
  }
  if (contextualConstruction && !conditionalFields && !storedPaths.empty() &&
      !containsOpenTypeParameter(constructedType) && selected.constructor) {
    FunctionBorrowDependencySummary summary;
    for (const auto &binding : storedCarrierConstructorBindings(
             constructedType, selected.constructor->declaration,
             selected.parameterTypes))
      summary.dependencies.push_back(
          {.resultFields =
               storedFieldSymbols(constructedType, binding.destination.fields),
           .origin = BorrowOriginKind::Argument,
           .parameter = binding.parameter,
           .sourceFields =
               storedFieldSymbols(selected.parameterTypes[binding.parameter],
                                  binding.sourceFields),
           .access = binding.destination.reference.referenceAccess});
    const bool complete = std::all_of(
        storedPaths.begin(), storedPaths.end(), [&](const auto &path) {
          const auto fields = storedFieldSymbols(constructedType, path.fields);
          return fields.size() == path.fields.size() &&
                 std::any_of(summary.dependencies.begin(),
                             summary.dependencies.end(),
                             [&](const auto &dependency) {
                               return dependency.resultFields == fields;
                             });
        });
    ResolvedCallInfo publication;
    publication.returnType = constructedType;
    publication.parameterTypes = selected.parameterTypes;
    std::vector<const ExprPtr *> inputs;
    for (const auto &argument : arguments)
      inputs.push_back(argument.expression);
    const auto dependencies =
        complete
            ? instantiateCompleteBorrowArguments(publication, summary, inputs)
            : std::nullopt;
    if (!dependencies) {
      report(paren,
             "Implicit construction requires a complete checked dependency "
             "contract for every borrowed field.",
             "GTI-S2045");
    } else {
      resolved.contextualBorrowDependencies = *dependencies;
    }
  }
  // RFC 0004: a carrier's constructor signature names the suppliers of its
  // stored regions, so the construction has a complete dependency set: each
  // stored path depends on every supplier. Consumers that need completeness
  // (a consumed borrow-carrying receiver) then see it, as for conditional
  // carriers above.
  if (!conditionalFields && selected.kind == ConstructorKind::Ordinary &&
      !containsOpenTypeParameter(constructedType) &&
      !storedParameters.empty() && construction != nullptr &&
      !contextualConstruction) {
    FunctionBorrowDependencySummary summary;
    bool complete = true;
    for (const auto &path : storedPaths) {
      auto fields = storedFieldSymbols(constructedType, path.fields);
      if (fields.size() != path.fields.size()) {
        complete = false;
        break;
      }
      for (const std::size_t parameter : storedParameters)
        summary.dependencies.push_back(
            {.resultFields = fields,
             .origin = BorrowOriginKind::Argument,
             .parameter = parameter,
             .access = path.reference.referenceAccess});
    }
    if (complete) {
      ResolvedCallInfo publication;
      publication.returnType = constructedType;
      publication.parameterTypes = selected.parameterTypes;
      std::vector<const ExprPtr *> inputs;
      for (const auto &argument : arguments)
        inputs.push_back(argument.expression);
      if (const auto dependencies =
              instantiateCompleteBorrowArguments(publication, summary, inputs))
        semanticModel.recordBorrowDependencySet(*construction, *dependencies);
    }
  }
  if (!textOrigins.empty()) {
    // The construction publishes its argument's owner as a stored value
    // dependency at the text field, as a one-reference carrier does. The
    // retained loan, not a complete dependency set, carries it, exactly as
    // for a dynamic view binding.
    resolved.borrowOrigin = BorrowOriginKind::Argument;
    resolved.borrowArgument = textOrigins.front().parameter;
    resolved.borrowAccess = AccessMode::ReadOnly;
    resolved.borrowFields = std::move(textOrigins);
    resolved.dependentTextPublication = true;
  }
  if ((selectedReferencePack || !resolved.ephemeralBorrowArguments.empty()) &&
      (resolved.borrowOrigin != BorrowOriginKind::None ||
       !resolved.borrowFields.empty() || resolved.dependentTextPublication)) {
    report(
        paren,
        "A temporary reference argument or reference parameter pack requires "
        "a constructor result with no retained dependency.",
        "GTI-S2023");
    currentType = constructedType;
    return;
  }
  if (emptyReturn != nullptr) {
    std::optional<ConstantValue> immediateValue;
    const bool immediate = resolved.declaration &&
                           resolved.declaration->isConsteval() &&
                           !insideImmediateFunction();
    if (immediate && !immediateConstructionDependent(resolved)) {
      ConstexprInterpreter context = makeConstexprInterpreter();
      context.requireMir = true;
      context.recordValues = false;
      ConstexprEvaluation result =
          evaluateConstexprConstruction(nullptr, resolved, {}, paren, context);
      if (!result.genericDependency) {
        if (!result.value) {
          describeLimitExhaustion(result, context);
          reportImmediateEvaluationFailure(paren, resolved.declaration->name(),
                                           result);
          return;
        }
        immediateValue = std::move(result.value);
      }
    }
    if (!immediate && currentProgramEffectOwner.valid())
      static_cast<void>(
          recordProgramConstructionEffects(tokenSpan(paren), resolved, 0));
    semanticModel.recordEmptyReturnConstruction(
        *emptyReturn, std::move(resolved),
        selected.constructor != nullptr && selected.constructor->requiresUnsafe,
        immediate, std::move(immediateValue));
  } else if (contextualConstruction) {
    // The initializer keeps its own construction, call and occurrence records.
    // A converted value that holds its argument's owner is a dependent value
    // that only its consumer may keep (L-OWN-02).
    const bool dependent = resolved.dependentTextPublication;
    semanticModel.recordContextualConstruction(*construction,
                                               std::move(resolved), paren);
    if (dependent)
      noteTextDependentValue(*construction);
  } else {
    semanticModel.record(*construction, std::move(resolved));
    recordSelectedConstructionOccurrence(*construction);
  }
  currentType = constructedType;
}

auto SemanticVisitor::Impl::recordSelectedConstructionOccurrence(
    const Expr &construction) -> void {
  if (const auto *call = exprAs<Call>(&construction)) {
    const ResolvedConstructionInfo *resolved =
        semanticModel.findConstruction(construction);
    const Token token = callableToken(call->callee());
    if (resolved != nullptr) {
      const SemanticType &constructedType = resolved->constructedType;
      const ClassInfo &owner = classInfo(constructedType.classId);
      SymbolId symbol = 0;
      if (resolved->declaration != nullptr) {
        symbol = symbolForDeclaration(resolved->declaration->name());
        if (symbol == 0) {
          symbol = recordToolingSymbol(
              resolved->declaration->name(), SymbolKind::Constructor,
              qualifiedName(owner.namespaceScope,
                            owner.name.lexeme + "::" + owner.name.lexeme),
              constructedType, false, true,
              constructorAccess(owner, resolved->declaration));
        }
      } else if (owner.declaration != nullptr) {
        symbol = symbolForDeclaration(owner.declaration->name());
        if (symbol == 0) {
          symbol = recordToolingSymbol(
              owner.declaration->name(),
              owner.kind == ClassKind::Struct ? SymbolKind::Struct
                                              : SymbolKind::Class,
              qualifiedName(owner.namespaceScope, owner.name.lexeme),
              SemanticType::classType(owner.id));
        }
      }
      semanticModel.recordOccurrence(
          {.sourceUnit = currentSourceUnit,
           .span = tokenSpan(token),
           .kind = SemanticOccurrenceKind::SelectedConstruction,
           .symbol = symbol,
           .roles = OccurrenceRole::Reference | OccurrenceRole::Call |
                    OccurrenceRole::TypeUse,
           .name = token.lexeme,
           .type = constructedType,
           .traits = typeTraits(constructedType),
           .constructor = resolved->declaration,
           .selectedConstruction = *resolved,
           .callGeometry = callArgumentGeometry(*call)});
    }
  }
}

auto SemanticVisitor::Impl::arraySpanFactory() const
    -> const CallableCandidate * {
  const auto &symbols = activeNamespaceSymbols();
  const auto found = symbols.find("gti_internal::array_as_span");
  if (!sourceGraph || found == symbols.end() ||
      found->second.overloads.size() != 1)
    return nullptr;
  const auto &candidate = found->second.overloads.front();
  const auto &record = candidate.record();
  const auto *unit = sourceGraph->findUnit(record.sourceUnit);
  const auto *body = candidate.bodyDeclaration();
  if (!unit || unit->role != SourceUnitRole::StandardLibrary ||
      unit->standardLibraryName != "std/span" || candidate.ownerClass != 0 ||
      !body || !body->body() || record.intrinsic != IntrinsicKind::None ||
      record.requiresUnsafe || candidate.parameterTypes.size() != 1)
    return nullptr;
  const auto &input = candidate.parameterTypes.front();
  return input.kind == SemanticType::Reference &&
                 input.referenceAccess == AccessMode::ReadOnly &&
                 input.arguments.size() == 1 &&
                 input.arguments.front().kind == SemanticType::Array
             ? &candidate
             : nullptr;
}

auto SemanticVisitor::Impl::analyzeArrayMemberCall(
    const Call &call, const Get &member,
    const std::vector<SemanticType> &argumentTypes, const Token &paren)
    -> void {
  if (member.name().lexeme == "as_span") {
    currentType = SemanticType::Unknown;
    if (!argumentTypes.empty()) {
      report(paren, "Fixed array 'as_span' expects no arguments.", "GTI-S2016");
      return;
    }
    const auto *factory = arraySpanFactory();
    if (!factory) {
      report(member.name(), "Import std.span to use fixed array 'as_span'.",
             "GTI-S2016");
      return;
    }
    const std::vector<SemanticType> types{memberAccessObjectType(member)};
    CallableCandidate selected;
    std::vector<SemanticType> typeArguments;
    std::vector<CompileTimeValue> valueArguments;
    ConstraintFailure failure;
    if (!tryInstantiateFunction(*factory, {}, {}, types, call.arguments(),
                                selected, typeArguments, valueArguments,
                                &failure)) {
      if (hasConstraintFailure(failure))
        reportConstraintFailure(paren, failure);
      else
        report(paren, "Cannot form a span over this fixed array.", "GTI-S2016");
      return;
    }
    if (!callArgumentMatches(selected.parameterTypes.front(), types.front(),
                             member.object())) {
      reportCallArgumentMismatch(0, selected.parameterTypes.front(),
                                 types.front(), member.object(), "Fixed array");
      return;
    }
    recordResolvedCall(call, selected, std::move(typeArguments),
                       std::move(valueArguments), {}, {},
                       CallReceiverMode::None, &member.object());
    currentType = callExpressionType(selected.returnType);
    return;
  }
  const bool generatedBegin =
      member.name().generated &&
      (member.name().lexeme == "begin" || member.name().lexeme == "begin_mut");
  const bool generatedEnd =
      member.name().generated && member.name().lexeme == "end";
  if (member.name().lexeme != "size" && !generatedBegin && !generatedEnd) {
    currentType = SemanticType::Unknown;
    return;
  }
  if (!argumentTypes.empty()) {
    report(paren,
           "Fixed array '" + member.name().lexeme + "' expects no arguments.",
           "GTI-S2016");
  }
  currentType = SemanticType::UInt64;
  // The builtin member carries its identity to MIR as an intrinsic: the
  // call names no declaration, so without the record the lowered Call
  // would be target-less and unnameable by a backend.
  ResolvedCallInfo resolved{.returnType = currentType,
                            .intrinsic = generatedBegin
                                             ? IntrinsicKind::ArrayRangeBegin
                                             : IntrinsicKind::ArraySize};
  semanticModel.record(call, resolved);
  recordSelectedCallOccurrence(call, std::move(resolved));
}

auto SemanticVisitor::Impl::textViewAdapters(std::string_view name,
                                             std::string_view libraryUnit) const
    -> std::vector<CallableCandidate> {
  // A builtin counted view has no source class body. Only ordinary functions
  // from the trusted library units supply its forwarded operations.
  const auto &symbols = activeNamespaceSymbols();
  const auto found = symbols.find("gti_internal::" + std::string(name));
  if (found == symbols.end() || sourceGraph == nullptr)
    return {};
  std::vector<CallableCandidate> candidates;
  for (const auto &candidate : found->second.overloads) {
    const auto *unit = sourceGraph->findUnit(candidate.record().sourceUnit);
    if (unit == nullptr || unit->role != SourceUnitRole::StandardLibrary ||
        unit->standardLibraryName != libraryUnit || candidate.ownerClass != 0 ||
        candidate.declaration == nullptr ||
        candidate.bodyDeclaration()->body() == nullptr ||
        candidate.record().intrinsic != IntrinsicKind::None ||
        candidate.record().requiresUnsafe || candidate.parameterPack ||
        !candidate.record().genericParameters.empty() ||
        candidate.parameterTypes.empty() ||
        (candidate.parameterTypes.front() !=
             SemanticType::referenceTo(SemanticType::StringView,
                                       AccessMode::ReadOnly) &&
         candidate.parameterTypes.front() !=
             SemanticType::referenceTo(SemanticType::StringView,
                                       AccessMode::Mutable) &&
         candidate.parameterTypes.front() != SemanticType::StringView))
      continue;
    candidates.push_back(candidate);
  }
  return candidates;
}

auto SemanticVisitor::Impl::textViewMemberFactories(
    std::string_view member) const -> std::vector<CallableCandidate> {
  auto candidates =
      textViewAdapters("text_view_" + std::string(member), "std/string_view");
  auto owned =
      textViewAdapters("text_owned_" + std::string(member), "std/string");
  candidates.insert(candidates.end(), std::make_move_iterator(owned.begin()),
                    std::make_move_iterator(owned.end()));
  return candidates;
}

auto SemanticVisitor::Impl::textViewMemberFactory(std::string_view member) const
    -> std::optional<CallableCandidate> {
  auto candidates = textViewMemberFactories(member);
  if (candidates.empty())
    return std::nullopt;
  return std::move(candidates.front());
}

auto SemanticVisitor::Impl::matchTextViewOverloads(
    std::span<const CallableCandidate> candidates,
    std::span<const ExprPtr *const> inputs, std::span<const SemanticType> types)
    -> std::vector<TextViewOverload> {
  std::vector<TextViewOverload> viable;
  for (const auto &candidate : candidates) {
    if (candidate.parameterTypes.size() != inputs.size())
      continue;
    TextViewOverload match{.candidate = &candidate};
    std::size_t index = 0;
    for (; index < inputs.size(); ++index) {
      const auto kind = functionCallArgumentMatch(
          candidate, index, types[index], *inputs[index], false);
      if (kind == CallArgumentMatchKind::Mismatch)
        break;
      if (kind == CallArgumentMatchKind::EphemeralReadBorrow)
        match.ephemeralBorrowArguments.push_back(index);
      if (kind == CallArgumentMatchKind::ContextualIntegerLiteral)
        match.contextualIntegerLiteralArguments.push_back(index);
    }
    if (index == inputs.size())
      viable.push_back(std::move(match));
  }
  // Match ordinary calls: exact candidates take precedence over the single
  // fallback tier for temporary borrows and contextual integer literals.
  const auto fallback = [](const TextViewOverload &match) {
    return !match.ephemeralBorrowArguments.empty() ||
           !match.contextualIntegerLiteralArguments.empty();
  };
  if (std::any_of(
          viable.begin(), viable.end(),
          [&](const TextViewOverload &match) { return !fallback(match); }))
    std::erase_if(viable, fallback);
  return viable;
}

auto SemanticVisitor::Impl::analyzeStringViewAddition(
    const Binary &expression, const SemanticType &rightType) -> bool {
  // Primitive views have no source class body. Bind only adapters owned by
  // std/string; public alias spellings cannot establish this capability.
  // Allocation and copying remain ordinary source functions.
  const auto &symbols = activeNamespaceSymbols();
  const auto found = symbols.find("gti_internal::text_view_concat");
  if (sourceGraph == nullptr || found == symbols.end())
    return false;
  std::optional<CallableCandidate> selected;
  std::vector<std::size_t> ephemeral;
  for (const auto &candidate : found->second.overloads) {
    const auto *unit = sourceGraph->findUnit(candidate.record().sourceUnit);
    if (unit == nullptr || unit->role != SourceUnitRole::StandardLibrary ||
        unit->standardLibraryName != "std/string" ||
        candidate.ownerClass != 0 || candidate.declaration == nullptr ||
        candidate.bodyDeclaration()->body() == nullptr ||
        candidate.record().intrinsic != IntrinsicKind::None ||
        candidate.record().requiresUnsafe || candidate.parameterPack ||
        !candidate.record().genericParameters.empty() ||
        candidate.parameterTypes.size() != 2 ||
        candidate.parameterTypes.front() != SemanticType::StringView ||
        candidate.returnType.kind != SemanticType::Class ||
        containsBorrowedState(candidate.returnType) ||
        (candidate.parameterTypes[1] != SemanticType::StringView &&
         candidate.parameterTypes[1] !=
             SemanticType::referenceTo(candidate.returnType,
                                       AccessMode::ReadOnly)))
      continue;
    const auto match = functionCallArgumentMatch(candidate, 1, rightType,
                                                 expression.right(), false);
    if (match != CallArgumentMatchKind::Exact &&
        match != CallArgumentMatchKind::EphemeralReadBorrow)
      continue;
    if (selected)
      return false;
    selected = candidate;
    if (match == CallArgumentMatchKind::EphemeralReadBorrow)
      ephemeral.push_back(1);
  }
  if (!selected)
    return false;
  requireFunctionDefinition(*selected, expression.oper());
  std::vector<const ExprPtr *> inputs{&expression.left(), &expression.right()};
  validateCallPlaceExclusivityImpl(selected->parameterTypes, inputs,
                                   expression.oper());
  semanticModel.recordOperator(
      expression,
      ResolvedOperatorInfo{.operandArguments = true,
                           .function = selected->id,
                           .declaration = selected->declaration,
                           .kind = OverloadedOperator::Plus,
                           .returnType = selected->returnType,
                           .parameterTypes = selected->parameterTypes,
                           .ephemeralBorrowArguments = std::move(ephemeral)});
  currentType = selected->returnType;
  return true;
}

auto SemanticVisitor::Impl::analyzeStringViewComparison(
    const Binary &expression, const SemanticType &rightType) -> bool {
  const bool twoViews = rightType == SemanticType::StringView;
  const char *operation;
  switch (expression.oper().kind) {
  case TokenKind::EQUAL_EQUAL:
    // View-to-view equality already compares counted bytes in the compiler.
    if (twoViews)
      return false;
    operation = "equal";
    break;
  case TokenKind::BANG_EQUAL:
    if (twoViews)
      return false;
    operation = "not_equal";
    break;
  case TokenKind::LESS:
    operation = "less";
    break;
  case TokenKind::LESS_EQUAL:
    operation = "less_equal";
    break;
  case TokenKind::GREATER:
    operation = "greater";
    break;
  case TokenKind::GREATER_EQUAL:
    operation = "greater_equal";
    break;
  default:
    return false;
  }
  std::string adapter = twoViews ? "text_compare_" : "text_compare_owned_";
  adapter += operation;
  const auto candidates =
      textViewAdapters(adapter, twoViews ? "std/string_view" : "std/string");
  std::vector<const ExprPtr *> inputs{&expression.left(), &expression.right()};
  const std::array types{SemanticType(SemanticType::StringView), rightType};
  auto viable = matchTextViewOverloads(candidates, inputs, types);
  if (viable.size() != 1)
    return false;
  const auto &selected = *viable.front().candidate;
  requireFunctionDefinition(selected, expression.oper());
  validateCallPlaceExclusivityImpl(selected.parameterTypes, inputs,
                                   expression.oper());
  semanticModel.recordOperator(
      expression,
      ResolvedOperatorInfo{.operandArguments = true,
                           .function = selected.id,
                           .declaration = selected.declaration,
                           .kind = *binaryOperator(expression.oper().kind),
                           .returnType = selected.returnType,
                           .parameterTypes = selected.parameterTypes,
                           .ephemeralBorrowArguments = std::move(
                               viable.front().ephemeralBorrowArguments)});
  currentType = selected.returnType;
  return true;
}

auto SemanticVisitor::Impl::payloadEnumComparison(TokenKind operation) const
    -> const CallableCandidate * {
  const char *name = operation == TokenKind::EQUAL_EQUAL
                         ? "gti_internal::payload_enum_equal"
                     : operation == TokenKind::BANG_EQUAL
                         ? "gti_internal::payload_enum_not_equal"
                         : nullptr;
  if (!name || !sourceGraph)
    return nullptr;
  const auto &symbols = activeNamespaceSymbols();
  const auto found = symbols.find(name);
  if (found == symbols.end() || found->second.overloads.size() != 1)
    return nullptr;
  const auto &candidate = found->second.overloads.front();
  const auto *unit = sourceGraph->findUnit(candidate.record().sourceUnit);
  const auto operand = [&](const SemanticType &type) {
    return type.kind == SemanticType::Reference &&
           type.referenceAccess == AccessMode::ReadOnly &&
           type.arguments.size() == 1 &&
           type.arguments.front().kind == SemanticType::TypeParameter;
  };
  return unit && unit->role == SourceUnitRole::StandardLibrary &&
                 unit->standardLibraryName == "std/meta" &&
                 candidate.ownerClass == 0 &&
                 candidate.returnType == SemanticType::Bool &&
                 candidate.record().genericParameters.size() == 1 &&
                 candidate.parameterTypes.size() == 2 &&
                 operand(candidate.parameterTypes[0]) &&
                 candidate.parameterTypes[0] == candidate.parameterTypes[1]
             ? &candidate
             : nullptr;
}

auto SemanticVisitor::Impl::readOnlyValuesCompare(const SemanticType &type,
                                                  const Token &site) const
    -> bool {
  auto worker = unevaluatedExpressionWorker();
  const std::vector<std::string> global;
  worker->prepareRequirementLookup(&global, currentSourceUnit);
  worker->unsafeDepth = 0;
  // Asking again whether the enclosing enum is comparable is not a cycle here:
  // the answer is the one being proved (see activePayloadComparisons).
  worker->activeRequirementQueries.clear();
  worker->typeParameterScopes.emplace_back();
  worker->typePackScopes.emplace_back();
  worker->beginScope();
  const auto spell = [&](TokenKind kind, std::string lexeme) {
    Token token = site;
    token.kind = kind;
    token.lexeme = std::move(lexeme);
    token.generated = true;
    token.expansion = 0;
    return token;
  };
  const Token operands[] = {spell(TokenKind::IDENTIFIER, "left"),
                            spell(TokenKind::IDENTIFIER, "right")};
  for (const auto &operand : operands) {
    Symbol symbol;
    symbol.type = SemanticType::referenceTo(type, AccessMode::ReadOnly);
    symbol.declaration = operand;
    symbol.sourceUnit = currentSourceUnit;
    symbol.bindingKind = SemanticBindingKind::Parameter;
    symbol.toolingSymbol = worker->recordToolingSymbol(
        operand, SymbolKind::RequirementParameter, operand.lexeme, symbol.type);
    worker->scopes.back().emplace(operand.lexeme, std::move(symbol));
  }
  const Binary comparison(std::make_unique<Variable>(operands[0]),
                          spell(TokenKind::EQUAL_EQUAL, "=="),
                          std::make_unique<Variable>(operands[1]));
  return worker->analyze(comparison) == SemanticType::Bool &&
         !hasErrorDiagnostics(worker->diagnostics);
}

auto SemanticVisitor::Impl::incomparablePayload(const SemanticType &type,
                                                const Token &site) const
    -> std::optional<IncomparablePayload> {
  const auto enumeration = enumTypeFor(type);
  auto &active = activePayloadComparisons;
  // A recursive query through an owning class ends at the enum being proved.
  if (!enumeration || !enumeration->payload ||
      std::find(active.begin(), active.end(), type) != active.end())
    return std::nullopt;
  active.push_back(type);
  struct Pop {
    std::vector<SemanticType> &active;
    ~Pop() { active.pop_back(); }
  } pop{active};
  for (const auto &variant : enumeration->enumerators)
    for (std::size_t index = 0; index < variant.payloadTypes.size(); ++index) {
      SemanticType field = variant.payloadTypes[index];
      if (field.kind == SemanticType::Reference)
        field = SemanticType(field.arguments.front());
      // Each concrete instance checks a field that still has open types.
      if (containsOpenTypeParameter(field) || isNumeric(field))
        continue;
      if (field.kind == SemanticType::Enum) {
        if (auto nested = incomparablePayload(field, site))
          return nested;
        continue;
      }
      // A fixed array has no element comparison. Any other field is usable
      // when two read-only values of it compare as one bool, outside the
      // scope and access of the code that compares the enum.
      const bool usable = field.kind != SemanticType::Array &&
                          constraintQueryAttempts(nullptr, nullptr, [&] {
                            return readOnlyValuesCompare(field, site);
                          });
      if (!usable)
        return IncomparablePayload{
            .enumeration = type,
            .variant = variant.declaration->name.lexeme,
            .field = variant.declaration->payload[index].name.lexeme,
            .type = std::move(field)};
    }
  return std::nullopt;
}

auto SemanticVisitor::Impl::analyzePayloadEnumComparison(
    const Binary &expression, const SemanticType &leftType,
    const SemanticType &rightType) -> bool {
  const auto *adapter = payloadEnumComparison(expression.oper().kind);
  if (!adapter || leftType.kind != SemanticType::Enum || leftType != rightType)
    return false;
  const auto enumeration = enumTypeFor(leftType);
  if (!enumeration || !enumeration->payload)
    return false;
  currentType = SemanticType::Bool;
  if (const auto field = incomparablePayload(leftType, expression.oper())) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2067", DiagnosticPhase::Semantics, expression.oper(),
        "Values of payload enum '" + typeSpelling(leftType) +
            "' cannot be compared: field '" + field->field + "' of case '" +
            typeSpelling(field->enumeration) + "::" + field->variant +
            "' has type '" + typeSpelling(field->type) +
            "', which has no usable '=='.");
    diagnostic.hints.emplace_back(
        "Test the case with 'switch' or 'if (case ...)' instead, or give the "
        "field type a public read-only 'bool operator=='.");
    diagnostics.emplace_back(std::move(diagnostic));
    return true;
  }
  // Concrete reanalysis selects the instance of an enum with open arguments.
  if (containsOpenTypeParameter(leftType))
    return true;
  CallableCandidate selected = *adapter;
  const auto parameter =
      SemanticType::referenceTo(leftType, AccessMode::ReadOnly);
  selected.parameterTypes = {parameter, parameter};
  std::vector<const ExprPtr *> inputs{&expression.left(), &expression.right()};
  std::vector<std::size_t> ephemeral;
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    const auto match = functionCallArgumentMatch(selected, index, leftType,
                                                 *inputs[index], false);
    if (match == CallArgumentMatchKind::EphemeralReadBorrow) {
      ephemeral.push_back(index);
    } else if (match != CallArgumentMatchKind::Exact) {
      reportCallArgumentMismatch(index, parameter, leftType, *inputs[index],
                                 "Payload enum comparison");
      return true;
    }
  }
  validateCallPlaceExclusivityImpl(selected.parameterTypes, inputs,
                                   expression.oper());
  semanticModel.recordOperator(
      expression,
      ResolvedOperatorInfo{.operandArguments = true,
                           .function = selected.id,
                           .declaration = selected.declaration,
                           .kind = *binaryOperator(expression.oper().kind),
                           .returnType = SemanticType::Bool,
                           .parameterTypes = std::move(selected.parameterTypes),
                           .typeArguments = {leftType},
                           .ephemeralBorrowArguments = std::move(ephemeral)});
  return true;
}

auto SemanticVisitor::Impl::recordLiteralTextConcatenation(
    const Binary &expression) -> void {
  const auto *operation = semanticModel.findOperator(expression);
  if (!operation || !sourceGraph)
    return;
  const auto *function = semanticModel.findFunction(operation->function);
  const auto *unit =
      function ? sourceGraph->findUnit(function->sourceUnit) : nullptr;
  if (!unit || unit->role != SourceUnitRole::StandardLibrary ||
      unit->standardLibraryName != "std/string")
    return;
  const auto operand =
      [&](const Expr *expr) -> std::optional<LiteralTextConcatenation> {
    while (const auto *group = exprAs<Grouping>(expr))
      expr = group->expression().get();
    if (const auto *literal = exprAs<LiteralExpr>(expr)) {
      if (const auto *text = std::get_if<std::string>(&literal->value()))
        return LiteralTextConcatenation{.size = text->size()};
    }
    const auto *nested = expr ? semanticModel.findOperator(*expr) : nullptr;
    return nested ? nested->literalText : std::nullopt;
  };
  const auto left = operand(expression.left().get());
  const auto right = operand(expression.right().get());
  if (!left || !right || right->size > std::string{}.max_size() - left->size)
    return;
  FunctionId factory = left->factory ? left->factory : right->factory;
  if (left->factory && right->factory && left->factory != right->factory)
    return;
  if (!factory && operation->operandArguments &&
      operation->parameterTypes ==
          std::vector<SemanticType>{SemanticType::StringView,
                                    SemanticType::StringView})
    factory = operation->function;
  const auto *producer = semanticModel.findFunction(factory);
  if (!producer || producer->returnType != operation->returnType ||
      producer->parameterTypes !=
          std::vector<SemanticType>{SemanticType::StringView,
                                    SemanticType::StringView})
    return;
  // Only the selected library operations participate. User operators and
  // arbitrary constant-valued expressions retain their calls and effects.
  if (!operation->operandArguments &&
      (function->ownerClass != producer->returnType.classId ||
       operation->parameterTypes.size() != 1 ||
       (operation->parameterTypes.front() != SemanticType::StringView &&
        operation->parameterTypes.front() !=
            SemanticType::referenceTo(producer->returnType,
                                      AccessMode::ReadOnly))))
    return;
  auto folded = *operation;
  folded.literalText = LiteralTextConcatenation{
      .factory = factory, .size = left->size + right->size};
  semanticModel.recordOperator(expression, std::move(folded));
}

auto SemanticVisitor::Impl::analyzeStringViewMemberCall(
    const Call &call, const Get &member,
    const std::vector<SemanticType> &argumentTypes, const Token &paren)
    -> void {
  auto candidates = textViewMemberFactories(member.name().lexeme);
  if (!candidates.empty()) {
    std::vector<const ExprPtr *> inputs{&member.object()};
    for (const auto &argument : call.arguments())
      inputs.push_back(&argument);
    std::vector<SemanticType> types{memberAccessObjectType(member)};
    types.insert(types.end(), argumentTypes.begin(), argumentTypes.end());
    std::erase_if(candidates, [&](const CallableCandidate &candidate) {
      return candidate.parameterTypes.size() != inputs.size();
    });
    if (candidates.empty()) {
      report(paren,
             "Text-view '" + member.name().lexeme +
                 "' has the wrong number of arguments.",
             "GTI-S2035");
      currentType = SemanticType::Unknown;
      return;
    }
    auto viable = matchTextViewOverloads(candidates, inputs, types);
    if (viable.size() != 1) {
      if (viable.empty() && candidates.size() == 1) {
        const auto &candidate = candidates.front();
        for (std::size_t index = 0; index < inputs.size(); ++index) {
          if (functionCallArgumentMatch(candidate, index, types[index],
                                        *inputs[index], false) ==
              CallArgumentMatchKind::Mismatch) {
            reportCallArgumentMismatch(index, candidate.parameterTypes[index],
                                       types[index], *inputs[index],
                                       "Text-view");
            break;
          }
        }
      } else if (std::find(types.begin(), types.end(), SemanticType::Unknown) ==
                 types.end()) {
        report(paren,
               (viable.empty() ? "No matching overload for text-view '"
                               : "Ambiguous call to text-view '") +
                   member.name().lexeme + "'.",
               "GTI-S2022");
      }
      currentType = SemanticType::Unknown;
      return;
    }
    auto &match = viable.front();
    const auto &factory = *match.candidate;
    for (std::size_t index : match.contextualIntegerLiteralArguments)
      adoptContextualIntegerLiteralArgument(*inputs[index],
                                            factory.parameterTypes[index]);
    validateCallPlaceExclusivityImpl(factory.parameterTypes, inputs, paren);
    // A writable receiver or argument is a mutable use of its binding.
    for (std::size_t index = 0; index < inputs.size(); ++index)
      if (factory.parameterTypes[index].kind == SemanticType::Reference &&
          factory.parameterTypes[index].referenceAccess == AccessMode::Mutable)
        recordMutableBindingUse(*inputs[index]);
    recordResolvedCall(call, factory, {}, {},
                       std::move(match.ephemeralBorrowArguments), {},
                       CallReceiverMode::None, &member.object());
    currentType = callExpressionType(factory.returnType);
    return;
  }
  if (member.name().lexeme != "size" && member.name().lexeme != "empty") {
    currentType = SemanticType::Unknown;
    return;
  }
  if (!argumentTypes.empty()) {
    report(paren,
           "std::string_view '" + member.name().lexeme +
               "' expects no arguments.",
           "GTI-S2035");
  }
  const bool size = member.name().lexeme == "size";
  currentType = size ? SemanticType::UInt64 : SemanticType::Bool;
  // The builtin view members carry their identity to MIR as intrinsics:
  // the call names no declaration, so without this record the lowered
  // Call would be target-less and the backends could not name it.
  ResolvedCallInfo resolved{.returnType = currentType,
                            .intrinsic = size ? IntrinsicKind::StringViewSize
                                              : IntrinsicKind::StringViewEmpty,
                            .dispatchOwner = SemanticType::StringView};
  semanticModel.record(call, resolved);
  recordSelectedCallOccurrence(call, std::move(resolved));
}

auto SemanticVisitor::Impl::analyzeStringViewIndexAfterOperands(
    const ExprPtr &object, const ExprPtr &index, const SemanticType &indexType,
    const Token &) -> SemanticType {
  if (indexType != SemanticType::Unknown && !isInteger(indexType)) {
    report(expressionToken(index),
           "std::string_view index must have an integer type, not '" +
               typeSpelling(indexType) + "'.",
           "GTI-S2035");
  }
  const auto *literal = object ? exprAs<LiteralExpr>(object.get()) : nullptr;
  const auto *text = literal == nullptr
                         ? nullptr
                         : std::get_if<std::string>(&literal->value());
  if (text != nullptr) {
    if (const std::optional<IntegerConstant> constant =
            integerConstant(index.get());
        constant &&
        (constant->negative || constant->magnitude >= text->size())) {
      report(expressionToken(index),
             "String-view index is outside the valid range [0, " +
                 std::to_string(text->size()) + ").",
             "GTI-S2035");
    }
  }
  return SemanticType::Char;
}

auto SemanticVisitor::Impl::analyzeArrayIndexAfterOperands(
    const SemanticType &objectType, const ExprPtr &index,
    const SemanticType &indexType, const Token &bracket) -> SemanticType {
  if (objectType != SemanticType::Unknown &&
      (objectType.kind != SemanticType::Array ||
       objectType.arguments.size() != 1)) {
    report(bracket, "Indexing requires a fixed array value.", "GTI-S2016");
    return SemanticType::Unknown;
  }
  if (indexType != SemanticType::Unknown && !isInteger(indexType)) {
    report(expressionToken(index),
           "Fixed array index must have an integer type, not '" +
               typeSpelling(indexType) + "'.",
           "GTI-S2016");
  }
  if (objectType.kind != SemanticType::Array ||
      objectType.arguments.size() != 1) {
    return SemanticType::Unknown;
  }
  if (objectType.arrayLengthParameterId == 0) {
    if (const std::optional<IntegerConstant> constant =
            integerConstant(index.get());
        constant &&
        (constant->negative || constant->magnitude >= objectType.arrayLength)) {
      report(expressionToken(index),
             "Fixed array index is outside the valid range [0, " +
                 std::to_string(objectType.arrayLength) + ").",
             "GTI-S2016");
    }
  }
  return objectType.arguments[0];
}

auto SemanticVisitor::Impl::isDefaultInitializable(const SemanticType &type,
                                                   bool requirePublic) const
    -> bool {
  switch (type.kind) {
  case SemanticType::Int8:
  case SemanticType::Int16:
  case SemanticType::Int32:
  case SemanticType::Int64:
  case SemanticType::UInt8:
  case SemanticType::UInt16:
  case SemanticType::UInt32:
  case SemanticType::UInt64:
  case SemanticType::Float:
  case SemanticType::Double:
  case SemanticType::Bool:
  case SemanticType::Char:
  case SemanticType::StringView:
  case SemanticType::RawPointer:
    return true;
  case SemanticType::TypeParameter:
    return !requirePublic ||
           constraintImplies(constraintOf(type),
                             GenericConstraintKind::DefaultInitializable);
  case SemanticType::Array:
    return (type.arrayLengthParameterId == 0 && type.arrayLength == 0) ||
           (type.arguments.size() == 1 &&
            isDefaultInitializable(type.arguments[0], requirePublic));
  case SemanticType::Class: {
    const ClassInfo *owner = classInfo(type);
    if (owner == nullptr || owner->abstract) {
      return false;
    }
    if (const ConstructorInfo *constructor = defaultConstructor(*owner)) {
      const bool accessible = constructor->access == AccessModifier::Public ||
                              (!requirePublic && currentClass == owner->id);
      return accessible && !constructor->requiresUnsafe &&
             resolveDefaultConstruction(type) &&
             (!requestsStructuralDefaultConstruction(*constructor) ||
              classCanUseStructuralDefaultConstruction(type));
    }
    return classCanGenerateDefaultConstructor(type);
  }
  default:
    return false;
  }
}

auto SemanticVisitor::Impl::fixedArrayClassLeafType(const SemanticType &type)
    -> SemanticType {
  const SemanticType *leaf = &type;
  while (leaf->kind == SemanticType::Array && leaf->arguments.size() == 1 &&
         leaf->arrayLengthParameterId == 0 && leaf->arrayLength != 0) {
    leaf = &leaf->arguments.front();
  }
  return leaf->kind == SemanticType::Class
             ? *leaf
             : SemanticType(SemanticType::Unknown);
}

auto SemanticVisitor::Impl::resolveDefaultConstruction(const SemanticType &type,
                                                       bool baseSubobject) const
    -> std::optional<ResolvedConstructionInfo> {
  const ClassInfo *owner = classInfo(type);
  if (owner == nullptr || (owner->abstract && !baseSubobject)) {
    return std::nullopt;
  }

  const ConstructorInfo *constructor = defaultConstructor(*owner);
  if (constructor == nullptr) {
    if (!classCanGenerateDefaultConstructor(type)) {
      return std::nullopt;
    }
    return ResolvedConstructionInfo{.constructedType = type,
                                    .generatedDefault = true};
  }
  if (constructor->requiresUnsafe || !constructor->genericParameters.empty() ||
      (!(baseSubobject && constructor->access == AccessModifier::Protected) &&
       !canAccessMember(constructor->access, owner->id, type))) {
    return std::nullopt;
  }

  const GenericSubstitution substitution = classSubstitution(type);
  std::vector<AppliedConceptRequirement> requirements =
      defaultConstructorRequirements(*constructor, substitution);
  if (firstRequirementFailure(requirements)) {
    return std::nullopt;
  }

  std::vector<SemanticType> parameterTypes;
  parameterTypes.reserve(constructor->parameterTypes.size());
  for (const SemanticType &parameter : constructor->parameterTypes) {
    parameterTypes.push_back(substituteType(parameter, substitution));
  }
  std::vector<const Expr *> defaultArguments =
      constructor->declaration == nullptr
          ? std::vector<const Expr *>{}
          : omittedDefaultArguments(constructor->declaration->parameters(), 0);
  if (!parameterTypes.empty() &&
      defaultArguments.size() != parameterTypes.size()) {
    return std::nullopt;
  }

  return ResolvedConstructionInfo{
      .constructor = constructor->id,
      .declaration = constructor->declaration,
      .constructedType = type,
      .requirements = std::move(requirements),
      .parameterTypes = std::move(parameterTypes),
      .defaultArguments = std::move(defaultArguments),
      .borrowOrigin = constructor->borrowParameter ? BorrowOriginKind::Argument
                                                   : BorrowOriginKind::None,
      .borrowArgument =
          constructor->borrowParameter ? *constructor->borrowParameter : 0,
      .borrowAccess = constructor->borrowAccess,
      .generatedDefault = requestsStructuralDefaultConstruction(*constructor),
      .kind = ConstructorKind::Ordinary};
}

auto SemanticVisitor::Impl::defaultConstructorRequirements(
    const ConstructorInfo &constructor,
    const GenericSubstitution &substitution) const
    -> std::vector<AppliedConceptRequirement> {
  std::vector<AppliedConceptRequirement> requirements =
      constructor.requirements;
  for (AppliedConceptRequirement &requirement : requirements) {
    for (SemanticType &argument : requirement.arguments) {
      argument = substituteType(argument, substitution);
    }
  }
  return requirements;
}

auto SemanticVisitor::Impl::declaredDefaultConstructorApplies(
    const SemanticType &type) const -> bool {
  const ClassInfo *owner = classInfo(type);
  const ConstructorInfo *constructor =
      owner == nullptr ? nullptr : defaultConstructor(*owner);
  // A constructor template's own parameters are never deduced by default
  // construction; its status is not a property of the class arguments.
  if (constructor == nullptr || !constructor->genericParameters.empty()) {
    return true;
  }
  return !firstRequirementFailure(
      defaultConstructorRequirements(*constructor, classSubstitution(type)));
}

auto SemanticVisitor::Impl::genericTypeParameterCount(
    const std::vector<GenericParameterInfo> &parameters) -> std::size_t {
  return static_cast<std::size_t>(std::count_if(
      parameters.begin(), parameters.end(),
      [](const GenericParameterInfo &parameter) { return !parameter.value; }));
}

auto SemanticVisitor::Impl::genericValueParameterCount(
    const std::vector<GenericParameterInfo> &parameters) -> std::size_t {
  return parameters.size() - genericTypeParameterCount(parameters);
}

auto SemanticVisitor::Impl::constantFor(const Symbol &symbol) const
    -> const ConstantValue * {
  if (symbol.variableDeclaration != nullptr &&
      symbol.variableDeclaration->isThreadLocal())
    return nullptr;
  if (symbol.variableDeclaration != nullptr) {
    const BindingInfo *binding =
        semanticModel.findBinding(*symbol.variableDeclaration);
    if (binding == nullptr && instanceBaseModel != nullptr) {
      binding = instanceBaseModel->findBinding(*symbol.variableDeclaration);
    }
    if (binding != nullptr && binding->constant) {
      return &*binding->constant;
    }
  }
  return symbol.constant ? &*symbol.constant : nullptr;
}

auto SemanticVisitor::Impl::namedUnsignedConstant(
    const Token &name, const std::vector<std::string> *fromScope) const
    -> std::optional<std::uint64_t> {
  const Symbol *symbol = resolve(name);
  if (const ConstantValue *constant =
          symbol == nullptr ? nullptr : constantFor(*symbol))
    return constantUnsignedMagnitude(*constant);
  // Signatures are resolved before the bindings are evaluated. Until then
  // only the constants made of literals are known.
  if (genericDefaultConstants.empty())
    return std::nullopt;
  std::vector<std::string> scope = fromScope ? *fromScope : currentNamespace;
  if (currentClass) {
    scope = classInfo(*currentClass).namespaceScope;
    scope.push_back(classInfo(*currentClass).name.lexeme);
  }
  const auto constant = genericDefaultConstant(name, scope);
  // A binding that is found and has no value yet must be the recorded one, not
  // a local or an inner one of the same name.
  if (!constant ||
      (symbol != nullptr && symbol->variableDeclaration != constant->variable))
    return std::nullopt;
  return constant->value;
}

auto SemanticVisitor::Impl::genericValueArgument(
    const TypeRef &argument, const std::vector<std::string> *fromScope) const
    -> std::optional<CompileTimeValue> {
  if (argument.genericValueExpression) {
    const ArrayExtentEvaluation evaluation = evaluateResolvedArrayExtent(
        *argument.genericValueExpression, fromScope);
    if (evaluation.value) {
      return CompileTimeValue::uint64(*evaluation.value);
    }
    struct DependencyCheck {
      bool valid = false;
      bool dependent = false;
    };
    const auto dependency =
        [&](const auto &self,
            const ArrayExtentExpr &expression) -> DependencyCheck {
      if (expression.isAtom()) {
        if (std::holds_alternative<std::uint64_t>(expression.token.literal)) {
          return {.valid = true};
        }
        if (expression.token.kind != TokenKind::IDENTIFIER) {
          return {};
        }
        if (const std::optional<CompileTimeValue> parameter =
                resolveValueParameter(expression.token)) {
          return {.valid = true,
                  .dependent = parameter->kind == CompileTimeValue::Parameter};
        }
        return {
            .valid =
                namedUnsignedConstant(expression.token, fromScope).has_value()};
      }
      if (!expression.left || !expression.right) {
        return {};
      }
      const DependencyCheck left = self(self, *expression.left);
      const DependencyCheck right = self(self, *expression.right);
      return {.valid = left.valid && right.valid,
              .dependent = left.dependent || right.dependent};
    };
    const DependencyCheck check =
        dependency(dependency, *argument.genericValueExpression);
    if (!check.valid || !check.dependent)
      return std::nullopt;
    const auto bind = [&](const auto &self, const ArrayExtentExpr &source)
        -> std::shared_ptr<const GenericValueExpression> {
      if (!source.isAtom())
        return std::make_shared<GenericValueExpression>(
            GenericValueExpression{.kind = GenericValueExpression::Binary,
                                   .token = source.token,
                                   .left = self(self, *source.left),
                                   .right = self(self, *source.right)});
      if (const auto *literal =
              std::get_if<std::uint64_t>(&source.token.literal))
        return std::make_shared<GenericValueExpression>(
            GenericValueExpression{.value = *literal});
      if (const auto parameter = resolveValueParameter(source.token)) {
        if (parameter->expression)
          return parameter->expression;
        return std::make_shared<GenericValueExpression>(GenericValueExpression{
            .kind = parameter->kind == CompileTimeValue::Parameter
                        ? GenericValueExpression::Parameter
                        : GenericValueExpression::UInt64,
            .value = parameter->value,
            .parameterId = parameter->parameterId});
      }
      return std::make_shared<GenericValueExpression>(GenericValueExpression{
          .value = *namedUnsignedConstant(source.token, fromScope)});
    };
    return CompileTimeValue{.expression =
                                bind(bind, *argument.genericValueExpression)};
  }
  if (argument.name.segments.size() != 1 || !argument.arguments.empty() ||
      !argument.pointers.empty() || !argument.arrayExtents.empty() ||
      argument.reference) {
    return std::nullopt;
  }
  const Token &token = argument.name.last();
  if (token.kind == TokenKind::INT_LITERAL) {
    if (const auto *value = std::get_if<std::uint64_t>(&token.literal)) {
      return CompileTimeValue::uint64(*value);
    }
    return std::nullopt;
  }
  if (token.kind == TokenKind::IDENTIFIER) {
    if (const std::optional<CompileTimeValue> parameter =
            resolveValueParameter(token)) {
      return parameter;
    }
    if (const auto value = namedUnsignedConstant(token, fromScope))
      return CompileTimeValue::uint64(*value);
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::reportGenericValueArgumentFailure(
    const TypeRef &argument, std::string_view context) -> bool {
  if (!argument.genericValueExpression) {
    return false;
  }
  const ArrayExtentEvaluation evaluation =
      evaluateResolvedArrayExtent(*argument.genericValueExpression);
  const Token &location =
      evaluation.token == nullptr ? argument.name.last() : *evaluation.token;
  if (evaluation.error == ArrayExtentEvaluationError::Overflow ||
      evaluation.error == ArrayExtentEvaluationError::Underflow) {
    report(location,
           std::string(context) + " arithmetic " +
               (evaluation.error == ArrayExtentEvaluationError::Underflow
                    ? "underflows"
                    : "overflows") +
               " uint64_t.",
           "GTI-S2026");
    return true;
  }
  if (evaluation.error == ArrayExtentEvaluationError::ZeroDivisor) {
    report(location,
           std::string(context) +
               " arithmetic cannot divide or take modulo by zero.",
           "GTI-S2026");
    return true;
  }
  return false;
}

auto SemanticVisitor::Impl::evaluateResolvedArrayExtent(
    const ArrayExtentExpr &expression,
    const std::vector<std::string> *fromScope) const -> ArrayExtentEvaluation {
  if (expression.isAtom()) {
    if (const auto *value =
            std::get_if<std::uint64_t>(&expression.token.literal)) {
      return {.value = *value};
    }
    if (expression.token.kind == TokenKind::IDENTIFIER) {
      if (const std::optional<CompileTimeValue> parameter =
              resolveValueParameter(expression.token);
          parameter && parameter->kind == CompileTimeValue::UInt64) {
        return {.value = parameter->value};
      }
      if (const auto value = namedUnsignedConstant(expression.token, fromScope))
        return {.value = *value};
    }
    return {.error = ArrayExtentEvaluationError::NonLiteral,
            .token = &expression.token};
  }
  if (!expression.left || !expression.right) {
    return {.error = ArrayExtentEvaluationError::NonLiteral,
            .token = &expression.token};
  }

  const ArrayExtentEvaluation left =
      evaluateResolvedArrayExtent(*expression.left, fromScope);
  if (!left.value) {
    return left;
  }
  const ArrayExtentEvaluation right =
      evaluateResolvedArrayExtent(*expression.right, fromScope);
  if (!right.value) {
    return right;
  }

  const ConstantEvaluation evaluated = evaluateConstantBinary(
      expression.token.kind,
      ConstantValue{
          makeConstantInteger({.magnitude = *left.value}, {.width = 64})},
      ConstantValue{
          makeConstantInteger({.magnitude = *right.value}, {.width = 64})},
      CheckedIntegerDomain{.width = 64});
  if (evaluated) {
    return {.value = constantUnsignedMagnitude(*evaluated.value)};
  }
  if (evaluated.failure == ConstantEvaluationFailure::IntegerOverflow) {
    return {.error = expression.token.kind == TokenKind::MINUS
                         ? ArrayExtentEvaluationError::Underflow
                         : ArrayExtentEvaluationError::Overflow,
            .token = &expression.token};
  }
  if (evaluated.failure == ConstantEvaluationFailure::DivisionByZero ||
      evaluated.failure == ConstantEvaluationFailure::ModuloByZero) {
    return {.error = ArrayExtentEvaluationError::ZeroDivisor,
            .token = &expression.token};
  }
  return {.error = ArrayExtentEvaluationError::NonLiteral,
          .token = &expression.token};
}

auto SemanticVisitor::Impl::resolvedArrayExtent(
    const ArrayExtentExprPtr &extent,
    const std::vector<std::string> *fromScope) const
    -> std::optional<CompileTimeValue> {
  if (!extent) {
    return std::nullopt;
  }
  const ArrayExtentEvaluation evaluation =
      evaluateResolvedArrayExtent(*extent, fromScope);
  if (evaluation.value) {
    return CompileTimeValue::uint64(*evaluation.value);
  }
  if (extent->isAtom() && extent->token.kind == TokenKind::IDENTIFIER) {
    return resolveValueParameter(extent->token);
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::validateArrayExtent(
    const ArrayExtentExprPtr &extent) -> void {
  if (!extent) {
    return;
  }
  const ArrayExtentEvaluation evaluation = evaluateResolvedArrayExtent(*extent);
  if (evaluation.value) {
    semanticModel.record(*extent, CompileTimeValue::uint64(*evaluation.value));
    recordArrayExtentUses(*extent);
    return;
  }

  const Token &location =
      evaluation.token == nullptr ? extent->token : *evaluation.token;
  if (evaluation.error == ArrayExtentEvaluationError::NonLiteral &&
      location.kind == TokenKind::IDENTIFIER) {
    const std::optional<CompileTimeValue> value =
        resolveValueParameter(location);
    if (value) {
      recordGenericParameterUse(location, *value, OccurrenceRole::Read);
      if (extent->isAtom()) {
        semanticModel.record(*extent, *value);
        return;
      }
      report(location,
             "Array extent arithmetic currently requires integer literals; "
             "a uint64_t value generic parameter may only be used as the "
             "complete extent.",
             "GTI-S2026");
      return;
    }
    if (const Symbol *symbol = resolve(location);
        symbol != nullptr && constantFor(*symbol) != nullptr) {
      report(location,
             "Fixed array extents require a non-negative integer "
             "constexpr value.",
             "GTI-S2026");
      return;
    }
    report(location,
           "Fixed array extent '" + location.lexeme +
               "' is not an in-scope constexpr integer or uint64_t value "
               "generic parameter.",
           "GTI-S2026");
    return;
  }

  switch (evaluation.error) {
  case ArrayExtentEvaluationError::Overflow:
    report(location, "Fixed array extent arithmetic overflows uint64_t.",
           "GTI-S2026");
    return;
  case ArrayExtentEvaluationError::Underflow:
    report(location,
           "Fixed array extent arithmetic cannot produce a negative value.",
           "GTI-S2026");
    return;
  case ArrayExtentEvaluationError::ZeroDivisor:
    report(location,
           "Fixed array extent arithmetic cannot divide or take modulo by "
           "zero.",
           "GTI-S2026");
    return;
  case ArrayExtentEvaluationError::None:
  case ArrayExtentEvaluationError::NonLiteral:
    report(location,
           "Fixed array extent must be an integer constant expression or "
           "uint64_t value generic parameter.",
           "GTI-S2026");
    return;
  }
}

auto SemanticVisitor::Impl::validateSignatureConstants(
    const TypeRef &type, const SemanticType &resolved,
    const SemanticType &recorded) -> void {
  if (resolved == recorded)
    return;
  const auto namedIn = [&](const auto &self,
                           const ArrayExtentExpr &extent) -> const Token * {
    if (extent.isAtom())
      return extent.token.kind == TokenKind::IDENTIFIER &&
                     !resolveValueParameter(extent.token) &&
                     namedUnsignedConstant(extent.token, nullptr)
                 ? &extent.token
                 : nullptr;
    const Token *left = extent.left ? self(self, *extent.left) : nullptr;
    return left != nullptr ? left
           : extent.right  ? self(self, *extent.right)
                           : nullptr;
  };
  const auto constantIn = [&](const auto &self,
                              const TypeRef &written) -> const Token * {
    for (const ArrayExtentExprPtr &extent : written.arrayExtents)
      if (const Token *name = extent ? namedIn(namedIn, *extent) : nullptr)
        return name;
    if (written.genericValueExpression)
      return namedIn(namedIn, *written.genericValueExpression);
    for (const TypeRef &argument : written.arguments) {
      if (const Token *name = self(self, argument))
        return name;
      const Token &last = argument.name.last();
      if (argument.name.segments.size() == 1 && argument.arguments.empty() &&
          last.kind == TokenKind::IDENTIFIER && !resolveValueParameter(last) &&
          namedUnsignedConstant(last, nullptr))
        return &last;
    }
    return nullptr;
  };
  const Token *name = constantIn(constantIn, type);
  if (name == nullptr)
    return;
  Diagnostic diagnostic =
      makeDiagnostic("GTI-S2026", DiagnosticPhase::Semantics, *name,
                     "The value of constexpr binding '" + name->lexeme +
                         "' is not known where this signature is resolved.");
  diagnostic.hints.emplace_back(
      "In a function signature, use an integer literal, or a constexpr binding "
      "whose initializer is made of integer literals and other such bindings.");
  diagnostics.emplace_back(std::move(diagnostic));
}

auto SemanticVisitor::Impl::isWithinClass(ClassId owner) const -> bool {
  for (ClassId current = currentClass.value_or(0); current != 0;
       current = classInfo(current).enclosingClass) {
    if (current == owner)
      return true;
  }
  return false;
}

auto SemanticVisitor::Impl::memberDeclaringType(const SemanticType &type,
                                                ClassId owner) const
    -> SemanticType {
  std::vector<SemanticType> pending{type};
  std::vector<SemanticType> visited;
  while (!pending.empty()) {
    SemanticType current = pending.back();
    pending.pop_back();
    if (current.kind != SemanticType::Class || current.classId == 0 ||
        current.classId > classes.size() ||
        std::find(visited.begin(), visited.end(), current) != visited.end())
      continue;
    if (current.classId == owner)
      return current;
    visited.push_back(current);
    // Invalid inheritance cycles are diagnosed independently. Bound recovery
    // even when such a cycle transforms its generic arguments at each step.
    if (visited.size() > classes.size())
      return SemanticType::Unknown;
    const auto substitution = classSubstitution(current);
    for (const auto &base : classInfo(current.classId).bases)
      pending.push_back(substituteType(base.type, substitution));
  }
  return SemanticType::Unknown;
}

auto SemanticVisitor::Impl::canAccessMember(
    AccessModifier access, ClassId owner, const SemanticType &receiver,
    const SemanticType &lookupType) const -> bool {
  if (owner == 0 || access == AccessModifier::Public)
    return true;
  if (access == AccessModifier::Private)
    return isWithinClass(owner);
  const SemanticType *unwrapped = &receiver;
  while ((unwrapped->kind == SemanticType::Reference ||
          unwrapped->kind == SemanticType::RawPointer) &&
         unwrapped->arguments.size() == 1)
    unwrapped = &unwrapped->arguments.front();
  const SemanticType &object = *unwrapped;
  const SemanticType declaringType = memberDeclaringType(
      lookupType == SemanticType::Unknown ? object : lookupType, owner);
  for (ClassId context = currentClass.value_or(0); context != 0;
       context = classInfo(context).enclosingClass) {
    const SemanticType contextType = openClassType(context);
    const SemanticType contextOwner = memberDeclaringType(contextType, owner);
    if (contextOwner != SemanticType::Unknown &&
        (declaringType == SemanticType::Unknown ||
         declaringType == contextOwner) &&
        (context == owner || object == SemanticType::Unknown ||
         object == contextType || isPublicBaseConversion(object, contextType)))
      return true;
  }
  return false;
}

auto SemanticVisitor::Impl::validateNestedClassAccess(ClassId id,
                                                      const Token &use)
    -> bool {
  for (ClassId current = id; current != 0;
       current = classInfo(current).enclosingClass) {
    const ClassInfo &nested = classInfo(current);
    if (nested.enclosingClass != 0 &&
        !canAccessMember(nested.enclosingAccess, nested.enclosingClass)) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2007", DiagnosticPhase::Semantics, use,
          "Nested type '" + nested.name.lexeme + "' of '" +
              classInfo(nested.enclosingClass).name.lexeme + "' is " +
              std::string(accessModifierSpelling(nested.enclosingAccess)) +
              ".");
      diagnostic.related.push_back(
          {tokenSpan(nested.name), "Nested type is declared here."});
      diagnostics.emplace_back(std::move(diagnostic));
      return false;
    }
  }
  return true;
}

auto SemanticVisitor::Impl::validateClassPathAliases(const NamePath &path,
                                                     const Token &use) -> bool {
  for (std::size_t count = 1; count < path.segments.size(); ++count) {
    NamePath prefix(std::vector<Token>(path.segments.begin(),
                                       path.segments.begin() + count));
    if (const auto alias = resolveTypeAliasPath(prefix, currentNamespace);
        alias && !validateTypeAliasAccess(*alias, use)) {
      return false;
    }
  }
  return true;
}

auto SemanticVisitor::Impl::validateTypeAliasAccess(
    const ResolvedTypeAlias &alias, const Token &use) -> bool {
  for (const ResolvedTypeAlias &qualifier : alias.qualifiers) {
    if (!validateTypeAliasAccess(qualifier, use)) {
      return false;
    }
  }
  if (alias.compilerPrivate && !isCompilerTrustedRequester(use)) {
    reportCompilerPrivateAccess(use, alias.qualifiedName);
    return false;
  }
  if (alias.ownerClass != 0 &&
      !canAccessMember(alias.access, alias.ownerClass, SemanticType::Unknown,
                       alias.ownerType)) {
    const ClassInfo &owner = classInfo(alias.ownerClass);
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2007", DiagnosticPhase::Semantics, use,
        "Type alias '" + alias.declaration->name().lexeme + "' of '" +
            owner.name.lexeme + "' is " +
            std::string(accessModifierSpelling(alias.access)) + ".");
    diagnostic.related.push_back(
        {tokenSpan(alias.declaration->name()), "Type alias is declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
    return false;
  }
  if (alias.ownerClass != 0 && alias.ownerClass <= classes.size() &&
      !classInfo(alias.ownerClass).genericParameters.empty() &&
      !alias.specializedOwner && currentClass != alias.ownerClass) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2030", DiagnosticPhase::Semantics, use,
        "Type alias '" + alias.qualifiedName +
            "' belongs to a generic class; GTI cannot name a member through "
            "an unspecialized generic class path.");
    diagnostic.related.push_back({tokenSpan(classInfo(alias.ownerClass).name),
                                  "Generic owning type is declared here."});
    diagnostic.hints.emplace_back(
        "Write a specialized owning type before '::' (or a named alias to "
        "it), or use the alias inside its declaring generic class.");
    diagnostics.emplace_back(std::move(diagnostic));
    return false;
  }
  return true;
}

auto SemanticVisitor::Impl::validateType(const TypeRef &type,
                                         bool allowNativeFunctionType) -> void {
  const std::size_t diagnosticStart = diagnostics.size();
  if (type.referenceMutability && !type.reference) {
    report(*type.referenceMutability,
           "Mutable type access requires a checked reference; use 'mut T&'.",
           "GTI-S2030");
    return;
  }
  if (type.qualifiedOwner) {
    if (const std::optional<ConceptId> protocol =
            protocolConceptOwner(*type.qualifiedOwner, currentNamespace)) {
      if (!deferringTypeAliasConstraints)
        recordTypeUse(type);
      validateAssociatedTypePath(type, *protocol);
      return;
    }
    validateType(*type.qualifiedOwner);
    if (diagnostics.size() != diagnosticStart) {
      return;
    }
    const SemanticType owner = typeOf(*type.qualifiedOwner);
    if (owner.kind != SemanticType::Class) {
      report(type.qualifiedOwner->name.last(),
             "A qualified type member requires a class-like owner, but '" +
                 typeRefSpelling(*type.qualifiedOwner) + "' is not one.",
             "GTI-S2030");
      return;
    }
    if (type.name.last().completion) {
      captureQualifiedCompletion(type.name, type.qualifiedOwner.get(), true);
      return;
    }
    if (!resolveTypeAliasPath(type, currentNamespace)) {
      report(type.name.last(),
             "Type '" + typeSpelling(owner) + "' has no direct type alias '" +
                 type.name.last().lexeme + "'.",
             "GTI-S2030");
      return;
    }
  }
  if (type.name.last().completion) {
    if (type.name.segments.size() == 1) {
      captureUnqualifiedCompletion(type.name.last());
    } else {
      captureQualifiedCompletion(type.name);
    }
    return;
  }
  if (type.packExpansion &&
      (!allowPackTypeReference || !isActiveTypePack(type) ||
       !type.arguments.empty() || !type.pointers.empty() || type.reference ||
       !type.arrayExtents.empty())) {
    report(*type.packExpansion,
           "A type-list expansion must name one bare type pack in the final "
           "signature parameter or class type-pack argument position.",
           "GTI-S2023");
    return;
  }
  if (type.isFunctionSignature()) {
    const std::size_t count = *type.functionSignatureParameterCount;
    if (type.arguments.size() != count + 1) {
      report(type.name.last(), "Malformed function signature type.",
             "GTI-S2093");
      return;
    }
    if (!type.pointers.empty() || type.reference ||
        !type.arrayExtents.empty()) {
      report(type.name.last(),
             "A function signature has no object storage; use it as an "
             "alias target or a generic type argument.",
             "GTI-S2093");
    }
    for (std::size_t index = 0; index <= count; ++index) {
      const TypeRef &component = type.arguments[index];
      if (component.referenceMutability && !component.reference) {
        report(
            *component.referenceMutability,
            "A mutable signature parameter must be a reference; use 'mut T&'.",
            "GTI-S2093");
      }
      const bool enclosingAllowPack = allowPackTypeReference;
      allowPackTypeReference = component.packExpansion && index + 1 == count;
      validateType(component);
      allowPackTypeReference = enclosingAllowPack;
      const SemanticType resolved = typeOf(component);
      if (component.packExpansion && resolved.kind == SemanticType::TypePack) {
        for (const SemanticType &element : resolved.arguments) {
          if (element == SemanticType::Void ||
              element.kind == SemanticType::FunctionSignature) {
            report(component.name.last(),
                   "Function signature parameter packs must expand to value "
                   "or reference types, not void or function signatures.",
                   "GTI-S2093");
          }
          validateReferenceReferent(element, component.name.last());
        }
        continue;
      }
      if (resolved.kind == SemanticType::FunctionSignature ||
          (index < count && resolved == SemanticType::Void) ||
          (index == count && resolved.kind == SemanticType::Array)) {
        report(component.name.last(),
               index < count
                   ? "Function signature parameters must be value or reference "
                     "types; use '()' for an empty parameter list."
                   : "A function signature result must be void, a value, or "
                     "a reference, not an array or another function signature.",
               "GTI-S2093");
      } else {
        validateReferencePlacement(component, true,
                                   "function signature component", false, true);
      }
    }
    return;
  }
  if (type.isNativeFunction()) {
    const Token &location = type.name.last();
    if (!allowNativeFunctionType) {
      report(location,
             "A native function type must be named by a namespace-scope "
             "'using' declaration before it is used.",
             "GTI-S2076");
    }
    const std::size_t parameterCount =
        type.nativeFunctionParameterCount.value_or(0);
    const bool exactShape = type.arguments.size() == parameterCount + 1;
    if (!exactShape) {
      report(location, "Malformed native function type.", "GTI-S2076");
      return;
    }
    if (!type.pointers.empty() || !type.arrayExtents.empty() ||
        type.reference) {
      report(location,
             "A native function type cannot carry pointer, array, "
             "reference, or const suffixes; the type already represents "
             "a nullable C function pointer.",
             "GTI-S2076");
    }
    for (std::size_t index = 0; index < parameterCount; ++index) {
      validateType(type.arguments[index]);
    }
    validateType(type.arguments.back());
    const SemanticType resolved = baseTypeOf(type, currentNamespace);
    const SemanticType *returnType = resolved.nativeFunctionReturnType();
    if (returnType == nullptr ||
        !nativeFunctionBoundaryTypeAllowed(*returnType, true)) {
      report(type.arguments.back().name.last(),
             "A native function return must be void, a fixed-width C ABI "
             "value, c_string, a passive [[c_abi]] record, or one raw "
             "recursive pointer to an admitted C ABI pointee.",
             "GTI-S2076");
    }
    const auto parameters = resolved.nativeFunctionParameterTypes();
    for (std::size_t index = 0; index < parameters.size(); ++index) {
      if (!nativeFunctionBoundaryTypeAllowed(parameters[index], false)) {
        report(
            type.arguments[index].name.last(),
            "A native function parameter must be an immutable "
            "fixed-width C ABI value, c_string, a passive [[c_abi]] "
            "record, or a recursive raw pointer to an admitted C ABI pointee.",
            "GTI-S2076");
      }
    }
    return;
  }
  if (type.name.last().kind == TokenKind::AUTO) {
    report(type.name.last(),
           "'auto' is only valid for an initialized local binding.",
           "GTI-S2028");
    return;
  }
  if (reportCompilerPrivatePath(type.name)) {
    for (const TypeRef &argument : type.arguments) {
      if (argument.genericArgumentSyntax != GenericArgumentSyntax::Value) {
        validateType(argument);
      }
    }
    return;
  }
  const CompilerCapabilityTypeKind compilerCapability =
      compilerCapabilityType(type);
  semanticModel.recordCompilerCapabilityType(type, compilerCapability);
  recordTypeUse(type);
  if (baseTypeOf(type, currentNamespace).kind ==
          SemanticType::FunctionSignature &&
      (!type.pointers.empty() || type.reference ||
       !type.arrayExtents.empty())) {
    report(type.name.last(),
           "A function signature has no object storage; pointers, references, "
           "and arrays of signatures are not supported.",
           "GTI-S2093");
  }
  if (!type.pointers.empty()) {
    const SemanticType pointee = baseTypeOf(type, currentNamespace);
    if (type.name.last().kind == TokenKind::AUTO ||
        pointee == SemanticType::NullPtr ||
        pointee.kind == SemanticType::TypeName ||
        pointee.kind == SemanticType::Function ||
        pointee.kind == SemanticType::TypePack ||
        pointee.kind == SemanticType::Array) {
      report(type.pointers.front().star,
             pointee.kind == SemanticType::Array
                 ? "Pointer-to-array types are not supported in the "
                   "initial raw-pointer model."
                 : "A raw pointer requires a concrete object type or void "
                   "pointee.",
             "GTI-S2056");
    }
  }
  if (compilerTypeClasses.contains(CompilerTypeKind::SyntaxTokens)) {
    const SemanticType syntaxType = baseTypeOf(type, currentNamespace);
    const bool capability = syntaxType.kind == SemanticType::Class &&
                            syntaxType.classId &&
                            classInfo(syntaxType.classId).compilerType >=
                                CompilerTypeKind::SyntaxTokens;
    // A reference to a capability is a compile-time place like a reference
    // to a record that holds one, so generic code such as std::optional's
    // accessors can lend it. Pointers and arrays of capabilities have no
    // compile-time representation.
    if ((capability || semanticModel.containsProceduralSyntax(syntaxType)) &&
        (!allowProceduralSyntaxType ||
         (capability &&
          (!type.pointers.empty() || !type.arrayExtents.empty())))) {
      report(
          type.name.last(),
          capability
              ? "Syntax capabilities are compile-time-only; use them in "
                "procedural macros or constexpr helpers, without pointers or "
                "arrays."
              : "Records containing syntax are compile-time-only; use them in "
                "procedural macros or constexpr helpers.",
          "GTI-S2124");
      return;
    }
  }
  if (type.pointers.empty()) {
    const SemanticType direct = baseTypeOf(type, currentNamespace);
    if (direct.kind == SemanticType::Class && direct.classId != 0 &&
        direct.classId <= classes.size() &&
        classInfo(direct.classId).cOpaqueHandle) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2065", DiagnosticPhase::Semantics, type.name.last(),
          "Opaque C handle type '" + typeSpelling(direct) +
              "' is incomplete and may be used only behind raw "
              "pointers.");
      const ClassInfo &owner = classInfo(direct.classId);
      if (owner.cOpaqueAttribute) {
        diagnostic.related.push_back(
            {tokenSpan(*owner.cOpaqueAttribute),
             "The pointer-only native handle is declared here."});
      }
      diagnostic.hints.emplace_back(
          "Use '" + typeSpelling(direct) +
          "*' at the native boundary and put ownership in an ordinary GTI "
          "wrapper.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
  for (const ArrayExtentExprPtr &extent : type.arrayExtents) {
    validateArrayExtent(extent);
  }
  if (!allowPackTypeReference && isActiveTypePack(type)) {
    report(type.name.last(),
           "A generic type pack can only appear in its matching final "
           "parameter-pack declaration or as an explicit final type-list "
           "expansion in a signature or class type pack.",
           "GTI-S2023");
  }
  if (compilerCapability == CompilerCapabilityTypeKind::UniqueOwner) {
    if (type.arguments.size() != 1) {
      report(type.name.last(),
             "gti_internal::unique_owner<T> requires exactly one pointee "
             "type.",
             "GTI-S2018");
    } else {
      if (type.arguments[0].genericArgumentSyntax ==
          GenericArgumentSyntax::Value) {
        report(type.arguments[0].name.last(),
               "gti_internal::unique_owner requires a type argument.",
               "GTI-S2026");
        return;
      }
      validateType(type.arguments[0]);
      const SemanticType pointee = typeOf(type.arguments[0]);
      if (pointee == SemanticType::Void ||
          pointee.kind == SemanticType::Reference ||
          pointee.kind == SemanticType::Array) {
        report(type.arguments[0].name.last(),
               "Compiler-private unique ownership requires a concrete "
               "non-reference object type.",
               "GTI-S2018");
      }
    }
    if (!type.arrayExtents.empty()) {
      report(type.name.last(),
             "Fixed arrays of compiler-private unique owners are not "
             "supported.",
             "GTI-S2018");
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::SharedOwner) {
    if (type.arguments.size() != 1 ||
        type.arguments.front().genericArgumentSyntax ==
            GenericArgumentSyntax::Value) {
      report(type.name.last(),
             "Compiler-private shared ownership requires one object type.",
             "GTI-S2018");
      return;
    }
    validateType(type.arguments.front());
    const SemanticType element = typeOf(type.arguments.front());
    if (element.kind != SemanticType::TypeParameter &&
        ((!isAllocatedScalarType(element) &&
          element.kind != SemanticType::Class) ||
         containsBorrowedState(element))) {
      report(type.arguments.front().name.last(),
             "Shared ownership currently requires a class, struct, or scalar "
             "object type without borrowed state.",
             "GTI-S2018");
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::UninitializedStorage) {
    if (type.arguments.size() != 1 ||
        type.arguments.front().genericArgumentSyntax ==
            GenericArgumentSyntax::Value) {
      report(type.name.last(),
             "Uninitialized storage requires exactly one complete object type.",
             "GTI-S2019");
      return;
    }
    validateType(type.arguments.front());
    const auto payload = typeOf(type.arguments.front());
    if (payload != SemanticType::Unknown &&
        !containsOpenTypeParameter(payload) &&
        !runtimeObjectLayoutType(payload)) {
      report(type.arguments.front().name.last(),
             "Uninitialized storage requires a complete object type.",
             "GTI-S2019");
    }
  }
  if (compilerCapability == CompilerCapabilityTypeKind::PolymorphicStorage) {
    if (type.arguments.size() != 3 ||
        type.arguments.front().genericArgumentSyntax ==
            GenericArgumentSyntax::Value) {
      report(type.name.last(),
             "Compiler-private polymorphic storage requires one interface "
             "type, an inline byte capacity, and an inline alignment.",
             "GTI-S2019");
      return;
    }
    validateType(type.arguments.front());
    const SemanticType interface = typeOf(type.arguments.front());
    const ClassInfo *base =
        interface.kind == SemanticType::Class ? classInfo(interface) : nullptr;
    if (interface != SemanticType::Unknown &&
        interface.kind != SemanticType::TypeParameter &&
        (base == nullptr || !base->polymorphic)) {
      report(type.arguments.front().name.last(),
             "Polymorphic storage requires a polymorphic class or interface, "
             "not '" +
                 typeSpelling(interface) + "'.",
             "GTI-S2019");
    }
    const SemanticType storage = typeOf(type);
    if (storage.valueArguments.size() == 2) {
      const CompileTimeValue &bytes = storage.valueArguments[0];
      const CompileTimeValue &alignment = storage.valueArguments[1];
      if ((bytes.kind == CompileTimeValue::UInt64 &&
           (bytes.value == 0 || bytes.value > 4096)) ||
          (alignment.kind == CompileTimeValue::UInt64 &&
           (alignment.value == 0 || alignment.value > 4096 ||
            (alignment.value & (alignment.value - 1)) != 0))) {
        report(type.name.last(),
               "Polymorphic storage requires an inline capacity from 1 to "
               "4096 bytes and a power-of-two alignment no greater than "
               "4096.",
               "GTI-S2019");
      }
    }
    if (!type.arrayExtents.empty()) {
      report(type.name.last(),
             "Fixed arrays of compiler-private storage are not supported.",
             "GTI-S2019");
    }
    // Ordinary nominal argument validation below checks the value kinds.
  }
  if (compilerCapability == CompilerCapabilityTypeKind::OptionalStorage) {
    if (type.arguments.size() != 1 ||
        type.arguments.front().genericArgumentSyntax ==
            GenericArgumentSyntax::Value) {
      report(type.name.last(),
             "Compiler-private optional storage requires exactly one payload "
             "type.",
             "GTI-S2019");
      return;
    }
    validateType(type.arguments.front());
    const SemanticType payload = typeOf(type.arguments.front());
    if (payload != SemanticType::Unknown &&
        payload.kind != SemanticType::TypeParameter) {
      const auto traits = typeTraits(payload);
      if (payload == SemanticType::Void ||
          payload.kind == SemanticType::Reference ||
          payload.kind == SemanticType::RawPointer || !traits.movable ||
          traits.containsBorrowedState) {
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2019", DiagnosticPhase::Semantics,
            type.arguments.front().name.last(),
            "Optional storage payload '" + typeSpelling(payload) +
                "' must be a move-constructible value without borrowed state; "
                "void, reference, and raw-pointer payloads are not supported.");
        diagnostic.hints.push_back(
            "Use an owning payload. Optional storage does not retain "
            "dependencies on an external borrowed owner.");
        diagnostics.emplace_back(std::move(diagnostic));
      }
    }
    // Retain ordinary nominal argument/constraint validation below. Symbolic
    // payloads are checked again under concrete generic substitution.
  }
  if (compilerCapability == CompilerCapabilityTypeKind::TextView) {
    if (!type.arguments.empty()) {
      report(type.name.last(),
             "gti_internal::text_view does not take generic arguments.",
             "GTI-S2034");
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::CString) {
    if (!type.arguments.empty()) {
      report(type.name.last(),
             "gti_internal::c_string does not take generic arguments.",
             "GTI-S2054");
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::NativeCScalar) {
    if (!type.arguments.empty()) {
      report(type.name.last(),
             "A native C scalar type does not take generic arguments.",
             "GTI-S2054");
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::ThreadHandle) {
    if (type.arguments.size() > 1) {
      report(type.name.last(),
             "A compiler-private thread handle accepts at most one result "
             "type.",
             "GTI-S2084");
    } else if (type.arguments.size() == 1) {
      validateType(type.arguments.front());
      const SemanticType resultType = typeOf(type.arguments.front());
      if (resultType == SemanticType::Void ||
          resultType.kind == SemanticType::Reference ||
          resultType.kind == SemanticType::RawPointer) {
        report(type.arguments.front().name.last(),
               "A managed-thread result must be an owned non-void value "
               "type.",
               "GTI-S2084");
      }
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::AtomicStorage) {
    if (type.arguments.size() != 1) {
      report(type.name.last(),
             "gti_internal::atomic_storage<T> requires exactly one scalar "
             "value type.",
             "GTI-S2086");
    } else {
      if (type.arguments.front().genericArgumentSyntax ==
          GenericArgumentSyntax::Value) {
        report(type.arguments.front().name.last(),
               "gti_internal::atomic_storage requires a type argument.",
               "GTI-S2086");
        return;
      }
      validateType(type.arguments.front());
      const SemanticType valueType = typeOf(type.arguments.front());
      if (!satisfiesConstraint(
              valueType, constraintBit(GenericConstraintKind::AtomicScalar))) {
        report(type.arguments.front().name.last(),
               "Compiler-private atomic storage supports bool and the "
               "fixed-width signed and unsigned integer types only.",
               "GTI-S2086");
      }
    }
    if (!type.arrayExtents.empty()) {
      report(type.name.last(),
             "Fixed arrays of compiler-private atomic storage are not "
             "supported.",
             "GTI-S2086");
    }
    return;
  }
  if (compilerCapability == CompilerCapabilityTypeKind::MutexStorage ||
      compilerCapability == CompilerCapabilityTypeKind::MutexLockToken) {
    const bool storage =
        compilerCapability == CompilerCapabilityTypeKind::MutexStorage;
    const std::string_view name = storage ? "gti_internal::mutex_storage"
                                          : "gti_internal::mutex_lock_token";
    if (type.arguments.size() != 1) {
      report(type.name.last(),
             std::string(name) + "<T> requires exactly one movable value "
                                 "type.",
             "GTI-S2088");
    } else {
      if (type.arguments.front().genericArgumentSyntax ==
          GenericArgumentSyntax::Value) {
        report(type.arguments.front().name.last(),
               std::string(name) + " requires a type argument.", "GTI-S2088");
        return;
      }
      validateType(type.arguments.front());
      const SemanticType valueType = typeOf(type.arguments.front());
      if (!satisfiesConstraint(valueType,
                               constraintBit(GenericConstraintKind::Movable)) ||
          valueType == SemanticType::Void ||
          valueType.kind == SemanticType::Reference ||
          valueType.kind == SemanticType::RawPointer) {
        report(type.arguments.front().name.last(),
               "Compiler-private mutex state requires an owned movable "
               "value type.",
               "GTI-S2088");
      }
    }
    if (!type.arrayExtents.empty()) {
      report(type.name.last(),
             "Fixed arrays of compiler-private mutex state are not "
             "supported.",
             "GTI-S2088");
    }
    return;
  }
  if (!type.arrayExtents.empty() && type.pointers.empty() &&
      baseTypeOf(type, currentNamespace) == SemanticType::Void) {
    // A pointer declarator makes the element `void*`, a sized pointer
    // scalar; only a bare `void` element has no object representation.
    report(type.name.last(), "Fixed array elements cannot have type void.",
           "GTI-S2015");
  }
  if (type.name.last().kind != TokenKind::IDENTIFIER) {
    return;
  }
  if (const auto parameter = resolveTypeParameter(type.name)) {
    if (parameter->isAssociatedTypeProjection()) {
      validateAssociatedTypeArguments(type, parameter->projectionConcept,
                                      parameter->projectionMember);
      return;
    }
    if (!type.arguments.empty()) {
      report(type.name.last(),
             "Generic type parameters cannot take generic arguments.");
    }
    return;
  }
  if (type.name.segments.size() == 1 &&
      blockAssociatedType(type.name.last().lexeme, currentNamespace)) {
    const auto *block = enclosingConformance(currentNamespace);
    const auto &names = concepts[block->conceptId - 1].associatedTypes;
    const auto member =
        std::find(names.begin(), names.end(), type.name.last().lexeme);
    validateAssociatedTypeArguments(
        type, block->conceptId,
        static_cast<std::uint32_t>(member - names.begin()));
    return;
  }

  NamePath qualifier(std::vector<Token>{});
  for (std::size_t index = 0; index + 1 < type.name.segments.size(); ++index) {
    qualifier.segments.push_back(type.name.segments[index]);
    if (index == 0 && resolveTypeParameter(qualifier))
      break;
    if (reportAmbiguousName(type.name.segments[index], pathSpelling(qualifier)))
      return;
  }
  if (reportAmbiguousName(type.name.last(), pathSpelling(type.name)))
    return;
  if (const std::optional<ResolvedTypeAlias> alias =
          resolveTypeAliasPath(type, currentNamespace)) {
    (void)validateTypeAliasAccess(*alias, type.name.last());
    validateConcreteEnumPayloads(typeOf(type), type.name.last());
    if (!type.arguments.empty()) {
      report(type.name.last(),
             "Type alias '" + pathSpelling(type.name) +
                 "' does not take generic arguments.",
             "GTI-S2030");
      for (const TypeRef &argument : type.arguments) {
        if (argument.genericArgumentSyntax != GenericArgumentSyntax::Value) {
          validateType(argument);
        }
      }
    }
    return;
  }

  if (const auto id = resolveEnumPath(type.name, currentNamespace)) {
    if (*id == 0 || *id > enums.size())
      return;
    if (type.arguments.size() < enums[*id - 1].genericParameters.size())
      resolveEnumGenericDefaults(*id);
    const auto &owner = enums[*id - 1];
    const auto resolved = resolveNominalArguments(
        owner.genericParameters, owner.name, type.arguments, type.name.last(),
        owner.genericParameters.empty() ? "GTI-S2036" : "GTI-S2067");
    if (!resolved.valid)
      return;
    const auto concrete =
        SemanticType::enumType(*id, resolved.types, resolved.values);
    validateConcreteEnumPayloads(concrete, type.name.last());
    return;
  }

  const std::optional<ClassId> classId =
      resolveClassPath(type.name, currentNamespace);
  if (!classId) {
    if (reportAmbiguousName(type.name.last(), pathSpelling(type.name)))
      return;
    if (type.name.segments.size() == 1 && type.name.last().lexeme == "string") {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2033", DiagnosticPhase::Semantics, type.name.last(),
          "'string' is not a built-in GTI type; choose 'std::string' for "
          "owning text or 'std::string_view' for a non-owning view.");
      diagnostic.hints.push_back(
          "Use 'import std.string;' before naming 'std::string'.");
      diagnostic.hints.push_back(
          "'std::string_view' is available from the standard prelude.");
      diagnostics.emplace_back(std::move(diagnostic));
      return;
    }
    if (const std::optional<TypeAliasId> globalAlias =
            resolveTypeAliasPathGlobally(type.name, currentNamespace)) {
      const RegisteredTypeAlias &declaration = typeAliases[*globalAlias - 1];
      if (declaration.compilerPrivate &&
          !isCompilerTrustedRequester(type.name.last())) {
        reportCompilerPrivateAccess(type.name.last(), pathSpelling(type.name));
        return;
      }
      if (reportInvisibleDeclaration(type.name.last(), pathSpelling(type.name),
                                     declaration.declaration->name(),
                                     declaration.sourceUnit)) {
        return;
      }
    }
    const std::optional<ClassId> globalClass =
        resolveClassPathGlobally(type.name, currentNamespace);
    if (globalClass) {
      const ClassInfo &declaration = classInfo(*globalClass);
      if (reportInvisibleDeclaration(type.name.last(), pathSpelling(type.name),
                                     declaration.name,
                                     declaration.sourceUnit)) {
        return;
      }
    }
    const std::optional<EnumId> globalEnum =
        resolveEnumPathGlobally(type.name, currentNamespace);
    if (globalEnum && *globalEnum != 0 && *globalEnum <= enums.size()) {
      const EnumInfo &declaration = enums[*globalEnum - 1];
      if (reportInvisibleDeclaration(type.name.last(), pathSpelling(type.name),
                                     declaration.name,
                                     declaration.sourceUnit)) {
        return;
      }
    }
    const std::string spelling = pathSpelling(type.name);
    report(type.name.last(), "Unknown type '" + spelling + "'.");
    diagnostics.back().missingIncludeName = type.name.last().lexeme;
    return;
  }
  if (type.arguments.size() < classInfo(*classId).genericParameters.size())
    resolveClassGenericDefaults(*classId);
  const ClassInfo &declaration = classInfo(*classId);
  if (callableProjection(declaration.compilerType) !=
          ComputedTypeProjectionKind::None &&
      type.arguments.size() == 1) {
    if (callableSubjectUnsupported(typeOf(type.arguments.front()))) {
      report(type.name.last(),
             "Callable reflection requires a function signature, "
             "a selected function item, a native function pointer, or a lambda "
             "type; it does not select an overloaded operator().",
             "GTI-S2023");
      return;
    }
  }
  if (!validateClassPathAliases(type.name, type.name.last()))
    return;
  if (!validateNestedClassAccess(*classId, type.name.last()))
    return;
  if (!declaration.declaration->genericArgumentPatterns().empty() ||
      !declaration.definitionFamilyMembers.empty() ||
      declaration.definitionFamilyPrimary != 0 ||
      (!declaration.genericParameters.empty() &&
       declaration.genericParameters.back().pack)) {
    (void)resolveClassArguments(*classId, type.arguments, type.name.last(),
                                "GTI-S2023");
    return;
  }
  const std::size_t expectedArguments = declaration.genericParameters.size();
  const std::size_t requiredArguments = static_cast<std::size_t>(
      std::count_if(declaration.genericParameters.begin(),
                    declaration.genericParameters.end(),
                    [](const GenericParameterInfo &parameter) {
                      return parameter.value ? !parameter.defaultValue
                                             : !parameter.defaultType;
                    }));
  if (type.arguments.size() < requiredArguments ||
      type.arguments.size() > expectedArguments) {
    const bool typeOnly =
        genericValueParameterCount(declaration.genericParameters) == 0;
    const std::string arity =
        requiredArguments == expectedArguments
            ? std::to_string(expectedArguments)
            : "between " + std::to_string(requiredArguments) + " and " +
                  std::to_string(expectedArguments);
    report(type.name.last(),
           "Type '" + pathSpelling(type.name) + "' requires " + arity +
               (typeOnly ? " generic type argument" : " generic argument") +
               (expectedArguments == 1 ? "." : "s."));
  }
  const std::size_t count =
      std::min(type.arguments.size(), declaration.genericParameters.size());
  for (std::size_t index = 0; index < count; ++index) {
    const GenericParameterInfo &parameter =
        declaration.genericParameters[index];
    const TypeRef &argument = type.arguments[index];
    if (parameter.value) {
      const std::optional<CompileTimeValue> value =
          genericValueArgument(argument);
      if (!value) {
        if (!reportGenericValueArgumentFailure(
                argument,
                "Generic value argument for '" + parameter.name.lexeme + "'")) {
          report(argument.name.last(),
                 "Generic parameter '" + parameter.name.lexeme +
                     "' requires a uint64_t compile-time value.",
                 "GTI-S2026");
        }
      } else if (argument.genericValueExpression) {
        recordArrayExtentUses(*argument.genericValueExpression);
      } else if (argument.name.last().kind == TokenKind::IDENTIFIER) {
        recordGenericParameterUse(argument.name.last(), *value,
                                  OccurrenceRole::Read);
      }
      continue;
    }
    if (argument.genericArgumentSyntax == GenericArgumentSyntax::Value) {
      report(argument.name.last(),
             "Generic parameter '" + parameter.name.lexeme +
                 "' requires a type argument.",
             "GTI-S2026");
      continue;
    }
    const bool enclosingAllowPack = allowPackTypeReference;
    allowPackTypeReference = false;
    validateType(argument);
    allowPackTypeReference = enclosingAllowPack;
    const SemanticType argumentType = typeOf(argument);
    if (argumentType.kind == SemanticType::Reference) {
      validateReferencePlacement(argument, true, "generic type argument", false,
                                 true);
    }
    if (!(resolvingGenericTypeDefault &&
          containsOpenTypeParameter(argumentType))) {
      if (const auto failure =
              firstConstraintFailure({parameter}, {argumentType})) {
        reportConstraintFailure(argument.name.last(), *failure);
      }
    }
  }
  for (std::size_t index = count; index < type.arguments.size(); ++index) {
    const TypeRef &argument = type.arguments[index];
    if (argument.genericArgumentSyntax != GenericArgumentSyntax::Value) {
      validateType(argument);
    }
  }
  if (type.arguments.size() < expectedArguments &&
      diagnostics.size() == diagnosticStart) {
    if (const auto failure = firstNestedTypeConstraintFailure(typeOf(type))) {
      reportConstraintFailure(type.name.last(), *failure);
    }
  }
  if (catalog.sealed)
    validateOrdinaryClassLayout(typeOf(type));
}

auto SemanticVisitor::Impl::compilerCapabilityType(
    const TypeRef &type, const std::vector<std::string> &fromScope) const
    -> CompilerCapabilityTypeKind {
  if (!isCompilerTrustedRequester(type.name.first())) {
    return CompilerCapabilityTypeKind::None;
  }
  const std::optional<ClassId> selected =
      resolveClassPath(type.name, fromScope);
  if (!selected || *selected == 0 || *selected > classes.size()) {
    return CompilerCapabilityTypeKind::None;
  }
  return classInfo(*selected).compilerCapability;
}

auto SemanticVisitor::Impl::compilerCapabilityType(const TypeRef &type) const
    -> CompilerCapabilityTypeKind {
  return compilerCapabilityType(type, currentNamespace);
}

auto SemanticVisitor::Impl::isGtiInternalUniqueOwner(const TypeRef &type) const
    -> bool {
  return compilerCapabilityType(type) ==
         CompilerCapabilityTypeKind::UniqueOwner;
}

auto SemanticVisitor::Impl::isGtiInternalTextView(const TypeRef &type) const
    -> bool {
  return compilerCapabilityType(type) == CompilerCapabilityTypeKind::TextView;
}

auto SemanticVisitor::Impl::containsReference(const TypeRef &type) const
    -> bool {
  const auto contains = [&](const auto &self,
                            const SemanticType &resolved) -> bool {
    if (resolved.kind == SemanticType::Reference) {
      return true;
    }
    if (resolved.kind == SemanticType::Class ||
        resolved.kind == SemanticType::Enum ||
        resolved.kind == SemanticType::FunctionSignature) {
      // Nominal arguments and signature components are metadata. Actual
      // nominal fields are checked under their concrete substitution.
      return false;
    }
    return std::any_of(
        resolved.arguments.begin(), resolved.arguments.end(),
        [&](const SemanticType &argument) { return self(self, argument); });
  };
  return contains(contains, typeOf(type));
}

auto SemanticVisitor::Impl::containsRawPointer(const TypeRef &type) -> bool {
  if (!type.pointers.empty()) {
    return true;
  }
  return std::any_of(
      type.arguments.begin(), type.arguments.end(),
      [](const TypeRef &argument) { return containsRawPointer(argument); });
}

auto SemanticVisitor::Impl::isActiveTypePack(const TypeRef &type) const
    -> bool {
  return activeTypePackIdentity(type).has_value();
}

auto SemanticVisitor::Impl::activeTypePackIdentity(const TypeRef &type) const
    -> std::optional<GenericParameterId> {
  const std::optional<SemanticType> parameter = resolveTypeParameter(type.name);
  if (!parameter || (parameter->kind != SemanticType::TypeParameter &&
                     parameter->kind != SemanticType::TypePack)) {
    return std::nullopt;
  }
  if (const auto *context = macroContext(type.name.last());
      context && context->definition)
    return parameter->kind == SemanticType::TypePack
               ? std::optional(parameter->genericParameterId)
               : std::nullopt;
  // The nearest lexical declaration owns whether a name is a pack; its
  // substituted value may retain another declaration's canonical pack ID.
  // Keep those identities separate, and do not see through a non-pack shadow.
  const std::string &name = type.name.last().lexeme;
  for (std::size_t index = typeParameterScopes.size(); index != 0; --index) {
    if (typeParameterScopes[index - 1].contains(name)) {
      const auto found = typePackScopes[index - 1].find(name);
      return found == typePackScopes[index - 1].end()
                 ? std::nullopt
                 : std::optional<GenericParameterId>(found->second);
    }
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::validateReferencePlacement(
    const TypeRef &type, bool allowTopLevel, std::string_view context,
    bool allowRvalueReference, bool typeMetadata,
    bool contractedReferenceResult) -> void {
  const SemanticType resolved = typeOf(type);
  if (resolved.kind == SemanticType::FunctionSignature) {
    report(type.name.last(),
           "A function signature cannot be used as a " + std::string(context) +
               "; use it as an alias target or a generic type argument.",
           "GTI-S2093");
    return;
  }
  if (resolved.kind == SemanticType::Reference && !type.reference &&
      !typeMetadata && !contractedReferenceResult) {
    report(type.name.last(),
           "A reference type substituted into a " + std::string(context) +
               " requires an explicit reference declarator; keep the generic "
               "argument as the referent type and write '&' at the binding.",
           "GTI-S2017");
  }
  if (type.reference) {
    if (type.reference->kind == TokenKind::AND && !allowRvalueReference) {
      report(*type.reference,
             "'&&' is currently confined to a class or struct's exact "
             "move constructor policy.",
             "GTI-S2020");
    }
    if (!allowTopLevel) {
      report(*type.reference,
             "References cannot be used as a " + std::string(context) + " yet.",
             "GTI-S2017");
    }
  }
  // Fixed arrays retain their complete element type and extents when borrowed.
  // Explicit, inferred and generic references share the same place/loan rules;
  // generic range parameters do not need a separate admission exception.
  validateReferenceReferent(resolved, type.reference ? *type.reference
                                                     : type.name.last());
  const auto nominalKind = baseTypeOf(type, currentNamespace).kind;
  // A checked projected reference result is the resolved referent, not a
  // container for the syntactic projection operands. A callable operand may
  // itself mention reference parameters/results without storing any of them.
  // The ordinary referent validation above and exact result-region proof
  // still apply; uncontracted bindings and parameters retain their rules.
  const bool projectedReferenceResult =
      contractedReferenceResult && resolved.kind == SemanticType::Reference &&
      !type.reference;
  if (!projectedReferenceResult && nominalKind != SemanticType::Class &&
      nominalKind != SemanticType::Enum) {
    for (std::size_t index = 0; index < type.arguments.size(); ++index) {
      const TypeRef &argument = type.arguments[index];
      if (containsReference(argument)) {
        report(argument.reference ? *argument.reference : argument.name.last(),
               "References cannot be nested inside another type yet.",
               "GTI-S2017");
      }
    }
  }
}

auto SemanticVisitor::Impl::validateReferenceReferent(const SemanticType &type,
                                                      const Token &site)
    -> void {
  if (type.kind != SemanticType::Reference || type.arguments.size() != 1) {
    return;
  }
  const SemanticType &referencedType = type.arguments.front();
  if (referencedType == SemanticType::Void) {
    report(site, "References cannot refer to void.", "GTI-S2017");
  }
  if (referencedType.kind == SemanticType::Reference) {
    report(site, "References cannot refer to another reference.", "GTI-S2017");
  }
  if (isDirectOwnerType(referencedType)) {
    report(site,
           "References to compiler-private unique owners are not "
           "supported; borrow the owned value instead.",
           "GTI-S2018");
  }
}

auto SemanticVisitor::Impl::isPublicBaseConversion(
    const SemanticType &derived, const SemanticType &base,
    std::unordered_set<ClassId> &visited) const -> bool {
  if (derived.kind != SemanticType::Class || base.kind != SemanticType::Class ||
      derived.classId == 0 || base.classId == 0 ||
      !visited.insert(derived.classId).second) {
    return false;
  }
  const ClassInfo *owner = classInfo(derived);
  if (owner == nullptr) {
    return false;
  }
  const GenericSubstitution substitution = classSubstitution(derived);
  for (const ClassBaseTypeInfo &declaredBase : owner->bases) {
    const SemanticType actualBase =
        substituteType(declaredBase.type, substitution);
    if (actualBase == base ||
        isPublicBaseConversion(actualBase, base, visited)) {
      return true;
    }
  }
  return false;
}

auto SemanticVisitor::Impl::isPublicBaseConversion(
    const SemanticType &derived, const SemanticType &base) const -> bool {
  std::unordered_set<ClassId> visited;
  return isPublicBaseConversion(derived, base, visited);
}

auto SemanticVisitor::Impl::validateReferenceBinding(
    const SemanticType &reference, const SemanticType &initializerType,
    const ExprPtr &initializer) -> void {
  if (!validateForeignStorageBorrow(initializer) ||
      !validateNativePointerSlotBorrow(initializer, reference)) {
    return;
  }
  if (reference.arguments.size() != 1) {
    return;
  }
  const SemanticType &referent = reference.arguments[0];
  if (initializerType != SemanticType::Unknown && initializerType != referent &&
      !isPublicBaseConversion(initializerType, referent)) {
    report(expressionToken(initializer),
           "Reference requires an exact '" + typeSpelling(referent) +
               "' initializer, but received '" + typeSpelling(initializerType) +
               "'.",
           "GTI-S2017");
    return;
  }
  const ExpressionInfo *info =
      initializer ? semanticModel.findExpression(*initializer) : nullptr;
  if (info == nullptr || info->category != ValueCategory::Place) {
    report(expressionToken(initializer),
           "Reference initializer must be an addressable value, not a "
           "temporary.",
           "GTI-S2017");
    return;
  }
  // A temporary may borrow storage that outlives it. A field that it stores
  // by value ends with it all the same.
  const auto temporaryField = [&] {
    const Expr *object = initializer.get();
    bool field = false;
    for (;;) {
      if (const auto *grouping = exprAs<Grouping>(object)) {
        object = grouping->expression().get();
        continue;
      }
      const auto *member = exprAs<Get>(object);
      if (member == nullptr)
        break;
      const MemberInfo *resolved =
          findMember(memberAccessObjectType(*member), member->name());
      if (member->access().kind == TokenKind::ARROW || resolved == nullptr ||
          resolved->symbol.type.kind == SemanticType::Reference)
        return false;
      field = true;
      object = member->object().get();
    }
    const ExpressionInfo *base =
        object ? semanticModel.findExpression(*object) : nullptr;
    return field && base != nullptr && base->category == ValueCategory::Value &&
           base->type.kind == SemanticType::Class;
  };
  if (!expressionNeverReturns(initializer.get()) &&
      (!hasStableBorrowStorage(initializer) || temporaryField())) {
    report(expressionToken(initializer),
           "Reference initializer is derived from temporary storage that "
           "does not outlive the binding.",
           "GTI-S2017");
    return;
  }
  if (reference.referenceAccess == AccessMode::Mutable &&
      info->access != AccessMode::Mutable) {
    // A read-only place reached through a local borrow (a reference binding,
    // or a field or element of a borrowed-state local) cannot become a
    // mutable reborrow. A reference to the carrier object itself is a shell
    // reference, not a reborrow of its dependency. Binding facts only.
    const SemanticPlace place = semanticPlace(initializer);
    const Symbol *root =
        place.receiver || place.root == nullptr ||
                place.root->bindingKind != SemanticBindingKind::LocalVariable
            ? nullptr
            : place.root;
    const bool throughReference =
        root != nullptr && root->type.kind == SemanticType::Reference;
    const bool throughCarrier =
        root != nullptr && !throughReference &&
        containsBorrowedState(root->type) &&
        !(place.projections.empty() && (containsBorrowedState(referent) ||
                                        receiverStorageBorrow(initializer)));
    if (throughReference || throughCarrier) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2017", DiagnosticPhase::Semantics, expressionToken(initializer),
          "A read-only loan cannot be upgraded to a mutable reborrow.");
      if (root->variableDeclaration != nullptr &&
          root->variableDeclaration->initializer()) {
        diagnostic.related.push_back(
            {tokenSpan(
                 expressionToken(root->variableDeclaration->initializer())),
             "The read-only parent loan originates here."});
      }
      diagnostic.hints.emplace_back(
          "Create the mutable borrow from mutable owner storage or from an "
          "active mutable parent loan.");
      diagnostics.emplace_back(std::move(diagnostic));
    } else if (!reportReceiverRestrictedReference(initializer)) {
      report(expressionToken(initializer),
             "A mutable reference requires a mutable initializer.",
             "GTI-S2017");
    }
  }
}

auto SemanticVisitor::Impl::validateStoredBorrowInitialization(
    const SemanticType &type, const ExprPtr &initializer) -> void {
  const auto *initializerInfo =
      initializer ? semanticModel.findExpression(*initializer) : nullptr;
  const bool textDependentValue =
      (type.kind == SemanticType::Class || type.kind == SemanticType::Enum) &&
      initializerInfo != nullptr &&
      (isTextDependentValue(*initializerInfo) ||
       contextualTextValue(*initializer, type));
  // Local inline arrays retain the dependencies of their actual elements in
  // MIR. An array index is not a stored-field path, so the scalar/record path
  // inventory alone cannot decide whether this aggregate is representable.
  // Keep this admission confined to executable local arrays of shared
  // reference-bearing values; initializer/escape contracts remain separate.
  const auto localSharedArray = [&] {
    if (type.kind != SemanticType::Array || !currentFunctionDeclaration ||
        functionDepth == 0 || analyzingFieldInitializer ||
        analyzingDefaultArgument)
      return false;
    const SemanticType *element = &type;
    while (element->kind == SemanticType::Array &&
           element->arguments.size() == 1)
      element = &element->arguments.front();
    const auto paths = storedReferencePaths(*element);
    return !paths.empty() &&
           std::all_of(paths.begin(), paths.end(), [](const auto &path) {
             return path.reference.kind == SemanticType::Reference &&
                    path.reference.referenceAccess == AccessMode::ReadOnly;
           });
  }();
  if (localSharedArray)
    return; // Independent MIR aggregate flow must preserve every actual owner.
  if (!isDirectStoredReferenceType(type) &&
      type.kind != SemanticType::StringView &&
      type.kind != SemanticType::CString && !textDependentValue) {
    report(expressionToken(initializer),
           "Borrowed state cannot be nested inside another stored value in "
           "the current lifetime model.",
           "GTI-S2045");
    return;
  }
  if (textDependentValue) {
    // A dependent text value is a by-value descriptor: its own storage needs
    // no stability, but each owner it designates must be a checked place.
    const auto dependencies = storedBorrowDependencies(initializer);
    if (dependencies.empty() ||
        std::any_of(dependencies.begin(), dependencies.end(),
                    [](const SemanticLoanDependency &dependency) {
                      return dependency.place.root == 0 &&
                             !dependency.place.receiver;
                    }))
      report(expressionToken(initializer),
             "A value holding dynamic text must name its text's owner.",
             "GTI-S2045");
    return;
  }
  // A static carrier result (RFC 0004) names no owner: the callee's MIR
  // proves each stored reference reaches only immutable static storage.
  if (const auto *call = exprAs<Call>(initializer.get()))
    if (const ResolvedCallInfo *resolved = semanticModel.findCall(*call);
        resolved != nullptr &&
        resolved->borrowOrigin == BorrowOriginKind::Global &&
        !resolved->borrowPlace)
      return;
  // A complete producer fact can prove that this value has no external
  // owners even when other alternatives of its type store several borrows.
  // Absence of evidence is not an empty set: check the concrete alternative
  // inventory and every applicable reference path before accepting it.
  if (const auto complete = completeBorrowDependencySet(initializer);
      complete && complete->dependencies.empty() &&
      !complete->possibleAlternatives.empty()) {
    const auto inventory = storedReferenceInventory(type);
    const auto alternatives = storedBorrowAlternativeInventory(type);
    bool ownerless = inventory && alternatives;
    if (ownerless)
      for (const auto &alternative : complete->possibleAlternatives) {
        if (std::find(alternatives->begin(), alternatives->end(),
                      alternative) == alternatives->end()) {
          ownerless = false;
          break;
        }
        for (const auto &path : *inventory) {
          const auto conditions = storedConditionSymbols(type, path.conditions);
          if (!conditions ||
              std::all_of(conditions->begin(), conditions->end(),
                          [&](const auto &condition) {
                            return std::find(alternative.conditions.begin(),
                                             alternative.conditions.end(),
                                             condition) !=
                                   alternative.conditions.end();
                          })) {
            ownerless = false;
            break;
          }
        }
        if (!ownerless)
          break;
      }
    if (ownerless)
      return;
  }
  if (storedReferencePaths(type).size() > 1) {
    const auto dependencies = storedBorrowDependencies(initializer);
    if (dependencies.empty()) {
      report(expressionToken(initializer),
             "A composed borrowed value requires a checked owner for every "
             "stored dependency.",
             "GTI-S2045");
      return;
    }
    // A known entry carrier protects caller storage without treating its own
    // by-value shell as an owner; therefore protectsStorage is not itself a
    // validity test. Every dependency must still have a stable named root.
    if (std::any_of(dependencies.begin(), dependencies.end(),
                    [](const SemanticLoanDependency &dependency) {
                      return dependency.place.root == 0 &&
                             !dependency.place.receiver;
                    })) {
      report(expressionToken(initializer),
             "A composed borrowed value cannot retain temporary owner "
             "storage.",
             "GTI-S2045");
      return;
    }
  }
  // Under MIR authority MIR proves the binding's loans outlive their uses,
  // except for a result borrowing the own storage of a temporary receiver
  // that holds no borrow: MIR does not see that temporary's storage end.
  const ExprPtr *temporaryReceiverStorage = [&]() -> const ExprPtr * {
    const Expr *expression = initializer.get();
    while (const auto *group = exprAs<Grouping>(expression))
      expression = group->expression().get();
    const auto *call = exprAs<Call>(expression);
    const auto *member =
        call == nullptr ? nullptr : exprAs<Get>(call->callee().get());
    const ResolvedCallInfo *resolved =
        call == nullptr ? nullptr : semanticModel.findCall(*call);
    const ExpressionInfo *receiver =
        member == nullptr ? nullptr
                          : semanticModel.findExpression(*member->object());
    const bool temporary =
        resolved != nullptr && receiver != nullptr &&
        resolved->borrowOrigin == BorrowOriginKind::Receiver &&
        receiver->category == ValueCategory::Value &&
        receiver->type.kind == SemanticType::Class &&
        !receiver->traits.containsBorrowedState;
    return temporary ? &member->object() : nullptr;
  }();
  if (temporaryReceiverStorage && !hasStableBorrowStorage(initializer)) {
    report(expressionToken(initializer),
           "Stored-reference value is derived from temporary storage that "
           "does not outlive the binding.",
           "GTI-S2045");
    diagnostics.back().related.push_back(
        {tokenSpan(expressionToken(*temporaryReceiverStorage)),
         "This temporary owns the borrowed storage and is destroyed at the "
         "end of this full expression."});
    diagnostics.back().hints.emplace_back(
        "Store the owner in a named local, then borrow from that local. Keep "
        "the owner alive until every use of the borrowed value has finished; "
        "naming only the borrowed result does not extend the owner's "
        "lifetime.");
  }
}

auto SemanticVisitor::Impl::validateStoredBorrowReturn(
    const SemanticType &returnType, const SemanticType &valueType,
    const ExprPtr &value) -> void {
  // An earlier expression diagnostic owns an unknown result. In
  // particular, a rejected confined callable result must not cascade into
  // an unrelated owner-origin diagnostic for the enclosing return type.
  if (valueType == SemanticType::Unknown) {
    return;
  }
  const auto inventory = storedReferenceInventory(returnType);
  const bool conditionalResult =
      inventory &&
      std::any_of(inventory->begin(), inventory->end(),
                  [](const auto &path) { return !path.conditions.empty(); });
  if (conditionalResult) {
    if (valueType != returnType)
      return;
    const auto complete = completeBorrowDependencySet(value);
    const auto *function =
        currentLambdaReturn ? nullptr : currentFunctionInfo();
    if (complete && function &&
        normalizedCompleteReturnBorrow(*function, *complete))
      return;
    report(expressionToken(value),
           "A borrowed return requires a complete dependency set preserving "
           "every caller-owned origin, access mode and active alternative.",
           "GTI-S2045");
    return;
  }
  if (!isDirectStoredReferenceType(returnType)) {
    report(expressionToken(value),
           "A return type cannot nest borrowed state in the current "
           "lifetime model.",
           "GTI-S2045");
    return;
  }
  if (valueType != returnType) {
    return;
  }
  validateCurrentReturnBorrowSource(value, "stored-reference value",
                                    "GTI-S2045");
}

auto SemanticVisitor::Impl::validateOwnerDependentTextReturn(
    const SemanticType &valueType, const ExprPtr &value) -> void {
  if (valueType == SemanticType::Unknown) {
    return;
  }
  const ExpressionInfo *info =
      value ? semanticModel.findExpression(*value) : nullptr;
  if (info == nullptr || !info->traits.containsBorrowedState) {
    // Text a capture provided, or a local view that is ever given it, has
    // an owner the compiler cannot name: a lambda's result over it is for
    // local use, and a function cannot return it (L-OWN-02).
    noteLocalTextEscape(value, currentLambdaReturn
                                   ? LocalTextEscapeKind::LambdaReturn
                                   : LocalTextEscapeKind::Return);
    return;
  }
  // Text a capture provided keeps an owner the compiler cannot name however
  // the rest of the value relays, and so does a local view that is ever
  // given such text (`finalizeCapturedText`).
  const auto sources = textValueSources(value.get());
  if (sources.captured && !currentLambdaReturn) {
    reportCapturedTextReturn(*value);
    return;
  }
  if (sources.captured)
    currentLambdaReturn->capturedText = true;
  for (const auto local : sources.locals)
    bodyFlow.localTextEscapes.push_back(
        {.local = local,
         .value = value.get(),
         .kind = currentLambdaReturn ? LocalTextEscapeKind::LambdaReturn
                                     : LocalTextEscapeKind::Return});
  if (sources.captured && currentLambdaReturn)
    return;
  const FunctionInfo *function = currentFunctionInfo();
  const bool cString = info->type.kind == SemanticType::CString;
  const std::string description =
      cString ? "owner-dependent c_string" : "dynamic std::string_view";
  const std::string subject =
      cString ? "An " + description : "A " + description;
  // A formal's or the receiver's stored text field (L-OWN-02) returns under
  // the function's field-sourced result contract, which carries the field's
  // dependency to each caller. Without one, the function requires ownerless
  // text in that field; beside a relay the read then stays a
  // lifetime-independent alternative, as a literal is (PR #170).
  if (function != nullptr)
    if (const auto field = ownerlessTextForwardingField(value)) {
      const BorrowedFieldOrigin sourced{
          .origin = field->receiver ? BorrowOriginKind::Receiver
                                    : BorrowOriginKind::Argument,
          .parameter = field->receiver ? 0 : field->parameter,
          .sourceFields = {field->field}};
      if (function->returnBorrowFields.size() != 1 ||
          function->returnBorrowFields.front() != sourced)
        (void)requireOwnerlessTextField(function->declaration, *field);
      // Within the body the returned read is ownerless either way: callers
      // supply ownerless text there, or the contract relays theirs.
      for (const Expr *read = value.get(); read != nullptr;) {
        if (const ExpressionInfo *readInfo =
                semanticModel.findExpression(*read))
          semanticModel.record(*read, expressionInfo(readInfo->type,
                                                     readInfo->category,
                                                     readInfo->access));
        const auto *group = exprAs<Grouping>(read);
        const auto *move = exprAs<Call>(read);
        read = group != nullptr ? group->expression().get()
               : move != nullptr && move->arguments().size() == 1 &&
                       resolvedIntrinsicKind(*move) == IntrinsicKind::Move
                   ? move->arguments().front().get()
                   : nullptr;
      }
      return;
    }
  if (function == nullptr ||
      function->returnBorrowOrigin == BorrowOriginKind::None) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2045", DiagnosticPhase::Semantics, expressionToken(value),
        subject + " cannot escape without one exact owner dependency.");
    diagnostic.hints.emplace_back(
        cString
            ? "Return an ownerless native C string, or relay a C string tied "
              "to this method's receiver or one exact read-only parameter."
            : "Return a literal-backed view, or relay a view tied to this "
              "method's receiver or one exact read-only parameter.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }
  validateCurrentReturnBorrowSource(value, description, "GTI-S2045");
}

auto SemanticVisitor::Impl::validateReferenceReturn(
    const SemanticType &reference, const SemanticType &valueType,
    const ExprPtr &value, bool regionValid) -> void {
  if (reference.arguments.size() != 1) {
    return;
  }
  const SemanticType &referent = reference.arguments[0];
  if (valueType != SemanticType::Unknown && valueType != referent &&
      !isPublicBaseConversion(valueType, referent)) {
    report(expressionToken(value),
           "Reference return requires an exact '" + typeSpelling(referent) +
               "' value, but received '" + typeSpelling(valueType) + "'.",
           "GTI-S2017");
    return;
  }
  const ExpressionInfo *info =
      value ? semanticModel.findExpression(*value) : nullptr;
  // A symbolic pack forwarded to a callable has no result category until a
  // concrete instance selects the call; that reanalysis checks the return.
  if (valueType == SemanticType::Unknown && value) {
    const Expr *candidate = value.get();
    while (const auto *group = exprAs<Grouping>(candidate))
      candidate = group->expression().get();
    if (const auto *call = exprAs<Call>(candidate);
        call != nullptr && semanticModel.findCall(*call) == nullptr &&
        !call->arguments().empty() &&
        exprAs<PackExpansion>(call->arguments().back().get()) != nullptr &&
        semanticModel.findDeferredCallableCall(*call) != nullptr)
      return;
  }
  // Likewise any call whose trailing argument expands a declaration-wide
  // pack, such as a lambda invoked with `args...`: it has no arity, so no
  // result category, before the concrete instance reanalysis checks it.
  if (value) {
    const Expr *candidate = value.get();
    while (const auto *group = exprAs<Grouping>(candidate))
      candidate = group->expression().get();
    if (const auto *call = exprAs<Call>(candidate);
        call != nullptr && !call->arguments().empty() &&
        exprAs<PackExpansion>(call->arguments().back().get()) != nullptr)
      if (const SemanticType *pack =
              semanticModel.findType(*call->arguments().back());
          pack != nullptr && pack->kind == SemanticType::TypePack &&
          !pack->concretePack)
        return;
  }
  if (info == nullptr || info->category != ValueCategory::Place) {
    report(expressionToken(value),
           "Reference return requires an addressable value, not a "
           "temporary.",
           "GTI-S2017");
    return;
  }
  if (reference.referenceAccess == AccessMode::Mutable &&
      info->access != AccessMode::Mutable) {
    report(expressionToken(value),
           "Mutable reference return requires a mutable value.", "GTI-S2017");
    return;
  }
  // A typed terminal expression publishes no reference. Keep ordinary type,
  // category and access checks above, but there is no escaping loan to prove.
  if (expressionNeverReturns(value.get()))
    return;
  if (analyzeRawReferenceReturn(value)) {
    return;
  }
  if (!validateForeignStorageBorrow(value) ||
      !validateNativePointerSlotBorrow(value, reference)) {
    return;
  }
  // A rejected declared region already explains why this value cannot supply
  // the result. Do not also demand a different, inferred parameter supplier.
  // Type, addressability and access checks above remain independent.
  if (!regionValid) {
    return;
  }
  // A range element may alias caller-owned storage, but the cursor only
  // lends the element for this iteration. Follow reference bindings and
  // selected call suppliers before their owner is normalized to the range.
  const auto contract = currentReturnBorrowContract();
  if (loopDepth != 0 && contract &&
      contract->origin != BorrowOriginKind::None) {
    std::unordered_set<const Expr *> seen;
    std::function<const VariableDecl *(const Expr *)> rangeElement =
        [&](const Expr *source) -> const VariableDecl * {
      if (!source || !seen.insert(source).second)
        return nullptr;
      if (const auto *alias = semanticModel.findExpressionAlias(*source))
        return rangeElement(alias);
      if (const auto *group = exprAs<Grouping>(source))
        return rangeElement(group->expression().get());
      if (const auto *comma = exprAs<Binary>(source);
          comma && comma->oper().kind == TokenKind::COMMA)
        return rangeElement(comma->right().get());
      if (const auto *conditional = exprAs<ConditionalExpr>(source)) {
        if (const auto *binding =
                rangeElement(conditional->thenExpression().get()))
          return binding;
        return rangeElement(conditional->elseExpression().get());
      }
      if (const auto *variable = exprAs<Variable>(source)) {
        const Symbol *symbol = resolvedBorrowVariable(*variable);
        if (!symbol || symbol->type.kind != SemanticType::Reference ||
            !symbol->variableDeclaration)
          return nullptr;
        const auto *binding = symbol->variableDeclaration;
        return binding->isRangeBinding()
                   ? binding
                   : rangeElement(binding->initializer().get());
      }
      if (const auto *member = exprAs<Get>(source)) {
        const MemberInfo *field =
            findMember(memberAccessObjectType(*member), member->name());
        if (member->access().kind == TokenKind::ARROW ||
            (field && field->symbol.type.kind == SemanticType::Reference))
          return nullptr;
        return rangeElement(member->object().get());
      }
      if (const auto *call = exprAs<Call>(source)) {
        const auto *resolved = borrowingCall(*call);
        if (resolved && resolved->borrowFields.empty()) {
          if (resolved->borrowOrigin == BorrowOriginKind::Receiver)
            if (const auto *receiver = exprAs<Get>(call->callee().get()))
              if (const auto *bounded = rangeElement(receiver->object().get()))
                return bounded;
          for (const auto position : resolved->borrowArguments)
            if (const auto *arg =
                    resolvedCallArgument(*call, resolved, position))
              if (const auto *bounded = rangeElement(arg->get()))
                return bounded;
        } else if (resolved) {
          // A mapped result borrows an external referent stored by the carrier.
          return nullptr;
        }
      }
      if (const auto *supplier = storedBorrowSource(source))
        return rangeElement(supplier->get());
      if (const auto *index = exprAs<Index>(source);
          index && !semanticModel.findOperator(*source))
        return rangeElement(index->object().get());
      return nullptr;
    };
    if (const auto *binding = rangeElement(value.get())) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2017", DiagnosticPhase::Semantics, expressionToken(value),
          "A reference derived from range element '" + binding->name().lexeme +
              "' cannot escape its iteration.");
      diagnostic.related.push_back(
          {tokenSpan(binding->name()),
           "This binding borrows the element for one iteration."});
      diagnostics.emplace_back(std::move(diagnostic));
      return;
    }
  }
  if (isBorrowedCarrierReference(reference)) {
    const std::optional<ReturnBorrowContract> contract =
        currentReturnBorrowContract();
    const SemanticType *originType =
        contract ? contract->originParameterType() : nullptr;
    if (originType != nullptr && isDirectStoredReferenceType(*originType)) {
      // A by-value carrier can expose its exact external referent, never its
      // own shell. Keep the existing field-path proof (and precise S2085
      // diagnostics) authoritative for that distinct return family.
      validateCurrentReturnBorrowSource(value, "reference", "GTI-S2017");
      return;
    }
    // An external dependency does not extend the containing object's storage.
    // A copied local view can be returned by value, but never by reference to
    // its local shell, even if its contents borrow from this or a parameter.
    const SemanticLoanPlace shell = loanPlace(value);
    bool validShell = contract && shell.receiver &&
                      contract->origin == BorrowOriginKind::Receiver;
    if (const Parameter *origin =
            contract ? contract->originParameter() : nullptr) {
      const auto *binding = semanticModel.findBinding(*origin);
      validShell = binding != nullptr && originType != nullptr &&
                   originType->kind == SemanticType::Reference &&
                   !shell.receiver && shell.root == binding->symbol;
    }
    if (!validShell) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2017", DiagnosticPhase::Semantics, expressionToken(value),
          "A reference to a borrowed-state object must return storage owned by "
          "the receiver or the selected reference parameter, not a local or "
          "by-value object.");
      diagnostic.hints.emplace_back(
          "Return the borrowed-state object by value, or return a reference to "
          "an object whose storage outlives this call.");
      diagnostics.emplace_back(std::move(diagnostic));
      return;
    }
  }
  enum class EscapingMutexGuardReceiver { None, Local, Temporary };
  const auto escapingMutexGuardReceiver = [&]() {
    const Expr *candidate = value.get();
    while (const auto *group = exprAs<Grouping>(candidate)) {
      candidate = group->expression().get();
    }
    const auto *call = exprAs<Call>(candidate);
    const auto *member =
        call == nullptr ? nullptr : exprAs<Get>(call->callee().get());
    if (member == nullptr) {
      return EscapingMutexGuardReceiver::None;
    }
    const Expr *receiver = member->object().get();
    while (const auto *group = exprAs<Grouping>(receiver)) {
      receiver = group->expression().get();
    }
    const auto *temporary = exprAs<Call>(receiver);
    const auto *variable = exprAs<Variable>(receiver);
    const ExpressionInfo *receiverInfo =
        semanticModel.findExpression(*member->object());
    const ClassInfo *owner =
        receiverInfo == nullptr ? nullptr : classInfo(receiverInfo->type);
    if (owner == nullptr || !isDefaultLibraryMutexGuardCarrier(*owner)) {
      return EscapingMutexGuardReceiver::None;
    }
    if (temporary != nullptr) {
      return EscapingMutexGuardReceiver::Temporary;
    }
    const Symbol *symbol =
        variable == nullptr ? nullptr : resolve(variable->name());
    return symbol != nullptr &&
                   symbol->bindingKind == SemanticBindingKind::LocalVariable
               ? EscapingMutexGuardReceiver::Local
               : EscapingMutexGuardReceiver::None;
  }();
  if (escapingMutexGuardReceiver != EscapingMutexGuardReceiver::None) {
    const bool temporary =
        escapingMutexGuardReceiver == EscapingMutexGuardReceiver::Temporary;
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2017", DiagnosticPhase::Semantics, expressionToken(value),
        temporary
            ? "A reference protected by a temporary mutex guard cannot "
              "escape the guard's full expression."
            : "A reference protected by a local mutex guard cannot escape "
              "the guard's scope.");
    diagnostic.hints.emplace_back(
        "Bind the guard in a lexical scope and copy or move the protected "
        "value before that scope exits.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }
  validateCurrentReturnBorrowSource(value, "reference", "GTI-S2017");
}

auto SemanticVisitor::Impl::validateCurrentReturnBorrowSource(
    const ExprPtr &value, std::string_view description, std::string code)
    -> void {
  const std::optional<ReturnBorrowContract> contract =
      currentReturnBorrowContract();
  if (!contract || contract->origin == BorrowOriginKind::None) {
    return;
  }
  // Field-path contracts belong to function declarations; a lambda's
  // contract is one parameter.
  const FunctionInfo *function =
      contract->lambda ? nullptr : currentFunctionInfo();
  const ExpressionInfo *valueInfo =
      value == nullptr ? nullptr : semanticModel.findExpression(*value);
  if (valueInfo == nullptr || valueInfo->type == SemanticType::Unknown) {
    return;
  }
  // Unless a requirement names the argument it borrows, a generic callable's
  // reference result has no source until a concrete instance selects the
  // callable; that reanalysis proves the relay.
  {
    const Expr *candidate = value.get();
    while (const auto *group = exprAs<Grouping>(candidate))
      candidate = group->expression().get();
    if (const auto *call = exprAs<Call>(candidate);
        call != nullptr && semanticModel.findCall(*call) == nullptr &&
        semanticModel.findLambdaCall(*call) == nullptr &&
        semanticModel.findOperator(*call) == nullptr) {
      const auto *deferred = semanticModel.findDeferredCallableCall(*call);
      if ((deferred != nullptr && !deferred->borrowArgument) ||
          requestSession.deferredPackCallResults.contains(call))
        return;
    }
  }
  // Every supplier the returned value carries must be one the contract
  // admits, not only the one its primary path names: a reference bound to a
  // call result carries each argument that call borrows, and a result that
  // may be any of them may be any of them at run time.
  if (function != nullptr && function->declaration != nullptr &&
      (contract->origin == BorrowOriginKind::Argument ||
       contract->origin == BorrowOriginKind::Receiver)) {
    const auto &formals = function->bodyDeclaration()->parameters();
    std::vector<SymbolId> formalSymbols(formals.size(), 0);
    for (std::size_t index = 0; index < formals.size(); ++index)
      if (const auto *binding = semanticModel.findBinding(formals[index]))
        formalSymbols[index] = binding->symbol;
    std::vector<std::size_t> admitted = function->returnBorrowParameters;
    if (contract->origin == BorrowOriginKind::Argument)
      admitted.push_back(function->returnBorrowParameter);
    struct Supplier {
      SemanticLoanPlace place;
      const Expr *site = nullptr;
    };
    std::vector<Supplier> suppliers;
    // Whether the value carries more than one supplier; a single path is
    // the ordinary return proof's alone.
    bool several = false;
    std::unordered_set<const Expr *> seen;
    std::function<void(const Expr *)> collect = [&](const Expr *expression) {
      if (expression == nullptr || !seen.insert(expression).second)
        return;
      if (const auto *alias = semanticModel.findExpressionAlias(*expression))
        return collect(alias);
      if (const auto *group = exprAs<Grouping>(expression))
        return collect(group->expression().get());
      if (const auto *comma = exprAs<Binary>(expression);
          comma != nullptr && comma->oper().kind == TokenKind::COMMA)
        return collect(comma->right().get());
      if (const auto *variable = exprAs<Variable>(expression)) {
        const Symbol *symbol = resolve(variable->name());
        if (symbol == nullptr)
          return;
        if (symbol->bindingKind == SemanticBindingKind::Parameter) {
          suppliers.push_back(
              {SemanticLoanPlace{.root = toolingSymbolFor(*symbol)},
               expression});
          return;
        }
        if (symbol->bindingKind == SemanticBindingKind::LocalVariable &&
            symbol->type.kind == SemanticType::Reference &&
            symbol->retainedDependency != nullptr) {
          suppliers.push_back({symbol->retainedDependency->place, expression});
          for (const auto &further :
               symbol->retainedDependency->additionalDependencies) {
            suppliers.push_back({further.place, expression});
            several = true;
          }
        }
        // A reference binding is never rebound: it carries what its
        // initializer borrows, including a call's further suppliers.
        if (symbol->bindingKind == SemanticBindingKind::LocalVariable &&
            symbol->type.kind == SemanticType::Reference &&
            symbol->variableDeclaration != nullptr)
          collect(symbol->variableDeclaration->initializer().get());
        return;
      }
      const auto *call = exprAs<Call>(expression);
      const auto *resolved = call ? borrowingCall(*call) : nullptr;
      if (resolved == nullptr ||
          (resolved->borrowOrigin != BorrowOriginKind::Argument &&
           resolved->borrowOrigin != BorrowOriginKind::Receiver))
        return;
      std::vector<std::size_t> positions = resolved->borrowArguments;
      if (resolved->borrowOrigin == BorrowOriginKind::Argument &&
          positions.empty())
        positions.push_back(resolved->borrowArgument);
      several |= positions.size() > 1 ||
                 resolved->borrowOrigin == BorrowOriginKind::Receiver;
      const std::size_t count = resolvedCallArgumentCount(*call, resolved);
      for (const std::size_t position : positions) {
        if (position >= count || position >= resolved->parameterTypes.size() ||
            resolved->parameterTypes[position].kind != SemanticType::Reference)
          continue;
        const ExprPtr *argument =
            resolvedCallArgument(*call, resolved, position);
        if (argument == nullptr || !*argument)
          continue;
        const Expr *inner = argument->get();
        while (const auto *group = exprAs<Grouping>(inner))
          inner = group->expression().get();
        // An owned local passed by reference is the supplier itself.
        if (const auto *variable = exprAs<Variable>(inner)) {
          const Symbol *symbol = resolve(variable->name());
          if (symbol != nullptr &&
              symbol->bindingKind == SemanticBindingKind::LocalVariable &&
              symbol->type.kind != SemanticType::Reference) {
            suppliers.push_back(
                {SemanticLoanPlace{.root = toolingSymbolFor(*symbol)}, inner});
            continue;
          }
        }
        collect(inner);
      }
    };
    collect(value.get());
    if (!several)
      suppliers.clear();
    for (const auto &supplier : suppliers) {
      if (supplier.place.receiver || supplier.place.root == 0)
        continue;
      const auto formal = std::find(formalSymbols.begin(), formalSymbols.end(),
                                    supplier.place.root);
      std::string escaping;
      if (formal != formalSymbols.end()) {
        const auto index =
            static_cast<std::size_t>(formal - formalSymbols.begin());
        if (std::find(admitted.begin(), admitted.end(), index) !=
            admitted.end())
          continue;
        escaping = "parameter '" + formals[index].name.lexeme +
                   "', which the result's borrow contract does not name";
      } else {
        const SymbolRecord *record =
            semanticModel.database().findSymbol(supplier.place.root);
        if (record == nullptr || record->kind != SymbolKind::LocalVariable ||
            record->type.kind == SemanticType::Reference)
          continue;
        escaping =
            "local '" + record->name + "', whose storage ends with this call";
      }
      Diagnostic diagnostic = makeDiagnostic(
          code, DiagnosticPhase::Semantics, expressionToken(value),
          "Returned " + std::string(description) + " may borrow " + escaping +
              ".");
      if (supplier.site != nullptr && supplier.site != value.get())
        diagnostic.related.push_back(
            {tokenSpan(expressionToken(*supplier.site)),
             "This supplier reaches the returned value."});
      diagnostic.hints.emplace_back(
          "Every argument a returned call result borrows, directly or through "
          "a local reference bound to it, must be one of the result's "
          "suppliers; return a value that borrows only those.");
      diagnostics.emplace_back(std::move(diagnostic));
      return;
    }
  }
  const ExprPtr *physicalOrigin = &value;
  std::unordered_set<const Expr *> visitedOrigins;
  const ExprPtr *argumentShell = nullptr;
  while (physicalOrigin != nullptr && *physicalOrigin &&
         !receiverStorageBorrow(*physicalOrigin)) {
    argumentShell = storedArgumentShell(physicalOrigin->get());
    if (argumentShell)
      break;
    if (!visitedOrigins.insert(physicalOrigin->get()).second) {
      physicalOrigin = nullptr;
      break;
    }
    if (const auto *group = exprAs<Grouping>(physicalOrigin->get())) {
      physicalOrigin = &group->expression();
    } else if (const auto *comma = exprAs<Binary>(physicalOrigin->get());
               comma != nullptr && comma->oper().kind == TokenKind::COMMA) {
      physicalOrigin = &comma->right();
    } else {
      physicalOrigin = storedBorrowSource(*physicalOrigin);
    }
  }
  if (physicalOrigin != nullptr && *physicalOrigin) {
    const bool stable = hasStableBorrowStorage(argumentShell ? *argumentShell
                                                             : *physicalOrigin);
    const ExprPtr *storage =
        argumentShell ? argumentShell : storedBorrowSource(*physicalOrigin);
    const SemanticLoanPlace shell = storage != nullptr
                                        ? loanPlace(*storage)
                                        : SemanticLoanPlace{.receiver = true};
    bool validShell = stable && shell.receiver &&
                      contract->origin == BorrowOriginKind::Receiver;
    if (const Parameter *origin =
            stable ? contract->originParameter() : nullptr) {
      const auto *binding = semanticModel.findBinding(*origin);
      const SemanticType *originType = contract->originParameterType();
      validShell = binding != nullptr && originType != nullptr &&
                   originType->kind == SemanticType::Reference &&
                   !shell.receiver && shell.root == binding->symbol;
    } else if (stable && contract->origin == BorrowOriginKind::Global &&
               contract->place) {
      validShell = !shell.receiver && shell.root == contract->place->root;
    }
    if (!validShell) {
      // A named carrier is stable within this scope, but its long-lived
      // external dependency cannot authorize returning its own local shell.
      // Check physical storage before the ordinary external-owner relay.
      const bool implicitStatic =
          argumentShell && function && !function->explicitReturnBorrowOrigin &&
          contract->origin == BorrowOriginKind::Global && !contract->place &&
          function->returnType.kind != SemanticType::Reference;
      // GTI-S2127 states the RFC 0004 implicit 'static' result, in the same
      // terms as MIR's escape diagnostic for that signature.
      Diagnostic diagnostic = makeDiagnostic(
          implicitStatic ? "GTI-S2127" : std::move(code),
          DiagnosticPhase::Semantics, expressionToken(value),
          implicitStatic
              ? std::string("No input supplies this borrowed result, so it "
                            "is implicitly 'static', but a return borrows "
                            "storage that does not live for 'static'.")
              : "Returned " + std::string(description) +
                    (stable ? " refers to local or by-value storage that "
                              "does not outlive this call."
                            : " refers to temporary storage that is "
                              "destroyed at the end of this full "
                              "expression."));
      if (storage != nullptr && *storage)
        diagnostic.related.push_back(
            {tokenSpan(expressionToken(*storage)),
             "The result borrows this object's storage."});
      diagnostic.hints.emplace_back(
          implicitStatic && stable
              ? "Return an owned value, or borrow storage supplied by the "
                "caller. A lifetime annotation cannot extend local storage "
                "past the return."
              : "Return an owned value, or borrow from storage that "
                "outlives the call. An external dependency does not extend "
                "the containing object's lifetime.");
      diagnostics.emplace_back(std::move(diagnostic));
      return;
    }
  }
  // A selected payload reference can carry an exact external dependency even
  // when the input carrier has several conditional paths. Prove the complete
  // scalar result against the declared parameter inventory before consulting
  // the older single-path carrier relay. This does not authorize the local
  // carrier shell: its storage check above remains independent.
  const auto completeResult = completeBorrowDependencySet(value);
  const bool conditionalSignature =
      function && conditionalReferenceReturn(
                      function->returnType, function->parameterTypes,
                      function->ownerClass ? openClassType(function->ownerClass)
                                           : SemanticType::Unknown);
  if (function != nullptr && (conditionalSignature || completeResult) &&
      valueInfo->category == ValueCategory::Place) {
    auto dependencies = completeResult ? completeResult->dependencies
                                       : storedBorrowDependencies(value);
    if (!dependencies.empty() &&
        std::all_of(dependencies.begin(), dependencies.end(),
                    [&](const auto &dependency) {
                      return dependency.place.valid() &&
                             dependency.designatedFields.empty() &&
                             dependency.conditions.empty() &&
                             (function->returnType.referenceAccess ==
                                  AccessMode::ReadOnly ||
                              dependency.access == AccessMode::Mutable);
                    })) {
      for (auto &dependency : dependencies)
        dependency.access = function->returnType.referenceAccess;
      auto constrained = *function;
      // An ordinary reference signature already selected its one owner.
      // A complete accessor result can prove that relay, but cannot silently
      // replace the enclosing function's inferred contract with another one.
      if (!conditionalSignature)
        constrained.explicitReturnBorrowOrigin = true;
      if (normalizedCompleteReturnBorrow(
              constrained, {.dependencies = std::move(dependencies)}))
        return;
    }
  }
  // A lambda's contract selects one reference parameter with sufficient
  // access: beyond the stable physical-origin check above, its result derives
  // from that parameter. Field paths, dependency lists, receivers and
  // globals belong to function declarations.
  if (function == nullptr) {
    const Parameter *source = contract->originParameter();
    if (source == nullptr || isParameterDerivedBorrow(value, *source)) {
      return;
    }
    Diagnostic diagnostic = makeDiagnostic(
        std::move(code), DiagnosticPhase::Semantics, expressionToken(value),
        "Returned " + std::string(description) +
            " must derive from the lambda's selected parameter '" +
            source->name.lexeme + "'.");
    diagnostic.hints.emplace_back(
        "Return the parameter or a place reached through it; local reference "
        "aliases may relay that parameter, but local objects, copies, captures "
        "and temporaries cannot provide a lambda's borrowed result.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }
  // A by-value borrowed record can acquire its contents through opaque
  // container storage. Syntax-level origin chasing sees the local container,
  // not the external owners carried by the copied value. MIR validates the
  // returned Stored groups against the already established signature contract,
  // including every supplier and the absence of escaping local storage.
  if (valueInfo->type == function->returnType &&
      isDirectStoredReferenceType(function->returnType))
    return;
  if (storedReferencePaths(valueInfo->type).size() > 1) {
    const auto dependencies = storedBorrowDependencies(value);
    const SymbolId parameterSymbol =
        function->declaration != nullptr &&
                function->returnBorrowParameter <
                    function->bodyDeclaration()->parameters().size()
            ? symbolForDeclaration(
                  function->bodyDeclaration()
                      ->parameters()[function->returnBorrowParameter]
                      .name)
            : 0;
    std::vector<SymbolId> parameterSymbols{parameterSymbol};
    if (function->declaration != nullptr) {
      for (const auto parameter : function->returnBorrowParameters) {
        if (parameter < function->bodyDeclaration()->parameters().size()) {
          parameterSymbols.push_back(symbolForDeclaration(
              function->bodyDeclaration()->parameters()[parameter].name));
        }
      }
    }
    const bool validOrigins =
        !dependencies.empty() &&
        std::all_of(dependencies.begin(), dependencies.end(),
                    [&](const SemanticLoanDependency &dependency) {
                      return function->returnBorrowOrigin ==
                                     BorrowOriginKind::Receiver
                                 ? dependency.place.receiver
                                 : function->returnBorrowOrigin ==
                                           BorrowOriginKind::Argument &&
                                       std::find(parameterSymbols.begin(),
                                                 parameterSymbols.end(),
                                                 dependency.place.root) !=
                                           parameterSymbols.end();
                    });
    if (!validOrigins) {
      report(expressionToken(value),
             "Every returned borrowed field must derive from its declared "
             "owner dependency; local or unrelated storage cannot escape.",
             "GTI-S2045");
      return;
    }
    // RFC 0004: a signature contract bounds the result; a return may borrow
    // fewer of its suppliers.
  }
  if (function->returnBorrowOrigin == BorrowOriginKind::Receiver) {
    // A stored class region's parameter lanes supply it beside the receiver.
    if (function->declaration != nullptr)
      for (const auto supplier : function->returnBorrowParameters)
        if (supplier < function->bodyDeclaration()->parameters().size() &&
            isParameterDerivedBorrow(
                value, function->bodyDeclaration()->parameters()[supplier]))
          return;
    if (!isReceiverDerivedBorrow(value)) {
      Diagnostic diagnostic = makeDiagnostic(
          std::move(code), DiagnosticPhase::Semantics, expressionToken(value),
          "Returned " + std::string(description) +
              " must derive from this method's receiver.");
      diagnostic.hints.emplace_back(
          "Return a value borrowed from 'this'; locals, parameters, "
          "temporaries, and global storage cannot provide this result.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
    return;
  }
  // A signature `static` result names no exact place (RFC 0004); MIR proves
  // that each returned loan is rooted in static storage.
  if (function->returnBorrowOrigin == BorrowOriginKind::Global &&
      !function->returnBorrowPlace)
    return;
  if (function->returnBorrowOrigin == BorrowOriginKind::Global) {
    const SemanticPlace source = semanticPlace(value);
    const BorrowOriginPlace actual{
        .root = source.root == nullptr
                    ? 0
                    : (source.rootIdentity == 0 ? toolingSymbolFor(*source.root)
                                                : source.rootIdentity),
        .projections = source.projections};
    if (function->returnBorrowPlace && *function->returnBorrowPlace == actual) {
      return;
    }
    Diagnostic diagnostic = makeDiagnostic(
        std::move(code), DiagnosticPhase::Semantics, expressionToken(value),
        "Returned " + std::string(description) +
            " must derive from this function's exact summarized "
            "global/static storage place.");
    diagnostic.hints.emplace_back(
        "Return the same global or static place on every path; locals, "
        "parameters, temporaries, and unrelated storage cannot escape.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }

  if (function->declaration == nullptr ||
      function->returnBorrowParameter >=
          function->bodyDeclaration()->parameters().size()) {
    return;
  }
  const Parameter &source = function->bodyDeclaration()
                                ->parameters()[function->returnBorrowParameter];
  const bool storedValueSource =
      function->returnBorrowParameter < function->parameterTypes.size() &&
      isDirectStoredReferenceType(
          function->parameterTypes[function->returnBorrowParameter]);
  if (storedValueSource) {
    // Under MIR authority the returned loan's stored ancestry is MIR's to
    // prove: a by-value carrier's stored referent outlives its shell.
    return;
  }
  if (isParameterDerivedBorrow(value, source)) {
    return;
  }
  // An explicit multi-supplier lifetime contract (RFC 0004) permits any of
  // its named suppliers, never an unnamed parameter or other storage.
  for (const auto supplier : function->returnBorrowParameters)
    if (supplier < function->bodyDeclaration()->parameters().size() &&
        isParameterDerivedBorrow(
            value, function->bodyDeclaration()->parameters()[supplier]))
      return;
  const std::string sourceKind =
      function->returnBorrowParameter < function->parameterTypes.size() &&
              function->parameterTypes[function->returnBorrowParameter]
                      .referenceAccess == AccessMode::Mutable
          ? "mutable reference parameter"
          : "read-only parameter";
  Diagnostic diagnostic = makeDiagnostic(
      std::move(code), DiagnosticPhase::Semantics, expressionToken(value),
      "Returned " + std::string(description) + " must derive from " +
          (source.name.lexeme.empty()
               ? "unnamed " + sourceKind + " " +
                     std::to_string(function->returnBorrowParameter + 1)
               : sourceKind + " '" + source.name.lexeme + "'") +
          ".");
  diagnostic.related.push_back({tokenSpan(source.sourceAnchor()),
                                "Required owner dependency source is here."});
  diagnostic.hints.emplace_back(
      "Return the parameter, a checked projection of it, or a borrowed "
      "value constructed from it; local, temporary, global, and unrelated "
      "parameter storage cannot escape.");
  diagnostics.emplace_back(std::move(diagnostic));
}

auto SemanticVisitor::Impl::storedCarrierReturnProvenance(
    const ExprPtr &expression, const Parameter &parameter,
    std::unordered_set<const Expr *> &visiting) const
    -> StoredCarrierReturnProvenance {
  return storedCarrierReturnProvenance(expression.get(), parameter, visiting);
}

auto SemanticVisitor::Impl::storedCarrierReturnProvenance(
    const Expr *expression, const Parameter &parameter,
    std::unordered_set<const Expr *> &visiting) const
    -> StoredCarrierReturnProvenance {
  if (!expression || !visiting.insert(expression).second) {
    return StoredCarrierReturnProvenance::None;
  }
  if (const auto *alias = semanticModel.findExpressionAlias(*expression))
    return storedCarrierReturnProvenance(alias, parameter, visiting);
  if (const auto *variable = exprAs<Variable>(expression)) {
    const Symbol *symbol = resolve(variable->name());
    if (symbol != nullptr && symbol->parameterDeclaration == &parameter) {
      return StoredCarrierReturnProvenance::CarrierValue;
    }
    if (const ExprPtr *source = storedBorrowSource(expression)) {
      return storedCarrierReturnProvenance(*source, parameter, visiting);
    }
    return StoredCarrierReturnProvenance::None;
  }
  if (const auto *grouping = exprAs<Grouping>(expression)) {
    return storedCarrierReturnProvenance(grouping->expression(), parameter,
                                         visiting);
  }
  if (const auto *binary = exprAs<Binary>(expression);
      binary != nullptr && binary->oper().kind == TokenKind::COMMA) {
    return storedCarrierReturnProvenance(binary->right(), parameter, visiting);
  }
  if (const auto *member = exprAs<Get>(expression)) {
    const StoredCarrierReturnProvenance object =
        storedCarrierReturnProvenance(member->object(), parameter, visiting);
    const SemanticType objectType = memberAccessObjectType(*member);
    const ClassInfo *owner = classInfo(objectType);
    const MemberInfo *selected = findMember(objectType, member->name());
    if (object == StoredCarrierReturnProvenance::CarrierValue) {
      const auto path = storedReferencePath(objectType);
      if (owner != nullptr && path && !path->fields.empty() &&
          selected != nullptr &&
          selected->symbol.variableDeclaration ==
              path->fields.front().declaration) {
        return path->fields.size() == 1
                   ? StoredCarrierReturnProvenance::ExternalReferent
                   : StoredCarrierReturnProvenance::CarrierValue;
      }
      return StoredCarrierReturnProvenance::CarrierShellProjection;
    }
    if (object == StoredCarrierReturnProvenance::CarrierShellProjection) {
      return object;
    }
    if (object == StoredCarrierReturnProvenance::ExternalReferent ||
        object == StoredCarrierReturnProvenance::ExternalReferentProjection) {
      return StoredCarrierReturnProvenance::ExternalReferentProjection;
    }
    return StoredCarrierReturnProvenance::None;
  }
  if (const auto *index = exprAs<Index>(expression)) {
    const StoredCarrierReturnProvenance object =
        storedCarrierReturnProvenance(index->object(), parameter, visiting);
    if (object == StoredCarrierReturnProvenance::CarrierValue ||
        object == StoredCarrierReturnProvenance::CarrierShellProjection) {
      return StoredCarrierReturnProvenance::CarrierShellProjection;
    }
    if (object == StoredCarrierReturnProvenance::ExternalReferent ||
        object == StoredCarrierReturnProvenance::ExternalReferentProjection) {
      return StoredCarrierReturnProvenance::ExternalReferentProjection;
    }
    return StoredCarrierReturnProvenance::None;
  }
  if (const auto *unary = exprAs<Unary>(expression);
      unary != nullptr && unary->oper().kind == TokenKind::STAR) {
    const StoredCarrierReturnProvenance operand =
        storedCarrierReturnProvenance(unary->right(), parameter, visiting);
    if (operand == StoredCarrierReturnProvenance::CarrierValue ||
        operand == StoredCarrierReturnProvenance::CarrierShellProjection) {
      return StoredCarrierReturnProvenance::CarrierShellProjection;
    }
    if (operand == StoredCarrierReturnProvenance::ExternalReferent ||
        operand == StoredCarrierReturnProvenance::ExternalReferentProjection) {
      return StoredCarrierReturnProvenance::ExternalReferentProjection;
    }
    return StoredCarrierReturnProvenance::None;
  }
  if (const ResolvedConstructionInfo *construction =
          semanticModel.findConstruction(*expression);
      construction != nullptr &&
      construction->borrowOrigin == BorrowOriginKind::Argument) {
    const ExprPtr *source = constructionArguments(expression, construction)
                                .argument(construction->borrowArgument);
    if (source != nullptr && construction->directInitialization)
      return storedCarrierReturnProvenance(*source, parameter, visiting);
    if (source != nullptr) {
      const auto provenance =
          storedCarrierReturnProvenance(*source, parameter, visiting);
      const auto bindings = storedCarrierConstructorBindings(
          construction->constructedType, construction->declaration,
          construction->parameterTypes);
      // A constructor can preserve a carrier's exact external dependencies
      // under another ordinary field. Its validated field map distinguishes
      // this from borrowing the temporary parameter shell itself.
      if (!bindings.empty() &&
          std::all_of(bindings.begin(), bindings.end(),
                      [&](const auto &binding) {
                        return binding.parameter ==
                                   construction->borrowArgument &&
                               !binding.sourceFields.empty();
                      }) &&
          provenance == StoredCarrierReturnProvenance::CarrierValue)
        return StoredCarrierReturnProvenance::CarrierValue;
      if (provenance == StoredCarrierReturnProvenance::ExternalReferent)
        return StoredCarrierReturnProvenance::CarrierValue;
    }
    return StoredCarrierReturnProvenance::None;
  }
  if (const auto *call = exprAs<Call>(expression)) {
    if (resolvedIntrinsicKind(*call) == IntrinsicKind::Move) {
      return call->arguments().size() == 1
                 ? storedCarrierReturnProvenance(call->arguments().front(),
                                                 parameter, visiting)
                 : StoredCarrierReturnProvenance::None;
    }
    const ResolvedCallInfo *resolved = semanticModel.findCall(*call);
    if (resolved == nullptr ||
        resolved->borrowOrigin != BorrowOriginKind::Argument ||
        resolved->borrowArgument >=
            resolvedCallArgumentCount(*call, resolved)) {
      return StoredCarrierReturnProvenance::None;
    }
    const StoredCarrierReturnProvenance source = storedCarrierReturnProvenance(
        *resolvedCallArgument(*call, resolved, resolved->borrowArgument),
        parameter, visiting);
    if (source == StoredCarrierReturnProvenance::None ||
        source == StoredCarrierReturnProvenance::CarrierShellProjection ||
        source == StoredCarrierReturnProvenance::ExternalReferentProjection) {
      return source;
    }
    const bool formalStoredCarrier =
        resolved->borrowArgument < resolved->parameterTypes.size() &&
        isDirectStoredReferenceType(
            resolved->parameterTypes[resolved->borrowArgument]);
    // An ordinary reference-parameter summary proves only that the result
    // depends on that owner root; it does not prove that the runtime
    // referent is the exact argument instead of a same-typed projection.
    // Only a carrier formal has itself passed the stricter return check.
    if (!formalStoredCarrier ||
        source != StoredCarrierReturnProvenance::CarrierValue) {
      return StoredCarrierReturnProvenance::None;
    }
    if (isDirectStoredReferenceType(resolved->returnType)) {
      return StoredCarrierReturnProvenance::CarrierValue;
    }
    if (resolved->returnType.kind == SemanticType::Reference) {
      return StoredCarrierReturnProvenance::ExternalReferent;
    }
    return StoredCarrierReturnProvenance::None;
  }
  return StoredCarrierReturnProvenance::None;
}

auto SemanticVisitor::Impl::storedFieldReadDependency(
    const Expr *expression) const -> std::optional<SemanticLoanDependency> {
  const auto ungroup = [](const Expr *current) {
    while (const auto *group = exprAs<Grouping>(current))
      current = group->expression().get();
    return current;
  };
  std::vector<const Get *> chain;
  const Expr *current = ungroup(expression);
  while (const auto *get = exprAs<Get>(current)) {
    if (get->access().kind == TokenKind::ARROW || !get->object())
      return std::nullopt;
    chain.push_back(get);
    current = ungroup(get->object().get());
  }
  const auto *variable = exprAs<Variable>(current);
  if (variable == nullptr || chain.empty())
    return std::nullopt;
  const Symbol *symbol = resolve(variable->name());
  if (symbol == nullptr || symbol->retainedDependency == nullptr ||
      symbol->type.kind == SemanticType::Reference ||
      (symbol->bindingKind != SemanticBindingKind::LocalVariable &&
       symbol->bindingKind != SemanticBindingKind::Parameter))
    return std::nullopt;
  BindingDependencyRef loan = symbol->retainedDependency;
  if (loan == nullptr || loan->kind != BindingDependencyKind::StoredValue ||
      loan->referenceSelection || !loan->conditions.empty())
    return std::nullopt;
  std::vector<SymbolId> path;
  SemanticType type = symbol->type;
  for (auto get = chain.rbegin(); get != chain.rend(); ++get) {
    const MemberInfo *member = findMember(type, (*get)->name());
    if (member == nullptr || member->symbol.type == SemanticType::Function)
      return std::nullopt;
    const SymbolId field = symbolForDeclaration(member->symbol.declaration);
    if (field == 0)
      return std::nullopt;
    path.push_back(field);
    type = substituteType(member->symbol.type, classSubstitution(type));
  }
  if (type.kind != SemanticType::Reference)
    return std::nullopt;
  if (loan->designatedFields == path)
    return SemanticLoanDependency{.place = loan->place,
                                  .designatedFields = path,
                                  .access = loan->access,
                                  .protectsStorage = loan->protectsStorage,
                                  .parent = loan->parent};
  for (const auto &dependency : loan->additionalDependencies)
    if (dependency.designatedFields == path && dependency.conditions.empty())
      return dependency;
  return std::nullopt;
}

auto SemanticVisitor::Impl::isParameterDerivedBorrow(
    const ExprPtr &expression, const Parameter &parameter) const -> bool {
  std::unordered_set<const Expr *> visiting;
  return isParameterDerivedBorrow(expression, parameter, visiting);
}

auto SemanticVisitor::Impl::isParameterDerivedBorrow(
    const ExprPtr &expression, const Parameter &parameter,
    std::unordered_set<const Expr *> &visiting) const -> bool {
  return isParameterDerivedBorrow(expression.get(), parameter, visiting);
}

auto SemanticVisitor::Impl::isParameterDerivedBorrow(
    const Expr *expression, const Parameter &parameter,
    std::unordered_set<const Expr *> &visiting) const -> bool {
  if (!expression || !visiting.insert(expression).second) {
    return false;
  }
  if (const auto *alias = semanticModel.findExpressionAlias(*expression))
    return isParameterDerivedBorrow(alias, parameter, visiting);
  if (const auto *variable = exprAs<Variable>(expression)) {
    const Symbol *symbol = resolve(variable->name());
    if (symbol != nullptr && symbol->parameterDeclaration == &parameter) {
      return true;
    }
    // A local scalar carrier can have a complete retained dependency just as
    // a call result can. Do not peel it into an initializer: that would discard
    // reassignment or alternative-origin facts already resolved by loan flow.
    if (const auto complete = completeBorrowDependencySet(expression);
        complete && complete->possibleAlternatives.empty() &&
        !complete->dependencies.empty() &&
        std::all_of(complete->dependencies.begin(),
                    complete->dependencies.end(), [](const auto &dependency) {
                      return dependency.designatedFields.empty() &&
                             dependency.conditions.empty();
                    })) {
      const auto *binding = semanticModel.findBinding(parameter);
      return binding != nullptr && binding->symbol != 0 &&
             complete->possibleAlternatives.empty() &&
             !complete->dependencies.empty() &&
             std::all_of(complete->dependencies.begin(),
                         complete->dependencies.end(),
                         [&](const auto &dependency) {
                           return dependency.designatedFields.empty() &&
                                  dependency.conditions.empty() &&
                                  !dependency.place.receiver &&
                                  dependency.place.root == binding->symbol;
                         });
    }
    if (const ExprPtr *source = storedBorrowSource(expression)) {
      return isParameterDerivedBorrow(*source, parameter, visiting);
    }
    // Some locals name their owner only through the retained loan: a
    // reference pattern has no initializer, and dynamic scalar text has
    // expression-dependent borrowed state rather than a borrowed nominal
    // type. Both retain one exact unconditional origin here. A selected
    // stored field or composite dependency needs its separate full proof.
    const auto *binding = semanticModel.findBinding(parameter);
    const auto *value = semanticModel.findExpression(*expression);
    BindingDependencyRef loan =
        symbol == nullptr || symbol->retainedDependency == nullptr
            ? BindingDependencyRef{}
            : symbol->retainedDependency;
    const bool scalarLoan =
        loan != nullptr && symbol != nullptr &&
        ((symbol->type.kind == SemanticType::Reference &&
          loan->kind == BindingDependencyKind::Reference) ||
         (value != nullptr && value->traits.containsBorrowedState &&
          loan->kind == BindingDependencyKind::StoredValue));
    return binding != nullptr && binding->symbol != 0 && scalarLoan &&
           !loan->referenceSelection && loan->designatedFields.empty() &&
           loan->conditions.empty() && loan->additionalDependencies.empty() &&
           !loan->place.receiver && loan->place.root == binding->symbol;
  }
  if (const auto *grouping = exprAs<Grouping>(expression)) {
    return isParameterDerivedBorrow(grouping->expression(), parameter,
                                    visiting);
  }
  // A forwarded pack element derives from the pack parameter it expands.
  if (const auto *expansion = exprAs<PackExpansion>(expression)) {
    const Symbol *symbol = resolve(expansion->name());
    return symbol != nullptr && symbol->parameterDeclaration == &parameter;
  }
  if (const auto *binary = exprAs<Binary>(expression);
      binary != nullptr && binary->oper().kind == TokenKind::COMMA) {
    return isParameterDerivedBorrow(binary->right(), parameter, visiting);
  }
  if (const auto *index = exprAs<Index>(expression)) {
    return isParameterDerivedBorrow(index->object(), parameter, visiting);
  }
  if (const auto *member = exprAs<Get>(expression)) {
    // One stored reference field of a composed local carrier derives from
    // that field's own dependency.
    if (const auto dependency = storedFieldReadDependency(expression)) {
      const auto *binding = semanticModel.findBinding(parameter);
      if (binding != nullptr && binding->symbol != 0 &&
          !dependency->place.receiver &&
          dependency->place.root == binding->symbol)
        return true;
    }
    return isParameterDerivedBorrow(member->object(), parameter, visiting);
  }
  if (const auto *unary = exprAs<Unary>(expression);
      unary != nullptr && unary->oper().kind == TokenKind::STAR) {
    return isParameterDerivedBorrow(unary->right(), parameter, visiting);
  }
  if (const ExprPtr *source = storedBorrowSource(expression)) {
    return isParameterDerivedBorrow(*source, parameter, visiting);
  }
  // A complete scalar result already names its external referents, such as
  // the reference a carrier relays from that parameter's storage.
  const auto *binding = semanticModel.findBinding(parameter);
  const auto complete = completeBorrowDependencySet(expression);
  return binding != nullptr && binding->symbol != 0 && complete &&
         complete->possibleAlternatives.empty() &&
         !complete->dependencies.empty() &&
         std::all_of(complete->dependencies.begin(),
                     complete->dependencies.end(), [&](const auto &dependency) {
                       return dependency.designatedFields.empty() &&
                              dependency.conditions.empty() &&
                              !dependency.place.receiver &&
                              dependency.place.root == binding->symbol;
                     });
}

auto SemanticVisitor::Impl::isReceiverDerivedBorrow(
    const ExprPtr &expression) const -> bool {
  return isReceiverDerivedBorrow(expression.get());
}

auto SemanticVisitor::Impl::isReceiverDerivedBorrow(
    const Expr *expression) const -> bool {
  std::unordered_set<const Expr *> visiting;
  return isReceiverDerivedBorrow(expression, visiting);
}

auto SemanticVisitor::Impl::isReceiverDerivedBorrow(
    const ExprPtr &expression, std::unordered_set<const Expr *> &visiting) const
    -> bool {
  return isReceiverDerivedBorrow(expression.get(), visiting);
}

auto SemanticVisitor::Impl::isReceiverDerivedBorrow(
    const Expr *expression, std::unordered_set<const Expr *> &visiting) const
    -> bool {
  if (!expression || !visiting.insert(expression).second) {
    return false;
  }
  if (const auto *alias = semanticModel.findExpressionAlias(*expression))
    return isReceiverDerivedBorrow(alias, visiting);
  if (exprAs<This>(expression) != nullptr) {
    return true;
  }
  if (const auto *variable = exprAs<Variable>(expression)) {
    const Symbol *symbol = resolve(variable->name());
    if (symbol != nullptr && symbol->retainedDependency != nullptr) {
      BindingDependencyRef loan = symbol->retainedDependency;
      if (loan != nullptr && loan->receiverOrigin)
        return true;
    }
    if (currentClass && symbol != nullptr &&
        symbol->bindingKind == SemanticBindingKind::Field &&
        !symbol->staticMember) {
      // An unqualified instance field is the same receiver-rooted place as
      // an explicit this.field projection. Keep that resolved provenance
      // while leaving a same-spelled local or parameter independent.
      return true;
    }
    if (const auto complete = completeBorrowDependencySet(expression);
        complete && complete->possibleAlternatives.empty() &&
        !complete->dependencies.empty() &&
        std::all_of(complete->dependencies.begin(),
                    complete->dependencies.end(), [](const auto &dependency) {
                      return dependency.designatedFields.empty() &&
                             dependency.conditions.empty();
                    })) {
      return complete->possibleAlternatives.empty() &&
             !complete->dependencies.empty() &&
             std::all_of(complete->dependencies.begin(),
                         complete->dependencies.end(),
                         [](const auto &dependency) {
                           return dependency.designatedFields.empty() &&
                                  dependency.conditions.empty() &&
                                  dependency.place.receiver;
                         });
    }
    if (const ExprPtr *source = storedBorrowSource(expression)) {
      return isReceiverDerivedBorrow(*source, visiting);
    }
    return false;
  }
  if (const auto *grouping = exprAs<Grouping>(expression)) {
    return isReceiverDerivedBorrow(grouping->expression(), visiting);
  }
  if (const auto *binary = exprAs<Binary>(expression);
      binary != nullptr && binary->oper().kind == TokenKind::COMMA) {
    return isReceiverDerivedBorrow(binary->right(), visiting);
  }
  if (const auto *index = exprAs<Index>(expression)) {
    return isReceiverDerivedBorrow(index->object(), visiting);
  }
  if (const auto *member = exprAs<Get>(expression)) {
    return isReceiverDerivedBorrow(member->object(), visiting);
  }
  if (const auto *unary = exprAs<Unary>(expression);
      unary != nullptr && unary->oper().kind == TokenKind::STAR) {
    return isReceiverDerivedBorrow(unary->right(), visiting);
  }
  if (const auto *call = exprAs<Call>(expression)) {
    const ResolvedCallInfo *resolved = semanticModel.findCall(*call);
    if (resolved != nullptr &&
        resolved->borrowOrigin == BorrowOriginKind::Receiver &&
        exprAs<Get>(call->callee().get()) == nullptr) {
      return currentClass.has_value();
    }
  }
  if (const ExprPtr *source = storedBorrowSource(expression)) {
    return isReceiverDerivedBorrow(*source, visiting);
  }
  return false;
}

auto SemanticVisitor::Impl::hasStableBorrowStorage(
    const ExprPtr &expression) const -> bool {
  return hasStableBorrowStorage(expression.get());
}

auto SemanticVisitor::Impl::hasStableBorrowStorage(const Expr *expression) const
    -> bool {
  std::unordered_set<const Expr *> visiting;
  return hasStableBorrowStorage(expression, visiting);
}

auto SemanticVisitor::Impl::hasStableBorrowStorage(
    const ExprPtr &expression, std::unordered_set<const Expr *> &visiting) const
    -> bool {
  return hasStableBorrowStorage(expression.get(), visiting);
}

auto SemanticVisitor::Impl::hasStableBorrowStorage(
    const Expr *expression, std::unordered_set<const Expr *> &visiting) const
    -> bool {
  if (!expression || !visiting.insert(expression).second) {
    return false;
  }
  if (const auto *construction =
          semanticModel.findContextualConstruction(*expression);
      construction && construction->contextualBorrowDependencies) {
    const auto &dependencies =
        construction->contextualBorrowDependencies->dependencies;
    return !dependencies.empty() &&
           std::all_of(
               dependencies.begin(), dependencies.end(),
               [](const auto &dependency) { return dependency.place.valid(); });
  }
  if (const auto *alias = semanticModel.findExpressionAlias(*expression))
    return hasStableBorrowStorage(alias, visiting);
  if (exprAs<Variable>(expression) != nullptr) {
    if (const ExprPtr *source = storedBorrowSource(expression)) {
      return hasStableBorrowStorage(*source, visiting);
    }
    return true;
  }
  if (exprAs<QualifiedName>(expression) != nullptr ||
      exprAs<This>(expression) != nullptr) {
    return true;
  }
  if (const auto *grouping = exprAs<Grouping>(expression)) {
    return hasStableBorrowStorage(grouping->expression(), visiting);
  }
  // A moved value's text relays still view its owner's storage (L-OWN-02);
  // a consuming method cannot return a reference into the moved value.
  if (const ExprPtr *moved = explicitMoveSource(expression);
      moved != nullptr && *moved) {
    const ExpressionInfo *info = semanticModel.findExpression(**moved);
    if (info != nullptr && isTextDependentValue(*info))
      return hasStableBorrowStorage(*moved, visiting);
  }
  if (const auto dependencies =
          semanticModel.findBorrowDependencies(*expression);
      !dependencies.empty())
    return std::all_of(
        dependencies.begin(), dependencies.end(), [](const auto &dependency) {
          return dependency.place.root != 0 || dependency.place.receiver;
        });
  if (const auto *binary = exprAs<Binary>(expression);
      binary != nullptr && binary->oper().kind == TokenKind::COMMA) {
    return hasStableBorrowStorage(binary->right(), visiting);
  }
  if (receiverStorageBorrow(expression)) {
    const ExprPtr *receiver = storedBorrowSource(expression);
    if (receiver == nullptr)
      return currentClass.has_value(); // An implicit receiver is addressable.
    const auto *info = semanticModel.findExpression(**receiver);
    // A temporary can carry a long-lived external borrow without its own
    // storage becoming long-lived. Compact ordinary receiver contracts
    // protect that physical storage, not the carried external referent.
    return info != nullptr && info->category == ValueCategory::Place &&
           hasStableBorrowStorage(*receiver, visiting);
  }
  if (const auto *operation = semanticModel.findOperator(*expression);
      operation != nullptr && !operation->borrowFields.empty()) {
    const ExprPtr *source = operatorBorrowSource(expression, *operation);
    // An exact stored-field mapping instead follows the external referent;
    // extracting it does not depend on retaining a temporary cursor shell.
    return source != nullptr && hasStableBorrowStorage(*source, visiting);
  }
  if (const auto *index = exprAs<Index>(expression)) {
    return hasStableBorrowStorage(index->object(), visiting);
  }
  if (const auto *member = exprAs<Get>(expression)) {
    return hasStableBorrowStorage(member->object(), visiting);
  }
  if (const auto *unary = exprAs<Unary>(expression);
      unary != nullptr && unary->oper().kind == TokenKind::STAR) {
    const ExpressionInfo *owner = semanticModel.findExpression(*unary->right());
    return owner != nullptr && owner->category == ValueCategory::Place &&
           hasStableBorrowStorage(unary->right(), visiting);
  }
  if (const auto *call = exprAs<Call>(expression)) {
    const ResolvedCallInfo *resolved = semanticModel.findCall(*call);
    // A signature `static` result (RFC 0004) names no place, but its
    // referent is static storage all the same.
    if (resolved != nullptr &&
        resolved->borrowOrigin == BorrowOriginKind::Global &&
        (!resolved->borrowPlace || resolved->borrowPlace->valid())) {
      return true;
    }
    if (resolved != nullptr &&
        resolved->borrowOrigin == BorrowOriginKind::Receiver &&
        exprAs<Get>(call->callee().get()) == nullptr) {
      return currentClass.has_value();
    }
  }
  if (const ExprPtr *source = storedBorrowSource(expression)) {
    return hasStableBorrowStorage(*source, visiting);
  }
  return false;
}

auto SemanticVisitor::Impl::genericDefaultConstant(
    const Token &name, const std::vector<std::string> &fromScope) const
    -> std::optional<GenericDefaultConstant> {
  for (std::size_t count = fromScope.size() + 1; count > 0; --count) {
    const std::string qualified =
        qualifiedName(fromScope, count - 1, name.lexeme);
    const auto found = genericDefaultConstants.find(qualified);
    if (found == genericDefaultConstants.end()) {
      continue;
    }
    for (auto candidate = found->second.rbegin();
         candidate != found->second.rend(); ++candidate) {
      if ((candidate->sourceUnit == currentSourceUnit &&
           candidate->declaration.position < name.position) ||
          (!candidate->internalLinkage &&
           candidate->sourceUnit != currentSourceUnit &&
           declarationVisible(candidate->sourceUnit, candidate->declaration))) {
        return *candidate;
      }
    }
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::evaluateGenericDefaultConstantInitializer(
    const Expr &expression, const std::vector<std::string> &fromScope) const
    -> std::optional<std::uint64_t> {
  if (const auto *literal = exprAs<LiteralExpr>(&expression)) {
    if (const auto *value = std::get_if<std::uint64_t>(&literal->value())) {
      return *value;
    }
    return std::nullopt;
  }
  if (const auto *variable = exprAs<Variable>(&expression)) {
    const std::optional<GenericDefaultConstant> constant =
        genericDefaultConstant(variable->name(), fromScope);
    return constant ? std::optional{constant->value} : std::nullopt;
  }
  if (const auto *grouping = exprAs<Grouping>(&expression)) {
    return evaluateGenericDefaultConstantInitializer(*grouping->expression(),
                                                     fromScope);
  }
  if (const auto *conversion = exprAs<Conversion>(&expression)) {
    const TypeRef &target = conversion->targetType();
    if (target.name.last().kind != TokenKind::UINT64 ||
        !target.pointers.empty() || target.reference ||
        !target.arrayExtents.empty() || !target.arguments.empty()) {
      return std::nullopt;
    }
    return evaluateGenericDefaultConstantInitializer(*conversion->value(),
                                                     fromScope);
  }
  const auto *binary = exprAs<Binary>(&expression);
  if (binary == nullptr || (binary->oper().kind != TokenKind::PLUS &&
                            binary->oper().kind != TokenKind::MINUS &&
                            binary->oper().kind != TokenKind::STAR &&
                            binary->oper().kind != TokenKind::SLASH &&
                            binary->oper().kind != TokenKind::PERCENT)) {
    return std::nullopt;
  }
  const std::optional<std::uint64_t> left =
      evaluateGenericDefaultConstantInitializer(*binary->left(), fromScope);
  const std::optional<std::uint64_t> right =
      evaluateGenericDefaultConstantInitializer(*binary->right(), fromScope);
  if (!left || !right) {
    return std::nullopt;
  }
  const ConstantEvaluation evaluated = evaluateConstantBinary(
      binary->oper().kind,
      ConstantValue{makeConstantInteger({.magnitude = *left}, {.width = 64})},
      ConstantValue{makeConstantInteger({.magnitude = *right}, {.width = 64})},
      CheckedIntegerDomain{.width = 64});
  return evaluated ? constantUnsignedMagnitude(*evaluated.value) : std::nullopt;
}

auto SemanticVisitor::Impl::recordGenericDefaultConstant(
    const VariableDecl &declaration, const std::vector<std::string> &fromScope)
    -> void {
  const TypeRef &type = declaration.type();
  if (!declaration.isConstexpr() || declaration.isMutable() ||
      declaration.initializer() == nullptr || type.reference ||
      !isInteger(typeOf(type, fromScope))) {
    return;
  }
  const std::optional<std::uint64_t> value =
      evaluateGenericDefaultConstantInitializer(*declaration.initializer(),
                                                fromScope);
  if (!value) {
    return;
  }
  const std::string qualified =
      qualifiedName(fromScope, declaration.name().lexeme);
  genericDefaultConstants[qualified].push_back(GenericDefaultConstant{
      .value = *value,
      .uint64 = type.name.last().kind == TokenKind::UINT64,
      .sourceUnit = currentSourceUnit,
      .internalLinkage = declaration.isStatic(),
      .qualifiedName = qualified,
      .declaration = declaration.name(),
      .variable = &declaration});
}

auto SemanticVisitor::Impl::recordGenericDefaultConstantUses() -> void {
  for (std::size_t index = lateFinalization == nullptr
                               ? 0
                               : lateFinalization->genericDefaultConstantUses;
       index < genericDefaultConstantUses.size(); ++index) {
    const GenericDefaultConstantUse &use = genericDefaultConstantUses[index];
    const Symbol *symbol = nullptr;
    if (use.constant.internalLinkage) {
      const auto unit =
          valueFlow.internalNamespaceSymbols.find(use.constant.sourceUnit);
      if (unit != valueFlow.internalNamespaceSymbols.end()) {
        const auto found = unit->second.find(use.constant.qualifiedName);
        if (found != unit->second.end()) {
          symbol = &found->second;
        }
      }
    } else {
      const auto found =
          valueFlow.namespaceSymbols.find(use.constant.qualifiedName);
      if (found != valueFlow.namespaceSymbols.end()) {
        symbol = &found->second;
      }
    }
    if (symbol == nullptr || symbol->toolingSymbol == 0) {
      continue;
    }
    semanticModel.recordOccurrence(
        {.sourceUnit = sourceUnitFor(use.token),
         .span = tokenSpan(use.token),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = symbol->toolingSymbol,
         .roles = OccurrenceRole::Reference | OccurrenceRole::Read,
         .name = use.token.lexeme,
         .type = SemanticType::UInt64});
  }
}

auto SemanticVisitor::Impl::normalizeGenericValueDefault(
    const ArrayExtentExpr &expression,
    const std::vector<std::string> &fromScope)
    -> std::shared_ptr<const GenericValueExpression> {
  if (expression.isAtom()) {
    if (const auto *value =
            std::get_if<std::uint64_t>(&expression.token.literal)) {
      return std::make_shared<GenericValueExpression>(
          GenericValueExpression{.kind = GenericValueExpression::UInt64,
                                 .token = expression.token,
                                 .value = *value});
    }
    if (expression.token.kind == TokenKind::IDENTIFIER) {
      if (const std::optional<CompileTimeValue> parameter =
              resolveValueParameter(expression.token)) {
        if (parameter->kind == CompileTimeValue::UInt64) {
          return std::make_shared<GenericValueExpression>(
              GenericValueExpression{.kind = GenericValueExpression::UInt64,
                                     .token = expression.token,
                                     .value = parameter->value});
        }
        if (parameter->kind == CompileTimeValue::Parameter) {
          recordGenericParameterUse(expression.token, *parameter,
                                    OccurrenceRole::Read);
          return std::make_shared<GenericValueExpression>(
              GenericValueExpression{.kind = GenericValueExpression::Parameter,
                                     .token = expression.token,
                                     .parameterId = parameter->parameterId});
        }
      }
      const Symbol *symbol = resolve(expression.token);
      const ConstantValue *constant =
          symbol == nullptr ? nullptr : constantFor(*symbol);
      if (constant != nullptr) {
        if (const std::optional<std::uint64_t> value =
                constantUnsignedMagnitude(*constant)) {
          return std::make_shared<GenericValueExpression>(
              GenericValueExpression{.kind = GenericValueExpression::UInt64,
                                     .token = expression.token,
                                     .value = *value});
        }
      }
      if (const std::optional<GenericDefaultConstant> constant =
              genericDefaultConstant(expression.token, fromScope);
          constant && constant->uint64) {
        genericDefaultConstantUses.push_back(
            {.token = expression.token, .constant = *constant});
        return std::make_shared<GenericValueExpression>(
            GenericValueExpression{.kind = GenericValueExpression::UInt64,
                                   .token = expression.token,
                                   .value = constant->value});
      }
    }
    report(expression.token,
           "A generic value default must use uint64_t literals, visible "
           "uint64_t constexpr bindings, or earlier value parameters.",
           "GTI-S2026");
    return nullptr;
  }

  if (!expression.left || !expression.right) {
    report(expression.token, "Malformed generic value default expression.",
           "GTI-S2026");
    return nullptr;
  }
  const std::shared_ptr<const GenericValueExpression> left =
      normalizeGenericValueDefault(*expression.left, fromScope);
  const std::shared_ptr<const GenericValueExpression> right =
      normalizeGenericValueDefault(*expression.right, fromScope);
  if (!left || !right) {
    return nullptr;
  }
  if (left->kind == GenericValueExpression::UInt64 &&
      right->kind == GenericValueExpression::UInt64) {
    const ConstantEvaluation evaluated = evaluateConstantBinary(
        expression.token.kind,
        ConstantValue{
            makeConstantInteger({.magnitude = left->value}, {.width = 64})},
        ConstantValue{
            makeConstantInteger({.magnitude = right->value}, {.width = 64})},
        CheckedIntegerDomain{.width = 64});
    if (evaluated) {
      return std::make_shared<GenericValueExpression>(GenericValueExpression{
          .kind = GenericValueExpression::UInt64,
          .token = expression.token,
          .value = *constantUnsignedMagnitude(*evaluated.value)});
    }
    report(expression.token,
           evaluated.failure == ConstantEvaluationFailure::IntegerOverflow
               ? (expression.token.kind == TokenKind::MINUS
                      ? "Generic value default arithmetic underflows uint64_t."
                      : "Generic value default arithmetic overflows uint64_t.")
               : "Generic value default arithmetic cannot divide or take "
                 "modulo by zero.",
           "GTI-S2026");
    return nullptr;
  }
  return std::make_shared<GenericValueExpression>(
      GenericValueExpression{.kind = GenericValueExpression::Binary,
                             .token = expression.token,
                             .left = std::move(left),
                             .right = std::move(right)});
}

auto SemanticVisitor::Impl::evaluateGenericValueExpression(
    const GenericValueExpression &expression,
    const GenericSubstitution &substitution) const -> GenericValueEvaluation {
  if (expression.kind == GenericValueExpression::UInt64) {
    return {.value = CompileTimeValue::uint64(expression.value)};
  }
  if (expression.kind == GenericValueExpression::Parameter) {
    if (const auto found = substitution.values.find(expression.parameterId);
        found != substitution.values.end()) {
      return {.value = found->second};
    }
    return {.value = CompileTimeValue::parameter(expression.parameterId)};
  }
  if (!expression.left || !expression.right) {
    return {.failure = ConstantEvaluationFailure::UnsupportedExpression,
            .token = &expression.token};
  }
  const GenericValueEvaluation left =
      evaluateGenericValueExpression(*expression.left, substitution);
  if (!left.value) {
    return left;
  }
  const GenericValueEvaluation right =
      evaluateGenericValueExpression(*expression.right, substitution);
  if (!right.value) {
    return right;
  }
  if (left.value->kind != CompileTimeValue::UInt64 ||
      right.value->kind != CompileTimeValue::UInt64) {
    return {.value = CompileTimeValue{}};
  }
  const ConstantEvaluation evaluated = evaluateConstantBinary(
      expression.token.kind,
      ConstantValue{
          makeConstantInteger({.magnitude = left.value->value}, {.width = 64})},
      ConstantValue{makeConstantInteger({.magnitude = right.value->value},
                                        {.width = 64})},
      CheckedIntegerDomain{.width = 64});
  if (!evaluated) {
    return {.failure = evaluated.failure, .token = &expression.token};
  }
  return {.value = CompileTimeValue::uint64(
              *constantUnsignedMagnitude(*evaluated.value))};
}

auto SemanticVisitor::Impl::firstNestedTypeConstraintFailure(
    const SemanticType &type) const -> std::optional<ConstraintFailure> {
  // Defaults can mention an earlier parameter without proving its eventual
  // constraints. Validate every closed component now, and the remaining
  // components after substitution when the default is actually selected.
  for (const SemanticType &argument : type.arguments) {
    if (auto failure = firstNestedTypeConstraintFailure(argument)) {
      return failure;
    }
  }
  const std::vector<GenericParameterInfo> *parameters = nullptr;
  if (type.kind == SemanticType::Class && type.classId != 0 &&
      type.classId <= classes.size())
    parameters = &classInfo(type.classId).genericParameters;
  else if (type.kind == SemanticType::Enum && type.enumId != 0 &&
           type.enumId <= enums.size())
    parameters = &enums[type.enumId - 1].genericParameters;
  if (parameters == nullptr) {
    return std::nullopt;
  }
  std::size_t index = 0;
  for (const GenericParameterInfo &parameter : *parameters) {
    if (parameter.value) {
      continue;
    }
    const std::size_t end = parameter.pack ? type.arguments.size() : index + 1;
    for (; index < end && index < type.arguments.size(); ++index) {
      if (containsOpenTypeParameter(type.arguments[index])) {
        continue;
      }
      if (auto failure =
              firstConstraintFailure({parameter}, {type.arguments[index]})) {
        return failure;
      }
    }
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::applyGenericDefaults(
    const std::vector<GenericParameterInfo> &parameters,
    GenericSubstitution &substitution, const Token &site, bool diagnoseFailure)
    -> bool {
  bool valid = true;
  for (const GenericParameterInfo &parameter : parameters) {
    if (parameter.value) {
      if (substitution.values.contains(parameter.id) ||
          !parameter.defaultValue) {
        continue;
      }
      const GenericValueEvaluation evaluation =
          evaluateGenericValueExpression(*parameter.defaultValue, substitution);
      if (!evaluation.value) {
        if (diagnoseFailure) {
          const Token &location =
              evaluation.token == nullptr ? site : *evaluation.token;
          if (evaluation.failure ==
              ConstantEvaluationFailure::IntegerOverflow) {
            report(location,
                   location.kind == TokenKind::MINUS
                       ? "Generic value default arithmetic underflows "
                         "uint64_t for the selected arguments."
                       : "Generic value default arithmetic overflows "
                         "uint64_t for the selected arguments.",
                   "GTI-S2026");
          } else if (evaluation.failure ==
                         ConstantEvaluationFailure::DivisionByZero ||
                     evaluation.failure ==
                         ConstantEvaluationFailure::ModuloByZero) {
            report(location,
                   "Generic value default arithmetic cannot divide or take "
                   "modulo by zero for the selected arguments.",
                   "GTI-S2026");
          } else {
            report(location,
                   "Default for generic value parameter '" +
                       parameter.name.lexeme +
                       "' is invalid for the selected arguments.",
                   "GTI-S2026");
          }
        }
        valid = false;
      } else {
        substitution.values.emplace(parameter.id, *evaluation.value);
      }
      continue;
    }
    if (substitution.types.contains(parameter.id) || !parameter.defaultType) {
      continue;
    }
    const SemanticType type =
        substituteType(*parameter.defaultType, substitution);
    if (type == SemanticType::Unknown) {
      if (diagnoseFailure) {
        report(site,
               "Default for generic type parameter '" + parameter.name.lexeme +
                   "' does not resolve to a type.",
               "GTI-S2023");
      }
      valid = false;
    } else {
      if (const auto failure = firstNestedTypeConstraintFailure(type)) {
        if (diagnoseFailure) {
          reportConstraintFailure(site, *failure);
        }
        valid = false;
      }
      if (!containsOpenTypeParameter(type)) {
        if (const auto failure = firstConstraintFailure({parameter}, {type})) {
          if (diagnoseFailure) {
            reportConstraintFailure(site, *failure);
          }
          valid = false;
        }
      }
      substitution.types.emplace(parameter.id, type);
    }
  }
  return valid;
}

auto SemanticVisitor::Impl::makeGenericParameters(
    const std::vector<GenericParameter> &parameters,
    const Token &declarationName, const std::vector<std::string> &fromScope,
    bool resolveDefaults, bool deferInlineConcepts)
    -> std::vector<GenericParameterInfo> {
  std::vector<GenericParameterInfo> result;
  result.reserve(parameters.size());
  std::unordered_set<std::string> names;
  bool sawValueParameter = false;
  for (const GenericParameter &parameter : parameters) {
    if (parameter.name.lexeme == declarationName.lexeme) {
      report(parameter.name, "Generic parameter cannot have the same name "
                             "as its declaration.");
      continue;
    }
    if (!names.insert(parameter.name.lexeme).second) {
      report(parameter.name, std::string("Duplicate generic ") +
                                 (parameter.valueType ? "value" : "type") +
                                 " parameter '" + parameter.name.lexeme + "'.");
      continue;
    }
    const bool valueParameter = parameter.valueType.has_value();
    if (valueParameter) {
      sawValueParameter = true;
      if (parameter.valueType->kind != TokenKind::UINT64) {
        report(*parameter.valueType,
               "Value generic parameters currently require type uint64_t.",
               "GTI-S2026");
      }
    } else if (sawValueParameter) {
      report(parameter.name,
             "Generic type parameters must appear before value "
             "parameters.",
             "GTI-S2026");
    }
    GenericConstraintSet constraints = 0;
    ConceptId constraintConcept = 0;
    bool deferConstraint = false;
    if (parameter.constraint) {
      if (reportCompilerPrivatePath(*parameter.constraint)) {
        constraints = constraintBit(GenericConstraintKind::Invalid);
        const GenericParameterId id = nextGenericParameterId++;
        genericConstraints.insert_or_assign(id, constraints);
        result.push_back(
            GenericParameterInfo{.id = id,
                                 .name = parameter.name,
                                 .pack = parameter.pack.has_value(),
                                 .value = valueParameter,
                                 .constraints = constraints,
                                 .constraintName = parameter.constraint});
        continue;
      }
      if (valueParameter) {
        report(parameter.constraint->last(),
               "Generic constraints can only apply to type parameters.",
               "GTI-S2029");
        constraints = constraintBit(GenericConstraintKind::Invalid);
      } else if (const std::optional<ConceptId> resolved =
                     resolveConceptPath(*parameter.constraint, fromScope)) {
        constraintConcept = *resolved;
        const RegisteredConcept &conceptInfo = concepts[*resolved - 1];
        const std::vector<std::string> enclosingNamespace = currentNamespace;
        currentNamespace = fromScope;
        recordQualifiedPathUses(*parameter.constraint);
        currentNamespace = enclosingNamespace;
        semanticModel.recordOccurrence(
            {.sourceUnit = currentSourceUnit,
             .span = tokenSpan(parameter.constraint->last()),
             .kind = SemanticOccurrenceKind::Symbol,
             .symbol = conceptInfo.symbol,
             .roles = OccurrenceRole::Reference | OccurrenceRole::TypeUse,
             .name = parameter.constraint->last().lexeme});
        if (conceptInfo.declaration->compilerBinding() &&
            currentSourceUnit != conceptInfo.sourceUnit) {
          report(parameter.constraint->last(),
                 "Compiler capability concept '" + conceptInfo.qualifiedName +
                     "' is private to its standard-library unit; compose a "
                     "public concept instead.",
                 "GTI-S2049");
          constraints = constraintBit(GenericConstraintKind::Invalid);
        } else if (deferInlineConcepts) {
          // Class and enum parameters register before type aliases and the
          // remaining classes. Resolving the concept now would read its
          // requirement types too early, so it waits for
          // resolveDeferredInlineConceptConstraints.
          deferConstraint = true;
        } else {
          constraints =
              inlineConceptConstraints(*resolved, parameter.constraint->last());
        }
      } else {
        const std::optional<ConceptId> global =
            resolveConceptPathGlobally(*parameter.constraint, fromScope);
        if (!(global && *global != 0 && *global <= concepts.size() &&
              reportInvisibleDeclaration(
                  parameter.constraint->last(),
                  pathSpelling(*parameter.constraint),
                  concepts[*global - 1].declaration->name(),
                  concepts[*global - 1].sourceUnit))) {
          report(parameter.constraint->last(),
                 "Unknown generic concept '" +
                     pathSpelling(*parameter.constraint) +
                     "'. Concepts must be declared or made visible through "
                     "the prelude or a direct #include.",
                 "GTI-S2029");
          diagnostics.back().missingIncludeName =
              parameter.constraint->last().lexeme;
        }
        constraints = constraintBit(GenericConstraintKind::Invalid);
      }
    }
    const GenericParameterId id = nextGenericParameterId++;
    genericConstraints.insert_or_assign(id, constraints);
    if (constraintConcept != 0) {
      genericConstraintConcepts.insert_or_assign(id, constraintConcept);
    }
    if (deferConstraint) {
      deferredInlineConceptConstraints.push_back(
          {.parameter = id,
           .conceptId = constraintConcept,
           .site = &parameter.constraint->last()});
    }
    result.push_back(
        GenericParameterInfo{.id = id,
                             .name = parameter.name,
                             .pack = parameter.pack.has_value(),
                             .value = valueParameter,
                             .constraints = constraints,
                             .constraintName = parameter.constraint,
                             .conceptId = constraintConcept});
    const SemanticType parameterType =
        valueParameter ? SemanticType::UInt64 : SemanticType::typeParameter(id);
    const SymbolId symbol = recordToolingSymbol(
        parameter.name,
        valueParameter ? SymbolKind::ValueParameter : SymbolKind::TypeParameter,
        declarationName.lexeme + "::" + parameter.name.lexeme, parameterType);
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(parameter.name),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = symbol,
         .roles = OccurrenceRole::Declaration | OccurrenceRole::Definition,
         .name = parameter.name.lexeme,
         .type = parameterType});
  }
  if (resolveDefaults)
    resolveGenericParameterDefaults(parameters, result, fromScope);
  return result;
}

auto SemanticVisitor::Impl::inlineConceptConstraints(ConceptId id,
                                                     const Token &site)
    -> GenericConstraintSet {
  (void)resolveConcept(id, &site);
  const RegisteredConcept &conceptInfo = concepts[id - 1];
  if (conceptInfo.declaration->typeParameters().size() != 1) {
    report(site,
           "Inline generic constraints require a unary concept; "
           "use a trailing requires clause for relational "
           "concepts.",
           "GTI-S2029");
    return constraintBit(GenericConstraintKind::Invalid);
  }
  if (conceptInfo.protocol) {
    // Satisfaction needs a conformance block, which an inline
    // constraint's atomic facts cannot express.
    report(site,
           "A concept with a body must be written in a trailing "
           "requires clause.",
           "GTI-S2029");
    return constraintBit(GenericConstraintKind::Invalid);
  }
  return conceptInfo.parameterConstraints.empty()
             ? constraintBit(GenericConstraintKind::Invalid)
             : conceptInfo.parameterConstraints.front();
}

auto SemanticVisitor::Impl::resolveDeferredInlineConceptConstraints() -> void {
  if (deferredInlineConceptConstraints.empty())
    return;
  std::unordered_map<GenericParameterId, GenericConstraintSet> resolved;
  for (const DeferredInlineConceptConstraint &deferred :
       deferredInlineConceptConstraints) {
    const GenericConstraintSet constraints =
        inlineConceptConstraints(deferred.conceptId, *deferred.site);
    genericConstraints.insert_or_assign(deferred.parameter, constraints);
    resolved.insert_or_assign(deferred.parameter, constraints);
  }
  deferredInlineConceptConstraints.clear();
  const auto update = [&](std::vector<GenericParameterInfo> &parameters) {
    for (GenericParameterInfo &parameter : parameters) {
      if (const auto found = resolved.find(parameter.id);
          found != resolved.end())
        parameter.constraints = found->second;
    }
  };
  for (ClassInfo &info : registering(classes, registrationFloor.classes))
    update(info.genericParameters);
  for (EnumInfo &info : registering(enums, registrationFloor.enums))
    update(info.genericParameters);
}

auto SemanticVisitor::Impl::validateNominalGenericDefaults(
    const std::vector<GenericParameter> &parameters,
    const std::vector<GenericParameterInfo> &resolved) -> void {
  for (const GenericParameter &parameter : parameters) {
    if (!parameter.defaultType)
      continue;
    const auto found =
        std::find_if(resolved.begin(), resolved.end(),
                     [&](const GenericParameterInfo &info) {
                       return info.name.lexeme == parameter.name.lexeme;
                     });
    if (found == resolved.end() || !found->defaultType)
      continue;
    // Only closed components have an answer here. applyGenericDefaults checks
    // the rest when a use selects the default.
    const SemanticType &type = *found->defaultType;
    auto failure = firstNestedTypeConstraintFailure(type);
    if (!failure && !containsOpenTypeParameter(type))
      failure = firstConstraintFailure({*found}, {type});
    if (failure)
      reportConstraintFailure(parameter.defaultType->name.last(), *failure);
  }
}

auto SemanticVisitor::Impl::resolveGenericParameterDefaults(
    const std::vector<GenericParameter> &parameters,
    std::vector<GenericParameterInfo> &result,
    const std::vector<std::string> &fromScope) -> void {
  bool sawDefault = false;
  const bool hasPack = std::any_of(parameters.begin(), parameters.end(),
                                   [](const GenericParameter &parameter) {
                                     return parameter.pack.has_value();
                                   });
  std::vector<GenericParameterInfo> available;
  available.reserve(result.size());
  for (const GenericParameter &parameter : parameters) {
    const auto found = std::find_if(
        result.begin(), result.end(), [&](const GenericParameterInfo &info) {
          return info.name.lexeme == parameter.name.lexeme &&
                 info.name.position == parameter.name.position &&
                 info.name.source == parameter.name.source;
        });
    if (found == result.end()) {
      continue;
    }
    const bool hasDefault = parameter.equal.has_value();
    if (hasDefault) {
      sawDefault = true;
    } else if (sawDefault && !parameter.pack) {
      report(parameter.name,
             "A generic parameter without a default cannot follow a "
             "defaulted parameter.",
             "GTI-S2026");
    }
    if (parameter.pack && hasDefault) {
      report(*parameter.equal,
             "A generic type pack cannot declare a default argument.",
             "GTI-S2023");
    } else if (hasPack && hasDefault) {
      report(*parameter.equal,
             "Generic defaults are not supported in a parameter list that "
             "contains a type pack.",
             "GTI-S2023");
    }

    beginTypeParameterScope(available);
    if (parameter.defaultType) {
      const auto referencesUnavailableParameter =
          [&](const auto &self, const TypeRef &type) -> bool {
        if (type.qualifiedOwner && self(self, *type.qualifiedOwner)) {
          return true;
        }
        if (type.name.segments.size() == 1 &&
            std::any_of(parameters.begin(), parameters.end(),
                        [&](const GenericParameter &candidate) {
                          return candidate.name.lexeme ==
                                 type.name.last().lexeme;
                        }) &&
            std::none_of(available.begin(), available.end(),
                         [&](const GenericParameterInfo &candidate) {
                           return candidate.name.lexeme ==
                                  type.name.last().lexeme;
                         })) {
          return true;
        }
        return std::any_of(
            type.arguments.begin(), type.arguments.end(),
            [&](const TypeRef &argument) { return self(self, argument); });
      };
      if (referencesUnavailableParameter(referencesUnavailableParameter,
                                         *parameter.defaultType)) {
        report(parameter.defaultType->name.last(),
               "A generic type default may reference only visible types and "
               "earlier generic parameters.",
               "GTI-S2023");
      } else {
        const std::size_t diagnosticStart = diagnostics.size();
        const bool enclosingDefault = resolvingGenericTypeDefault;
        resolvingGenericTypeDefault = true;
        validateType(*parameter.defaultType);
        const SemanticType type = typeOf(*parameter.defaultType);
        if (type == SemanticType::Unknown &&
            diagnostics.size() == diagnosticStart) {
          report(parameter.defaultType->name.last(),
                 "A generic type default may reference only visible types "
                 "and earlier generic parameters.",
                 "GTI-S2023");
        } else if (type != SemanticType::Unknown) {
          // Registration may precede the members needed even by an atomic
          // constraint. The lexical pass checks closed defaults; selecting a
          // dependent default checks its substituted type.
          if (const auto failed =
                  deferringNominalDefaultConstraints
                      ? std::optional<GenericConstraintKind>{}
                      : firstUnsatisfiedConstraint(type, found->constraints)) {
            reportConstraintFailure(
                parameter.defaultType->name.last(),
                ConstraintFailure{.parameter = found->name,
                                  .argument = type,
                                  .constraints = found->constraints,
                                  .failed = *failed,
                                  .constraintName = found->constraintName});
          } else {
            found->defaultType = std::make_shared<SemanticType>(type);
          }
        }
        resolvingGenericTypeDefault = enclosingDefault;
      }
    } else if (parameter.defaultValue) {
      const auto unavailableValueParameter =
          [&](const auto &self,
              const ArrayExtentExpr &expression) -> const Token * {
        if (expression.isAtom()) {
          if (expression.token.kind != TokenKind::IDENTIFIER) {
            return nullptr;
          }
          const bool declaredGeneric = std::any_of(
              parameters.begin(), parameters.end(),
              [&](const GenericParameter &candidate) {
                return candidate.name.lexeme == expression.token.lexeme;
              });
          const bool availableValue = std::any_of(
              available.begin(), available.end(),
              [&](const GenericParameterInfo &candidate) {
                return candidate.value &&
                       candidate.name.lexeme == expression.token.lexeme;
              });
          return declaredGeneric && !availableValue ? &expression.token
                                                    : nullptr;
        }
        if (expression.left) {
          if (const Token *token = self(self, *expression.left)) {
            return token;
          }
        }
        return expression.right ? self(self, *expression.right) : nullptr;
      };
      if (const Token *token = unavailableValueParameter(
              unavailableValueParameter, *parameter.defaultValue)) {
        report(*token,
               "A generic value default may reference only earlier value "
               "parameters.",
               "GTI-S2026");
      } else {
        found->defaultValue =
            normalizeGenericValueDefault(*parameter.defaultValue, fromScope);
      }
    }
    endTypeParameterScope();
    available.emplace_back(*found);
  }
}

auto SemanticVisitor::Impl::genericParametersFor(const FunctionDecl &function)
    const -> const std::vector<GenericParameterInfo> & {
  static const std::vector<GenericParameterInfo> empty;
  const auto found = functionGenericParameters.find(&function);
  return found == functionGenericParameters.end() ? empty : found->second;
}

auto SemanticVisitor::Impl::definitionOwnerParametersFor(
    const FunctionDecl &function) const
    -> const std::vector<GenericParameterInfo> & {
  static const std::vector<GenericParameterInfo> empty;
  const auto found = catalog.definitionOwnerGenericParameters.find(&function);
  return found == catalog.definitionOwnerGenericParameters.end()
             ? empty
             : found->second;
}

auto SemanticVisitor::Impl::beginTypeParameterScope(
    const std::vector<GenericParameterInfo> &parameters) -> void {
  auto &scope = typeParameterScopes.emplace_back();
  auto &values = valueParameterScopes.emplace_back();
  auto &packs = typePackScopes.emplace_back();
  auto &requirements = requirementScopes.emplace_back();
  for (const GenericParameterInfo &parameter : parameters) {
    if (parameter.value) {
      const auto concrete = instanceValueSubstitution.find(parameter.id);
      values.emplace(parameter.name.lexeme,
                     concrete == instanceValueSubstitution.end()
                         ? CompileTimeValue::parameter(parameter.id)
                         : concrete->second);
      continue;
    }
    const auto concrete = instanceTypeSubstitution.find(parameter.id);
    scope.emplace(parameter.name.lexeme,
                  concrete == instanceTypeSubstitution.end()
                      ? SemanticType::typeParameter(parameter.id)
                      : concrete->second);
    // An inline class annotation carries the same concept application as a
    // trailing requires clause. Make its guaranteed operations available to
    // all class bodies, including constructors and destructors, without
    // manufacturing proof for concrete arguments before their admission check.
    if (concrete == instanceTypeSubstitution.end() &&
        parameter.conceptId != 0 &&
        !invalidConstraintSet(parameter.constraints)) {
      requirements.push_back(
          {.conceptId = parameter.conceptId,
           .arguments = {parameter.pack
                             ? SemanticType::typePack(parameter.id)
                             : SemanticType::typeParameter(parameter.id)}});
    }
    if (parameter.pack) {
      packs.emplace(parameter.name.lexeme, parameter.id);
    }
  }
}

auto SemanticVisitor::Impl::endTypeParameterScope() -> void {
  typeParameterScopes.pop_back();
  valueParameterScopes.pop_back();
  typePackScopes.pop_back();
  requirementScopes.pop_back();
}

auto SemanticVisitor::Impl::beginRequirementScope(const FunctionInfo *function)
    -> bool {
  if (function == nullptr) {
    requirementScopes.emplace_back();
    return true;
  }
  std::vector<AppliedConceptRequirement> requirements = function->requirements;
  for (AppliedConceptRequirement &requirement : requirements) {
    for (SemanticType &argument : requirement.arguments) {
      argument = substituteType(argument, instanceTypeSubstitution);
    }
  }
  if (instanceAnalysisActive) {
    if (const std::optional<ConstraintFailure> failure =
            firstRequirementFailure(requirements)) {
      requirementScopes.emplace_back();
      if (function->declaration != nullptr) {
        const Token &site =
            function->declaration->requiresClause()
                ? function->declaration->requiresClause()->keyword
                : function->declaration->name();
        reportConstraintFailure(site, *failure);
      }
      return false;
    }
  }
  requirementScopes.emplace_back(std::move(requirements));
  return true;
}

auto SemanticVisitor::Impl::beginRequirementScope(
    const ConstructorInfo *constructor) -> bool {
  if (constructor == nullptr) {
    requirementScopes.emplace_back();
    return true;
  }
  std::vector<AppliedConceptRequirement> requirements =
      constructor->requirements;
  for (AppliedConceptRequirement &requirement : requirements) {
    for (SemanticType &argument : requirement.arguments) {
      argument = substituteType(argument, instanceTypeSubstitution);
    }
  }
  if (instanceAnalysisActive) {
    if (const std::optional<ConstraintFailure> failure =
            firstRequirementFailure(requirements)) {
      requirementScopes.emplace_back();
      if (constructor->declaration != nullptr) {
        const Token &site =
            constructor->declaration->requiresClause()
                ? constructor->declaration->requiresClause()->keyword
                : constructor->declaration->name();
        reportConstraintFailure(site, *failure);
      }
      return false;
    }
  }
  requirementScopes.emplace_back(std::move(requirements));
  return true;
}

auto SemanticVisitor::Impl::endRequirementScope() -> void {
  requirementScopes.pop_back();
}

auto SemanticVisitor::Impl::resolveTypeParameter(const NamePath &name) const
    -> std::optional<SemanticType> {
  if (name.segments.size() != 1) {
    return std::nullopt;
  }
  if (const auto *context = macroContext(name.last());
      context && context->definition) {
    const auto found = context->types.find(name.last().lexeme);
    return found == context->types.end() ? std::nullopt
                                         : std::optional(found->second);
  }
  for (auto scope = typeParameterScopes.rbegin();
       scope != typeParameterScopes.rend(); ++scope) {
    if (const auto found = scope->find(name.last().lexeme);
        found != scope->end()) {
      return found->second;
    }
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::resolveValueParameter(const Token &name) const
    -> std::optional<CompileTimeValue> {
  if (const auto *context = macroContext(name);
      context && context->definition) {
    const auto found = context->values.find(name.lexeme);
    return found == context->values.end() ? std::nullopt
                                          : std::optional(found->second);
  }
  for (auto scope = valueParameterScopes.rbegin();
       scope != valueParameterScopes.rend(); ++scope) {
    if (const auto found = scope->find(name.lexeme); found != scope->end()) {
      return found->second;
    }
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::substituteType(
    const SemanticType &type, const GenericSubstitution &substitution) const
    -> SemanticType {
  SemanticType result = type;
  substituteTypeInPlace(result, substitution);
  return result;
}

void SemanticVisitor::Impl::substituteTypeInPlace(
    SemanticType &result, const GenericSubstitution &substitution) const {
  if (result.isAssociatedTypeProjection()) {
    for (SemanticType &argument : result.arguments) {
      substituteTypeInPlace(argument, substitution);
    }
    result = reduceAssociatedTypeProjection(std::move(result));
    return;
  }
  if (result.kind == SemanticType::TypeParameter ||
      (result.kind == SemanticType::TypePack && !result.concretePack)) {
    const auto found = substitution.types.find(result.genericParameterId);
    if (found != substitution.types.end())
      result = selectExactClassSpecialization(found->second);
    return;
  }

  for (SemanticType &argument : result.arguments) {
    substituteTypeInPlace(argument, substitution);
  }
  if (result.kind == SemanticType::Reference && result.arguments.size() == 1 &&
      result.arguments.front().kind == SemanticType::TypePack &&
      result.arguments.front().concretePack) {
    SemanticType pack = std::move(result.arguments.front());
    for (auto &element : pack.arguments)
      element =
          SemanticType::referenceTo(std::move(element), result.referenceAccess);
    result = std::move(pack);
    return;
  }
  if ((result.kind == SemanticType::Class ||
       result.kind == SemanticType::Enum ||
       result.kind == SemanticType::FunctionSignature) &&
      std::any_of(result.arguments.begin(), result.arguments.end(),
                  [](const SemanticType &argument) {
                    return argument.kind == SemanticType::TypePack &&
                           argument.concretePack;
                  })) {
    std::vector<SemanticType> expanded;
    for (SemanticType &argument : result.arguments) {
      SemanticType::appendExpandedArgument(expanded, std::move(argument));
    }
    result.arguments = std::move(expanded);
  }
  for (CompileTimeValue &argument : result.valueArguments) {
    argument = substituteCompileTimeValue(argument, substitution.values);
  }
  const auto substituteValues = [&](std::vector<CompileTimeValue> &values) {
    for (CompileTimeValue &argument : values) {
      argument = substituteCompileTimeValue(argument, substitution.values);
    }
  };
  result.lambdaContext.transform([&](LambdaEnclosingArguments &context) {
    for (SemanticType &argument : context.classTypes) {
      substituteTypeInPlace(argument, substitution);
    }
    for (SemanticType &argument : context.functionTypes) {
      substituteTypeInPlace(argument, substitution);
    }
    substituteValues(context.classValues);
    substituteValues(context.functionValues);
  });
  if (result.arrayLengthParameterId != 0) {
    const auto found = substitution.values.find(result.arrayLengthParameterId);
    if (found != substitution.values.end() &&
        found->second.kind == CompileTimeValue::UInt64) {
      result.arrayLength = found->second.value;
      result.arrayLengthParameterId = 0;
    } else if (found != substitution.values.end() &&
               found->second.kind == CompileTimeValue::Parameter) {
      result.arrayLengthParameterId = found->second.parameterId;
    }
  }
  selectExactClassSpecializationInPlace(result);
}

auto SemanticVisitor::Impl::substituteType(
    const SemanticType &type, const TypeSubstitution &substitution) const
    -> SemanticType {
  return substituteType(type, GenericSubstitution{.types = substitution});
}

auto SemanticVisitor::Impl::classSubstitution(
    const SemanticType &objectType) const -> GenericSubstitution {
  GenericSubstitution result;
  if (objectType.kind != SemanticType::Class || objectType.classId == 0 ||
      objectType.classId > classes.size()) {
    return result;
  }
  const ClassInfo &owner = classInfo(objectType.classId);
  std::size_t typeIndex = 0;
  std::size_t valueIndex = 0;
  for (const GenericParameterInfo &parameter : owner.genericParameters) {
    if (!parameter.typeArgumentPath.empty()) {
      if (auto type = projectGenericTypeArgument(
              objectType.arguments, parameter.typeArgumentPath, parameter.id,
              parameter.pack)) {
        result.types.emplace(parameter.id, std::move(*type));
      }
    } else if (parameter.pack) {
      std::vector<SemanticType> elements(
          objectType.arguments.begin() + static_cast<std::ptrdiff_t>(typeIndex),
          objectType.arguments.end());
      // A forwarded symbolic pack retains its identity, rather than becoming
      // a concrete one-element list containing another list.
      if (elements.size() == 1 &&
          elements.front().kind == SemanticType::TypePack &&
          !elements.front().concretePack) {
        result.types.emplace(parameter.id, elements.front());
      } else {
        result.types.emplace(
            parameter.id,
            SemanticType::concreteTypePack(parameter.id, std::move(elements)));
      }
      typeIndex = objectType.arguments.size();
    } else if (parameter.value) {
      if (valueIndex < objectType.valueArguments.size()) {
        result.values.emplace(parameter.id,
                              objectType.valueArguments[valueIndex++]);
      }
    } else if (typeIndex < objectType.arguments.size()) {
      result.types.emplace(parameter.id, objectType.arguments[typeIndex++]);
    }
  }
  return result;
}

auto SemanticVisitor::Impl::enumSubstitution(const SemanticType &type) const
    -> GenericSubstitution {
  GenericSubstitution result;
  if (type.kind != SemanticType::Enum || type.enumId == 0 ||
      type.enumId > enums.size()) {
    return result;
  }
  std::size_t typeIndex = 0;
  std::size_t valueIndex = 0;
  for (const auto &parameter : enums[type.enumId - 1].genericParameters) {
    if (parameter.value) {
      if (valueIndex < type.valueArguments.size())
        result.values.emplace(parameter.id, type.valueArguments[valueIndex++]);
    } else if (parameter.pack) {
      if (typeIndex > type.arguments.size())
        return {};
      std::vector<SemanticType> elements(type.arguments.begin() + typeIndex,
                                         type.arguments.end());
      result.types.emplace(parameter.id,
                           elements.size() == 1 && elements.front().kind ==
                                                       SemanticType::TypePack
                               ? elements.front()
                               : SemanticType::concreteTypePack(
                                     parameter.id, std::move(elements)));
      typeIndex = type.arguments.size();
    } else if (typeIndex < type.arguments.size()) {
      result.types.emplace(parameter.id, type.arguments[typeIndex++]);
    }
  }
  return result;
}

auto SemanticVisitor::Impl::enumTypeFor(const SemanticType &type) const
    -> std::optional<EnumTypeInfo> {
  if (type.kind != SemanticType::Enum || type.enumId == 0 ||
      type.enumId > enums.size())
    return std::nullopt;
  const auto *primary = semanticModel.findEnumType(type.enumId);
  if (primary == nullptr)
    return std::nullopt;
  if (primary->genericParameters.empty())
    return type.arguments.empty() && type.valueArguments.empty()
               ? std::optional(*primary)
               : std::nullopt;
  if (enumsAsked && std::ranges::find(*enumsAsked, type) == enumsAsked->end())
    enumsAsked->push_back(type);
  if (catalog.sealed)
    if (auto known = semanticModel.enumTypeFor(type))
      return known;
  const auto count = genericTypeParameterCount(primary->genericParameters);
  const bool pack = !primary->genericParameters.empty() &&
                    primary->genericParameters.back().pack;
  if ((pack ? type.arguments.size() + 1 < count
            : type.arguments.size() != count) ||
      type.valueArguments.size() !=
          genericValueParameterCount(primary->genericParameters))
    return std::nullopt;
  const auto substitution = enumSubstitution(type);
  for (const auto &parameter : primary->genericParameters) {
    if (parameter.value ? !substitution.values.contains(parameter.id)
                        : !substitution.types.contains(parameter.id))
      return std::nullopt;
  }
  EnumTypeInfo result = *primary;
  for (auto &variant : result.enumerators)
    for (auto &payload : variant.payloadTypes)
      payload = substituteType(payload, substitution);
  semanticModel.recordEnumInstanceType(type, result);
  return result;
}

auto SemanticVisitor::Impl::nominalArguments(
    const std::vector<GenericParameterInfo> &parameters,
    const std::vector<TypeRef> &arguments,
    const std::vector<std::string> &fromScope) const
    -> std::optional<ResolvedClassArguments> {
  ResolvedClassArguments result;
  const bool pack = !parameters.empty() && parameters.back().pack;
  const auto required = static_cast<std::size_t>(std::count_if(
      parameters.begin(), parameters.end(), [](const auto &parameter) {
        return !parameter.pack && (parameter.value ? !parameter.defaultValue
                                                   : !parameter.defaultType);
      }));
  if (arguments.size() < required ||
      (!pack && arguments.size() > parameters.size()))
    return std::nullopt;
  GenericSubstitution substitution;
  std::vector<SemanticType> packArguments;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto &parameter = parameters[std::min(index, parameters.size() - 1)];
    if (parameter.value) {
      const auto value = genericValueArgument(arguments[index], &fromScope);
      if (!value)
        return std::nullopt;
      substitution.values.emplace(parameter.id, *value);
    } else {
      auto resolved = typeOf(arguments[index], fromScope);
      if (resolved == SemanticType::Unknown)
        return std::nullopt;
      if (parameter.pack) {
        SemanticType::appendExpandedArgument(packArguments,
                                             std::move(resolved));
      } else {
        substitution.types.emplace(parameter.id, std::move(resolved));
      }
    }
  }
  for (const auto &parameter : parameters) {
    if (parameter.pack)
      continue;
    if (parameter.value) {
      auto found = substitution.values.find(parameter.id);
      if (found == substitution.values.end() && parameter.defaultValue) {
        const auto evaluated = evaluateGenericValueExpression(
            *parameter.defaultValue, substitution);
        if (evaluated.value)
          found =
              substitution.values.emplace(parameter.id, *evaluated.value).first;
      }
      if (found == substitution.values.end())
        return std::nullopt;
      result.values.push_back(found->second);
    } else {
      auto found = substitution.types.find(parameter.id);
      if (found == substitution.types.end() && parameter.defaultType)
        found =
            substitution.types
                .emplace(parameter.id,
                         substituteType(*parameter.defaultType, substitution))
                .first;
      if (found == substitution.types.end())
        return std::nullopt;
      result.types.push_back(found->second);
    }
  }
  result.types.insert(result.types.end(), packArguments.begin(),
                      packArguments.end());
  return result;
}

auto SemanticVisitor::Impl::openClassType(ClassId id) const -> SemanticType {
  const ClassInfo &owner = classInfo(id);
  if (!owner.declaration->genericArgumentPatterns().empty()) {
    std::vector<SemanticType> patterns;
    const GenericSubstitution substitution{.types = instanceTypeSubstitution,
                                           .values = instanceValueSubstitution};
    for (const SemanticType &pattern : owner.genericArgumentPatterns) {
      patterns.push_back(substituteType(pattern, substitution));
    }
    return selectExactClassSpecialization(
        SemanticType::classType(id, std::move(patterns)));
  }
  std::vector<SemanticType> arguments;
  std::vector<CompileTimeValue> valueArguments;
  arguments.reserve(genericTypeParameterCount(owner.genericParameters));
  valueArguments.reserve(genericValueParameterCount(owner.genericParameters));
  for (const GenericParameterInfo &parameter : owner.genericParameters) {
    if (parameter.value) {
      const auto concrete = instanceValueSubstitution.find(parameter.id);
      valueArguments.emplace_back(
          concrete == instanceValueSubstitution.end()
              ? CompileTimeValue::parameter(parameter.id)
              : concrete->second);
      continue;
    }
    const auto concrete = instanceTypeSubstitution.find(parameter.id);
    SemanticType::appendExpandedArgument(
        arguments,
        concrete == instanceTypeSubstitution.end()
            ? (parameter.pack ? SemanticType::typePack(parameter.id)
                              : SemanticType::typeParameter(parameter.id))
            : concrete->second);
  }
  return selectExactClassSpecialization(SemanticType::classType(
      id, std::move(arguments), std::move(valueArguments)));
}

auto SemanticVisitor::Impl::containsOpenTypeParameter(const SemanticType &type)
    -> bool {
  if (type.kind == SemanticType::TypeParameter ||
      type.kind == SemanticType::TypePack) {
    return true;
  }
  return std::any_of(type.arguments.begin(), type.arguments.end(),
                     containsOpenTypeParameter);
}

auto SemanticVisitor::Impl::containsGenericParameter(
    const SemanticType &type, GenericParameterId parameter, bool value)
    -> bool {
  if (!value && type.kind == SemanticType::TypeParameter &&
      type.genericParameterId == parameter) {
    return true;
  }
  if (value && type.kind == SemanticType::Array &&
      type.arrayLengthParameterId == parameter) {
    return true;
  }
  return std::any_of(type.arguments.begin(), type.arguments.end(),
                     [&](const SemanticType &argument) {
                       return containsGenericParameter(argument, parameter,
                                                       value);
                     });
}

auto SemanticVisitor::Impl::resolveRequirements(
    const RequiresClause *clause, const std::vector<std::string> &scope,
    bool validateSyntax) -> std::vector<AppliedConceptRequirement> {
  std::vector<AppliedConceptRequirement> result;
  if (clause == nullptr) {
    return result;
  }

  // A conformance operation inherits its block's checked header. Resolve its
  // requirement facts here without diagnosing the same written header again.
  const bool restated = clause->keyword.generated || !validateSyntax;

  const std::vector<std::string> enclosingNamespace = currentNamespace;
  currentNamespace = scope;
  std::vector<const TypeRef *> argumentsToValidate;
  for (std::size_t applicationIndex = 0;
       applicationIndex < clause->requirements().size(); ++applicationIndex) {
    const ConceptApplication &application =
        clause->requirements()[applicationIndex];
    if (application.predicate) {
      AppliedConceptRequirement requirement{.syntax = &application,
                                            .expression = &clause->expression,
                                            .expressionApplication =
                                                applicationIndex,
                                            .lookupScope = scope};
      for (const auto &argument : application.arguments) {
        argumentsToValidate.push_back(&argument);
        requirement.arguments.push_back(typeOf(argument, scope));
      }
      result.push_back(std::move(requirement));
      continue;
    }
    if (application.memberRequirement) {
      recordMemberRequirementReceiver(
          *application.memberRequirement,
          application.memberRequirement->isExpressionRequirement()
              ? SemanticType::Unknown
              : typeOf(application.memberRequirement->receiver(), scope));
      AppliedConceptRequirement requirement{
          .syntax = &application,
          .expression = &clause->expression,
          .expressionApplication = applicationIndex,
          .trustedMemberAccess = isCompilerTrustedRequester(
              application.memberRequirement->keyword()),
          .lookupScope = scope};
      for (const auto &argument : application.arguments) {
        argumentsToValidate.push_back(&argument);
        requirement.arguments.push_back(typeOf(argument, scope));
      }
      result.push_back(std::move(requirement));
      continue;
    }
    if (reportCompilerPrivatePath(application.name)) {
      continue;
    }
    if (!restated)
      recordQualifiedPathUses(application.name);
    const std::optional<ConceptId> resolved =
        resolveConceptPath(application.name, scope);
    if (!resolved) {
      if (restated) {
        continue;
      }
      const std::optional<ConceptId> global =
          resolveConceptPathGlobally(application.name, scope);
      if (!(global && *global != 0 && *global <= concepts.size() &&
            reportInvisibleDeclaration(
                application.name.last(), pathSpelling(application.name),
                concepts[*global - 1].declaration->name(),
                concepts[*global - 1].sourceUnit))) {
        report(application.name.last(),
               "Unknown concept '" + pathSpelling(application.name) + "'.",
               "GTI-S2049");
        diagnostics.back().missingIncludeName = application.name.last().lexeme;
      }
      continue;
    }

    RegisteredConcept &conceptInfo = concepts[*resolved - 1];
    if (!restated)
      semanticModel.recordOccurrence(
          {.sourceUnit = currentSourceUnit,
           .span = tokenSpan(application.name.last()),
           .kind = SemanticOccurrenceKind::Symbol,
           .symbol = conceptInfo.symbol,
           .roles = OccurrenceRole::Reference | OccurrenceRole::TypeUse,
           .name = application.name.last().lexeme});
    (void)resolveConcept(*resolved, &application.name.last());
    if (conceptInfo.resolution != ConceptResolution::Resolved) {
      continue;
    }
    if (application.arguments.size() !=
        conceptInfo.declaration->typeParameters().size()) {
      if (!restated)
        report(application.name.last(),
               "Concept '" + conceptInfo.qualifiedName + "' requires " +
                   std::to_string(
                       conceptInfo.declaration->typeParameters().size()) +
                   " type argument" +
                   (conceptInfo.declaration->typeParameters().size() == 1
                        ? "."
                        : "s."),
               "GTI-S2049");
      continue;
    }
    if (const Token *lifetime =
            restated ? nullptr
                     : surplusConceptLifetime(application, conceptInfo)) {
      report(*lifetime, surplusConceptLifetimeMessage(*lifetime, conceptInfo),
             "GTI-S2049");
      continue;
    }

    AppliedConceptRequirement requirement{.conceptId = *resolved,
                                          .syntax = &application,
                                          .expression = &clause->expression,
                                          .expressionApplication =
                                              applicationIndex};
    bool valid = true;
    for (const TypeRef &argument : application.arguments) {
      const std::optional<SemanticType> parameter =
          resolveTypeParameter(argument.name);
      const bool plainParameter = parameter && argument.arguments.empty() &&
                                  argument.pointers.empty() &&
                                  !argument.reference &&
                                  argument.arrayExtents.empty();
      if (plainParameter && isActiveTypePack(argument)) {
        if (!restated)
          report(argument.name.last(),
                 "Requires-clause arguments cannot use an unexpanded type "
                 "pack.",
                 "GTI-S2049");
        requirement.arguments.emplace_back(SemanticType::Unknown);
        valid = false;
        continue;
      }
      argumentsToValidate.push_back(&argument);
      const SemanticType type = typeOf(argument, scope);
      if (type == SemanticType::Unknown) {
        requirement.arguments.emplace_back(type);
        valid = false;
        continue;
      }
      requirement.arguments.emplace_back(type);
    }
    if (valid) {
      result.emplace_back(std::move(requirement));
    }
  }
  // Type formation above establishes the complete clause's identities without
  // demanding a compound argument's constraints before their proof exists.
  // Validation consumes the ordinary guaranteed-fact scope: conjunction adds
  // facts, while disjunction retains only facts common to every alternative.
  requirementScopes.push_back(result);
  // Only a dependent application is an assumption for admission. A closed
  // application may make the function nonviable, but cannot assert a false
  // fact into existence while forming another closed argument's type.
  std::erase_if(requirementScopes.back(), [](const auto &requirement) {
    return std::none_of(requirement.arguments.begin(),
                        requirement.arguments.end(), containsOpenTypeParameter);
  });
  // A generated clause is a conformance block's application, restated on
  // each of its operations. validateConformanceTypes validates the block's
  // patterns once, so a restated copy does not report them again.
  for (const TypeRef *argument : argumentsToValidate) {
    if (!restated) {
      validateTypeWithSyntax(*argument);
    }
    recordTypeUse(*argument);
  }
  requirementScopes.pop_back();
  currentNamespace = enclosingNamespace;
  return result;
}

auto SemanticVisitor::Impl::analyzeConcreteClassStaticAssertions(
    const StmtList &members) -> void {
  for (const StmtPtr &member : members) {
    if (const auto *conditional = stmtAs<ConditionalStmt>(member.get())) {
      if (const StmtList *branch = conditional->activeBranch(target)) {
        analyzeConcreteClassStaticAssertions(*branch);
      }
      continue;
    }
    if (const auto *assertion = stmtAs<StaticAssertDecl>(member.get())) {
      assertion->accept(*this);
    }
  }
}

auto SemanticVisitor::Impl::declaresConcreteClassStaticAssertions(
    const StmtList &members) const -> bool {
  return std::any_of(
      members.begin(), members.end(), [&](const StmtPtr &member) {
        if (const auto *conditional = stmtAs<ConditionalStmt>(member.get())) {
          const StmtList *branch = conditional->activeBranch(target);
          return branch != nullptr &&
                 declaresConcreteClassStaticAssertions(*branch);
        }
        return stmtAs<StaticAssertDecl>(member.get()) != nullptr;
      });
}

auto SemanticVisitor::Impl::concreteClassAssertionsFail(
    ClassId classId, const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &values) -> bool {
  const ClassInfo &owner = classInfo(classId);
  if (owner.genericParameters.empty() || owner.declaration == nullptr ||
      !declaresConcreteClassStaticAssertions(owner.declaration->members())) {
    return false;
  }
  if (const std::optional<bool> known =
          knownConcreteClassAssertionOutcome(classId, typeArguments, values))
    return *known;
  // The instance's field analysis reports these assertions; this analysis
  // only learns whether one fails.
  const auto start = static_cast<std::ptrdiff_t>(diagnostics.size());
  const std::uint64_t needsBefore = bodyNeedSerial();
  analyzeConcreteClassStaticAssertions(owner.declaration->members());
  const bool failed =
      std::any_of(diagnostics.begin() + start, diagnostics.end(),
                  [](const SemanticDiagnostic &diagnostic) {
                    return diagnostic.severity == DiagnosticSeverity::Error;
                  });
  diagnostics.erase(diagnostics.begin() + start, diagnostics.end());
  recordConcreteClassAssertionOutcome(classId, typeArguments, values, failed,
                                      needsBefore);
  return failed;
}

auto SemanticVisitor::Impl::knownConcreteClassAssertionOutcome(
    ClassId classId, const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &values) const -> std::optional<bool> {
  if (requestSession.classAssertionOutcomes.empty())
    return std::nullopt;
  const auto found = requestSession.classAssertionOutcomes.find(
      InstanceAnalysisKey{.kind = InstanceAnalysisKind::ClassFieldInitializers,
                          .declaration = classId,
                          .classTypes = typeArguments,
                          .classValues = values});
  if (found == requestSession.classAssertionOutcomes.end())
    return std::nullopt;
  return found->second;
}

auto SemanticVisitor::Impl::recordConcreteClassAssertionOutcome(
    ClassId classId, const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &values, bool failed,
    std::uint64_t needsBefore) -> void {
  // An analysis nested in an open reanalysis of the same instance skips the
  // assertions its enclosing reanalysis owns, so it learns nothing.
  if (requestSession.assertionsOwnedUpChain)
    return;
  // An outcome computed while a needed body was unavailable is an artefact
  // of that, not a fact of the instance.
  if (bodyNeedSerial() != needsBefore)
    return;
  requestSession.classAssertionOutcomes.insert_or_assign(
      InstanceAnalysisKey{.kind = InstanceAnalysisKind::ClassFieldInitializers,
                          .declaration = classId,
                          .classTypes = typeArguments,
                          .classValues = values},
      failed);
}

auto SemanticVisitor::Impl::beginAssertionTracking() -> void {
  requestSession.assertionDiagnostics.clear();
  requestSession.trackedAssertionFailed = false;
  requestSession.assertionTrackingStart = diagnostics.size();
  requestSession.trackAssertionDiagnostics = true;
}

auto SemanticVisitor::Impl::endAssertionTracking(bool ownerRejected) -> void {
  requestSession.trackAssertionDiagnostics = false;
  if (ownerRejected || requestSession.trackedAssertionFailed) {
    diagnostics.erase(
        diagnostics.begin() +
            static_cast<std::ptrdiff_t>(std::min(
                requestSession.assertionTrackingStart, diagnostics.size())),
        diagnostics.end());
    diagnostics.insert(
        diagnostics.end(),
        std::make_move_iterator(requestSession.assertionDiagnostics.begin()),
        std::make_move_iterator(requestSession.assertionDiagnostics.end()));
  }
  requestSession.assertionDiagnostics.clear();
  requestSession.trackedAssertionFailed = false;
}

auto SemanticVisitor::Impl::prepareInstanceAnalysis() -> void {
  diagnostics.clear();
  scopes.clear();
  typeParameterScopes.clear();
  valueParameterScopes.clear();
  typePackScopes.clear();
  requirementScopes.clear();
  currentNamespace.clear();
  currentSourceUnit = 0;
  currentClass.reset();
  instanceTypeSubstitution.clear();
  instanceValueSubstitution.clear();
  instanceClassContextActive = false;
  instanceAnalysisActive = false;
  instanceBaseModel = nullptr;
  currentFunctionDeclaration = nullptr;
  currentConstructorDeclaration = nullptr;
  analyzingFieldInitializer = false;
  analyzingConstructorInitializer = false;
  analyzingDefaultArgument = false;
  analyzingDependentConstantCondition = false;
  constantConditionGenericDependency = false;
  currentDefaultArgumentRoot = nullptr;
  currentDefaultParameterNames.clear();
  analyzingCallCallee = false;
  currentStaticMemberFunction = false;
  allowPackTypeReference = false;
  loanFlow = {};
  bodyFlow = {};
  valueControlFlow.clear();
  semanticModel.clearBorrowDependencies();
  nextPlaceSelectionId = 1;
  contextualInitializerType.reset();
  contextualInitializerExpression = nullptr;
  contextualReturnValue = nullptr;
  contextualOperatorIntegerType.reset();
  contextualCallableResult.reset();
  contextualResultUse.reset();
  currentReceiverMutability = ReceiverMutability::ReadOnly;
  suppressedProjectedPlaceReads.clear();
  constructorDepth = 0;
  destructorDepth = 0;
  functionDepth = 0;
  loopDepth = 0;
  switchDepth = 0;
  lambdaDepth = 0;
  lambdaUncapturedLocals.clear();
  structuredBindingElements.clear();
  currentType = SemanticType::Unknown;
  currentReturnType = SemanticType::Unknown;
}

void SemanticVisitor::Impl::finishInstanceResult(
    const InstanceAnalysisKey &key, SemanticInstanceAnalysis &result) {
  preserveInvalidProgramEffectDiagnostics(key, result);
  if (!lateDemandResultClean || lateDemandFailed || !result.valid())
    return;
  for (const auto &[declaration, info] : result.model.lambdas) {
    const bool specialized = info.specialization != nullptr;
    if ((specialized ? !recordsLambdaSchemes
                     : semanticModel.findLambda(info.id) != nullptr) ||
        !info.type.hasLambdaShape() || containsOpenTypeParameter(info.type))
      continue;
    // A dependent constexpr branch can first introduce its lambda in this
    // instance. Export only the call contract, never AST pointers, capture
    // bindings or a body. The complete type distinguishes enclosing arguments.
    auto &calls = specialized ? requestSession.specializedLambdaCalls
                              : requestSession.instanceLambdaCalls;
    if (!calls)
      calls = std::make_shared<RequestSessionContext::InstanceLambdaCalls>();
    else if (calls.use_count() != 1)
      calls =
          std::make_shared<RequestSessionContext::InstanceLambdaCalls>(*calls);
    std::vector<LambdaCaptureMode> captureModes;
    if (recordsLambdaSchemes)
      for (const LambdaCaptureInfo &capture : info.captures)
        captureModes.push_back(capture.mode);
    // Without the declaration a written lifetime cannot be described later.
    const bool writtenLifetimes =
        !recordsLambdaSchemes || info.declaration == nullptr ||
        writesLifetimes(info.declaration->returnType()) ||
        std::ranges::any_of(info.declaration->parameters(),
                            [](const Parameter &parameter) {
                              return writesLifetimes(parameter.type);
                            });
    calls->insert_or_assign(
        info.type,
        LambdaInfo{.id = info.id,
                   .sites = info.sites,
                   .inferredParameters = info.inferredParameters,
                   .type = info.type,
                   .returnType = info.returnType,
                   .parameterTypes = info.parameterTypes,
                   .capability = info.capability,
                   .returnBorrowOrigin = info.returnBorrowOrigin,
                   .returnBorrowParameter = info.returnBorrowParameter,
                   .returnBorrowAccess = info.returnBorrowAccess,
                   .async = info.async,
                   .returnBorrowParameters = info.returnBorrowParameters,
                   .capturedTextResult = info.capturedTextResult,
                   .captureModes = std::move(captureModes),
                   .writesLifetimes = writtenLifetimes});
  }
}

auto SemanticVisitor::Impl::lambdaCallRecord(const SemanticType &type) const
    -> const LambdaInfo * {
  if (const auto *written = semanticModel.findLambda(type.lambdaId))
    return written;
  if (instanceBaseModel)
    if (const auto *written = instanceBaseModel->findLambda(type.lambdaId))
      return written;
  if (const auto &calls = requestSession.instanceLambdaCalls) {
    const auto found = calls->find(type);
    if (found != calls->end())
      return &found->second;
  }
  return nullptr;
}

auto SemanticVisitor::Impl::lambdaInfoFor(const SemanticType &type) const
    -> std::optional<LambdaInfo> {
  const LambdaInfo *written = lambdaCallRecord(type);
  if (!written)
    return std::nullopt;
  LambdaInfo result = *written;
  if (!type.hasLambdaShape() || written->type == type)
    return result;
  // Another instance's type: the record holds what does not depend on the
  // enclosing arguments, and everything else follows from the type.
  result.type = type;
  result.returnType = *type.lambdaReturnType();
  result.parameterTypes.assign(type.lambdaParameterTypes().begin(),
                               type.lambdaParameterTypes().end());
  const auto captures = type.lambdaCaptureTypes();
  bool capturesText = false;
  for (std::size_t index = 0;
       index < std::min(result.captures.size(), captures.size()); ++index) {
    LambdaCaptureInfo &capture = result.captures[index];
    capture.type = captures[index];
    capture.traits = typeTraits(capture.type);
    capturesText |= capture.type.kind == SemanticType::StringView ||
                    capture.type.kind == SemanticType::CString;
  }
  result.traits = lambdaTraitsForCaptures(captures);
  if (result.async) {
    // The task borrows the closure at the access its body needs, which every
    // instance shares, and this instance's borrowing arguments.
    result.returnBorrowParameters =
        asyncBorrowingParameters(result.parameterTypes);
    return result;
  }
  result.returnBorrowOrigin = BorrowOriginKind::None;
  result.returnBorrowParameter = 0;
  result.returnBorrowAccess = AccessMode::ReadOnly;
  if (result.returnType.kind == SemanticType::Reference &&
      result.declaration != nullptr) {
    const LambdaReturnBorrow borrow =
        lambdaReturnBorrow(*result.declaration, result.returnType,
                           result.parameterTypes, result.ownerClass);
    result.returnBorrowOrigin = borrow.origin;
    result.returnBorrowParameter = borrow.parameter;
    result.returnBorrowAccess = borrow.access;
  }
  // Only the instance that wrote the lambda knows whether its text result is
  // text it captured; assume so elsewhere (L-OWN-02).
  result.capturedTextResult =
      capturesText && (result.returnType.kind == SemanticType::StringView ||
                       result.returnType.kind == SemanticType::CString);
  return result;
}

auto SemanticVisitor::Impl::prepareClassInstanceContext(
    ClassId classId, const std::vector<SemanticType> &typeArguments,
    const std::vector<CompileTimeValue> &valueArguments) -> bool {
  if (classId == 0 || classId > classes.size()) {
    return false;
  }
  const ClassInfo &owner = classInfo(classId);
  const bool pack =
      !owner.genericParameters.empty() && owner.genericParameters.back().pack;
  const std::size_t fixed =
      genericTypeParameterCount(owner.genericParameters) - (pack ? 1 : 0);
  if (!owner.declaration->genericArgumentPatterns().empty()) {
    if (!valueArguments.empty() ||
        !classArgumentPatternsMatch(owner, typeArguments)) {
      report(owner.name,
             "Concrete type arguments do not match the generic class argument "
             "pattern.",
             "GTI-S2023");
      return false;
    }
  } else if (typeArguments.size() < fixed ||
             (!pack && typeArguments.size() != fixed) ||
             valueArguments.size() !=
                 genericValueParameterCount(owner.genericParameters)) {
    return false;
  }
  const GenericSubstitution substitution = classSubstitution(
      SemanticType::classType(classId, typeArguments, valueArguments));
  for (const auto &[id, type] : substitution.types) {
    instanceTypeSubstitution.insert_or_assign(id, type);
  }
  for (const auto &[id, value] : substitution.values) {
    instanceValueSubstitution.insert_or_assign(id, value);
  }
  currentClass = classId;
  currentNamespace = owner.namespaceScope;
  currentSourceUnit = owner.sourceUnit;
  beginTypeParameterScope(owner.genericParameters);
  beginScope();
  const SemanticType concreteClass =
      SemanticType::classType(classId, typeArguments, valueArguments);
  for (const auto &[name, member] : owner.members) {
    scopes.back().emplace(name, substituteSymbol(member.symbol, concreteClass));
  }
  addEnclosingClassStaticMembers(classId);
  instanceClassContextActive = true;
  return true;
}

auto SemanticVisitor::Impl::prepareInstanceContext(
    const FunctionInfo &function,
    const std::vector<SemanticType> &classTypeArguments,
    const std::vector<CompileTimeValue> &classValueArguments,
    const std::vector<SemanticType> &functionTypeArguments,
    const std::vector<CompileTimeValue> &functionValueArguments) -> bool {
  if (function.ownerClass != 0 &&
      !prepareClassInstanceContext(function.ownerClass, classTypeArguments,
                                   classValueArguments)) {
    return false;
  }
  if (function.ownerClass == 0) {
    currentNamespace = function.namespaceScope;
    currentSourceUnit = function.sourceUnit;
  }
  if (function.definition != nullptr)
    currentSourceUnit = sourceUnitFor(function.definition->name());

  const bool functionTypePack = !function.genericParameters.empty() &&
                                function.genericParameters.back().pack;
  const std::size_t fixedTypeCount =
      functionTypePack
          ? genericTypeParameterCount(function.genericParameters) - 1
          : genericTypeParameterCount(function.genericParameters);
  if (functionTypeArguments.size() < fixedTypeCount ||
      (!functionTypePack && functionTypeArguments.size() != fixedTypeCount) ||
      functionValueArguments.size() !=
          genericValueParameterCount(function.genericParameters)) {
    return false;
  }
  std::size_t typeIndex = 0;
  std::size_t valueIndex = 0;
  for (const GenericParameterInfo &parameter : function.genericParameters) {
    if (parameter.pack) {
      continue;
    }
    if (parameter.value) {
      instanceValueSubstitution.insert_or_assign(
          parameter.id, functionValueArguments[valueIndex++]);
    } else {
      instanceTypeSubstitution.insert_or_assign(
          parameter.id, functionTypeArguments[typeIndex++]);
    }
  }
  if (functionTypePack) {
    const GenericParameterInfo &pack = function.genericParameters.back();
    std::vector<SemanticType> elements(
        functionTypeArguments.begin() +
            static_cast<std::ptrdiff_t>(fixedTypeCount),
        functionTypeArguments.end());
    instanceTypeSubstitution.insert_or_assign(
        pack.id, SemanticType::concreteTypePack(pack.id, std::move(elements)));
  }
  return true;
}

auto SemanticVisitor::Impl::finishClassInstanceContext() -> void {
  if (!instanceClassContextActive) {
    return;
  }
  endScope();
  endTypeParameterScope();
  instanceClassContextActive = false;
  currentClass.reset();
}

auto SemanticVisitor::Impl::finishInstanceContext(const FunctionInfo &function)
    -> void {
  if (function.ownerClass != 0) {
    finishClassInstanceContext();
  }
}

auto SemanticVisitor::Impl::substituteSymbol(
    const Symbol &symbol, const SemanticType &objectType) const -> Symbol {
  Symbol result = symbol;
  const GenericSubstitution substitution = classSubstitution(objectType);
  // Registration precedes evaluation of named constexpr array extents. Use
  // the checked declaration binding once its concrete field type is known.
  if (result.type == SemanticType::Unknown && symbol.variableDeclaration &&
      symbol.ownerClass &&
      !symbol.variableDeclaration->type().arrayExtents.empty()) {
    if (const BindingInfo *binding =
            semanticModel.findBinding(*symbol.variableDeclaration))
      result.type = binding->type;
  }
  result.type = substituteType(result.type, substitution);
  for (CallableCandidate &overload : result.overloads.edit()) {
    overload.returnType = substituteType(overload.returnType, substitution);
    for (SemanticType &parameter : overload.parameterTypes) {
      parameter = substituteType(parameter, substitution);
    }
    for (AppliedConceptRequirement &requirement : overload.requirements) {
      for (SemanticType &argument : requirement.arguments) {
        argument = substituteType(argument, substitution);
      }
    }
    overload.compilerPrivate =
        overload.compilerPrivate ||
        semanticModel.isCompilerPrivateType(overload.returnType) ||
        std::any_of(overload.parameterTypes.begin(),
                    overload.parameterTypes.end(),
                    [this](const SemanticType &type) {
                      return semanticModel.isCompilerPrivateType(type);
                    });
    overload.dispatchOwner =
        substituteType(overload.dispatchOwner, substitution);
  }
  if (result.type == SemanticType::Function) {
    result.compilerPrivate =
        !result.overloads.empty() &&
        std::all_of(result.overloads.begin(), result.overloads.end(),
                    [](const CallableCandidate &overload) {
                      return overload.compilerPrivate;
                    });
  } else {
    result.compilerPrivate = result.compilerPrivate ||
                             semanticModel.isCompilerPrivateType(result.type);
  }
  return result;
}

auto SemanticVisitor::Impl::functionSymbol(
    const FunctionDecl &function, const std::vector<std::string> &scope,
    bool method) -> Symbol {
  const std::vector<GenericParameterInfo> &genericParameters =
      genericParametersFor(function);
  CallableDeclaration *registered = catalog.mutableCallable(function);
  beginTypeParameterScope(genericParameters);
  SemanticType declaredReturn =
      typeOf(function.returnType(), function.returnMutability(), scope);
  // Draft RFC 0015: calling `async T f()` yields std::task<T>; the body
  // still returns T (its return statements see the written type).
  if (function.isAsync())
    declaredReturn = asyncTaskType(std::move(declaredReturn));
  CallableCandidate candidate{
      .declarationRecord = registered,
      .declaration = &function,
      .returnType = std::move(declaredReturn),
      .requiredParameterCount = requiredParameterCount(function.parameters()),
      .requirements = resolveRequirements(
          function.requiresClause() ? &*function.requiresClause() : nullptr,
          scope),
      .parameterPack = !function.parameters().empty() &&
                       function.parameters().back().pack.has_value(),
      .receiverMutability = function.receiverMutability()};
  if (registered != nullptr) {
    candidate.id = registered->id;
    candidate.staticMember = registered->staticMember;
    candidate.compilerPrivate = registered->compilerPrivate;
  }
  candidate.parameterTypes.reserve(function.parameters().size());
  for (const Parameter &parameter : function.parameters()) {
    const SemanticType type = typeOf(parameter, scope);
    candidate.parameterTypes.emplace_back(
        parameter.pack && type.kind == SemanticType::TypeParameter
            ? SemanticType::typePack(type.genericParameterId)
            : type);
  }
  candidate.compilerPrivate =
      candidate.compilerPrivate ||
      semanticModel.isCompilerPrivateType(candidate.returnType) ||
      std::any_of(candidate.parameterTypes.begin(),
                  candidate.parameterTypes.end(),
                  [this](const SemanticType &type) {
                    return semanticModel.isCompilerPrivateType(type);
                  });
  // What a method's result borrows depends on its class, which it has yet to
  // be given.
  if (!method)
    applyFunctionReturnBorrowSummary(candidate);
  if (registered != nullptr) {
    registered->returnType = candidate.returnType;
    registered->parameterTypes = candidate.parameterTypes;
    registered->requirements = candidate.requirements;
    registered->compilerPrivate = candidate.compilerPrivate;
    registered->returnBorrowOrigin = candidate.returnBorrowOrigin;
    registered->returnBorrowParameter = candidate.returnBorrowParameter;
    registered->returnBorrowAccess = candidate.returnBorrowAccess;
    registered->returnBorrowPlace = candidate.returnBorrowPlace;
  }
  const bool compilerPrivate = candidate.compilerPrivate;
  Symbol symbol{
      .type = SemanticType::Function,
      .sourceUnit = currentSourceUnit,
      .assignable = false,
      .overloads = {std::move(candidate)},
      .declaration = function.name(),
      .staticMember = registered != nullptr && registered->staticMember,
      .internalLinkage = registered != nullptr && registered->internalLinkage,
      .compilerPrivate = compilerPrivate};
  endTypeParameterScope();
  return symbol;
}

auto SemanticVisitor::Impl::validateFunctionPacks(
    const FunctionDecl &function,
    const std::vector<GenericParameterInfo> &genericParameters) -> void {
  validateParameterPacks(function.parameters(), genericParameters,
                         &function.returnType(),
                         hasExplicitBorrowContract(function));
}

auto SemanticVisitor::Impl::validateParameterPacks(
    std::span<const Parameter> parameters,
    const std::vector<GenericParameterInfo> &genericParameters,
    const TypeRef *returnType, bool explicitResultContract) -> void {
  const GenericParameterInfo *pack = nullptr;
  const bool hasValueParameter = std::any_of(
      genericParameters.begin(), genericParameters.end(),
      [](const GenericParameterInfo &parameter) { return parameter.value; });
  for (std::size_t index = 0; index < genericParameters.size(); ++index) {
    if (!genericParameters[index].pack) {
      continue;
    }
    if (pack != nullptr) {
      report(genericParameters[index].name,
             "A function may declare only one generic type pack.", "GTI-S2023");
    }
    pack = &genericParameters[index];
    if (index + 1 != genericParameters.size()) {
      report(genericParameters[index].name,
             "A generic type pack must be the final generic parameter.",
             "GTI-S2023");
    }
    if (hasValueParameter) {
      report(genericParameters[index].name,
             "Function value generics cannot be combined with a type pack "
             "in the bounded fixed-array inference model.",
             "GTI-S2026");
    }
  }

  const bool functionOwnsPack = pack != nullptr;
  // A method or constructor may expand its enclosing class's type pack.
  if (pack == nullptr && currentClass && !parameters.empty() &&
      parameters.back().pack) {
    const auto parameterIdentity =
        activeTypePackIdentity(parameters.back().type);
    for (const GenericParameterInfo &ownerParameter :
         classInfo(*currentClass).genericParameters) {
      if (ownerParameter.pack && parameterIdentity == ownerParameter.id) {
        pack = &ownerParameter;
        break;
      }
    }
  }

  const auto isBarePack = [&](const TypeRef &syntax) {
    const SemanticType type = typeOf(syntax);
    return pack != nullptr &&
           (type.kind == SemanticType::TypeParameter ||
            type.kind == SemanticType::TypePack) &&
           activeTypePackIdentity(syntax) == pack->id;
  };
  const auto expandsPack = [&](const auto &self, const TypeRef &type) -> bool {
    if (type.qualifiedOwner && self(self, *type.qualifiedOwner)) {
      return true;
    }
    const auto parameter = resolveTypeParameter(type.name);
    if (type.packExpansion && parameter && pack != nullptr &&
        activeTypePackIdentity(type) == pack->id) {
      return true;
    }
    return std::any_of(
        type.arguments.begin(), type.arguments.end(),
        [&](const TypeRef &argument) { return self(self, argument); });
  };

  if (returnType != nullptr && isBarePack(*returnType)) {
    report(returnType->name.last(),
           "A generic type pack cannot be used as a function return type.",
           "GTI-S2023");
  }

  const Parameter *declaredPack = nullptr;
  bool metadataPack = false;
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const Parameter &parameter = parameters[index];
    const SemanticType parameterType = parameterBindingType(parameter);
    if (!parameter.pack) {
      metadataPack = metadataPack || expandsPack(expandsPack, parameter.type);
      if (isBarePack(parameter.type)) {
        report(parameter.type.name.last(),
               "A generic type pack must be expanded as a function "
               "parameter with '...'.",
               "GTI-S2023");
      }
      continue;
    }

    if (declaredPack != nullptr) {
      report(*parameter.pack, "A function may declare only one parameter pack.",
             "GTI-S2023");
    }
    declaredPack = &parameter;
    if (index + 1 != parameters.size()) {
      report(*parameter.pack,
             "A parameter pack must be the final function parameter.",
             "GTI-S2023");
    }
    if (parameter.name.lexeme.empty()) {
      report(*parameter.pack, "A parameter pack requires a name.", "GTI-S2023");
    }
    if (parameter.mutability == Mutability::Mutable &&
        !parameter.type.reference) {
      report(*parameter.pack,
             "Parameter packs are immutable; move individual values only "
             "after a future pack iteration feature exists.",
             "GTI-S2023");
    }
    if (!parameter.type.arrayExtents.empty() ||
        (parameter.type.reference &&
         parameter.type.reference->kind == TokenKind::AND)) {
      report(*parameter.pack,
             "Parameter packs support value, read-only reference, or mutable "
             "reference elements; arrays and forwarding references are not "
             "supported.",
             "GTI-S2023");
    }
    // A result whose signature names its suppliers (a result region or
    // a result region) binds exactly those lanes in each instance; only an
    // elided borrowed result would leave its pack suppliers unstated.
    if (parameter.type.reference && !explicitResultContract) {
      const SemanticType result = returnType ? typeOf(*returnType)
                                  : currentClass
                                      ? SemanticType::classType(*currentClass)
                                      : SemanticType::Void;
      if (result.kind == SemanticType::Reference ||
          result.kind == SemanticType::StringView ||
          result.kind == SemanticType::CString ||
          (!containsOpenTypeParameter(result) && containsBorrowedState(result)))
        report(*parameter.pack,
               "A reference parameter pack requires a result with no borrowed "
               "state; pack elements cannot escape the call.",
               "GTI-S2023");
    }
    if (parameterType.kind == SemanticType::TypePack &&
        parameterType.concretePack) {
      for (const SemanticType &element : parameterType.arguments) {
        if (parameter.type.reference &&
            element.kind == SemanticType::Reference &&
            element.arguments.size() == 1 &&
            element.arguments.front().kind == SemanticType::Reference) {
          report(*parameter.pack,
                 "Reference parameter packs require object type arguments; "
                 "reference collapsing is not supported.",
                 "GTI-S2023");
          break;
        }
        if (element == SemanticType::Void ||
            element.kind == SemanticType::FunctionSignature) {
          report(*parameter.pack,
                 "A parameter pack requires non-void object types or "
                 "references; function signature elements are not supported.",
                 "GTI-S2023");
          break;
        }
      }
    }
    if (pack == nullptr ||
        (parameterType.kind != SemanticType::TypeParameter &&
         parameterType.kind != SemanticType::TypePack) ||
        activeTypePackIdentity(parameter.type) != pack->id) {
      report(*parameter.pack,
             "A parameter pack type must name the function's or enclosing "
             "class's generic type pack.",
             "GTI-S2023");
    }
  }

  if (functionOwnsPack && declaredPack == nullptr &&
      (returnType == nullptr || !metadataPack)) {
    report(pack->name,
           returnType == nullptr
               ? "A generic type pack must be bound by a final parameter pack."
               : "A generic type pack must be bound by a final parameter pack "
                 "or a type-list expansion in a function parameter type.",
           "GTI-S2023");
  } else if (pack == nullptr && declaredPack != nullptr) {
    report(*declaredPack->pack,
           "A parameter pack requires a matching final generic type pack.",
           "GTI-S2023");
  }
}

auto SemanticVisitor::Impl::readableIteratorValue(
    const SemanticType &type) const -> bool {
  if (type == SemanticType::Void || type == SemanticType::Unknown ||
      type.kind == SemanticType::Reference ||
      // These legacy builtin text handles carry expression-specific owner
      // dependencies that their ordinary type traits alone cannot exclude.
      type.kind == SemanticType::StringView ||
      type.kind == SemanticType::CString)
    return false;
  const auto traits = typeTraits(type);
  return traits.copyable && !traits.containsBorrowedState;
}

auto SemanticVisitor::Impl::readableIteratorYield(const FunctionDecl &syntax,
                                                  const SemanticType &type,
                                                  ClassId ownerClass) const
    -> bool {
  if (readableIteratorValue(type))
    return true;
  if (type == SemanticType::Void || type == SemanticType::Unknown ||
      type.kind == SemanticType::Reference ||
      type.kind == SemanticType::StringView ||
      type.kind == SemanticType::CString)
    return false;
  return typeTraits(type).copyable &&
         resultBorrowsOnlyStoredRegions(syntax, ownerClass);
}

auto SemanticVisitor::Impl::validateOperatorDeclaration(
    const FunctionDecl &function, bool methodDeclaration) -> void {
  if (!function.operatorName()) {
    return;
  }

  const OperatorName &name = *function.operatorName();
  const auto fail = [&](std::string message) {
    report(name.keyword, std::move(message), "GTI-S2022");
  };
  if (!methodDeclaration) {
    fail("Operator overloads can only be declared as class or struct "
         "members.");
    return;
  }
  if (function.isStatic()) {
    fail("Operator overloads require an object receiver and cannot be "
         "static.");
  }
  if (!function.genericParameters().empty()) {
    fail("Operator overloads cannot declare method type parameters.");
  }
  if (function.runtimeBinding()) {
    fail("Operator overloads cannot be runtime bindings.");
  }

  const bool comparisonOperator = name.kind == OverloadedOperator::Equal ||
                                  name.kind == OverloadedOperator::NotEqual ||
                                  name.kind == OverloadedOperator::Less ||
                                  name.kind == OverloadedOperator::LessEqual ||
                                  name.kind == OverloadedOperator::Greater ||
                                  name.kind == OverloadedOperator::GreaterEqual;
  const bool mutableShift =
      (name.kind == OverloadedOperator::ShiftLeft ||
       name.kind == OverloadedOperator::ShiftRight) &&
      function.receiverMutability() == ReceiverMutability::Mutable;
  const bool valueOperator =
      isArithmeticOrBitwiseValueOperator(name.kind) && !mutableShift;
  const bool mutationOperator = isCompoundOperator(name.kind) ||
                                name.kind == OverloadedOperator::PreDecrement;
  std::optional<std::size_t> expectedArity = 0;
  switch (name.kind) {
  case OverloadedOperator::Assignment:
  case OverloadedOperator::Multiply:
  case OverloadedOperator::Divide:
  case OverloadedOperator::Remainder:
  case OverloadedOperator::AddAssign:
  case OverloadedOperator::SubtractAssign:
  case OverloadedOperator::MultiplyAssign:
  case OverloadedOperator::DivideAssign:
  case OverloadedOperator::RemainderAssign:
  case OverloadedOperator::BitwiseAnd:
  case OverloadedOperator::BitwiseOr:
  case OverloadedOperator::BitwiseXor:
  case OverloadedOperator::ShiftLeft:
  case OverloadedOperator::ShiftRight:
  case OverloadedOperator::BitwiseAndAssign:
  case OverloadedOperator::BitwiseOrAssign:
  case OverloadedOperator::BitwiseXorAssign:
  case OverloadedOperator::ShiftLeftAssign:
  case OverloadedOperator::ShiftRightAssign:
  case OverloadedOperator::Subscript:
  case OverloadedOperator::Equal:
  case OverloadedOperator::NotEqual:
  case OverloadedOperator::Less:
  case OverloadedOperator::LessEqual:
  case OverloadedOperator::Greater:
  case OverloadedOperator::GreaterEqual:
    expectedArity = 1;
    break;
  case OverloadedOperator::Call:
    expectedArity = std::nullopt;
    break;
  case OverloadedOperator::Plus:
  case OverloadedOperator::Minus:
    if (function.parameters().size() > 1) {
      fail(std::string(operatorSourceSpelling(name.kind)) +
           " expects zero parameters for its unary form or one parameter "
           "for its binary form.");
    }
    expectedArity = std::nullopt;
    break;
  case OverloadedOperator::Dereference:
  case OverloadedOperator::Arrow:
  case OverloadedOperator::PreIncrement:
  case OverloadedOperator::PreDecrement:
  case OverloadedOperator::BitwiseNot:
  case OverloadedOperator::ContextualBool:
  case OverloadedOperator::Conversion:
    break;
  }
  if (name.kind == OverloadedOperator::Conversion &&
      !function.parameters().empty()) {
    fail("A conversion operator takes no parameters; its receiver is the "
         "converted value.");
  } else if (expectedArity && function.parameters().size() != *expectedArity) {
    fail(std::string(operatorSourceSpelling(name.kind)) + " expects " +
         std::to_string(*expectedArity) + " parameter" +
         (*expectedArity == 1 ? "." : "s."));
  }

  const SemanticType returnType =
      typeOf(function.returnType(), function.returnMutability());
  if (function.receiverMutability() == ReceiverMutability::Consuming) {
    if (name.kind != OverloadedOperator::Call && !valueOperator &&
        name.kind != OverloadedOperator::Conversion) {
      fail("A consuming receiver is supported only by value-producing "
           "operators, conversion operators and operator().");
    }
    // A result written in the class's region, `static`, or a region its
    // parameters supply names an external referent, not the consumed shell.
    const auto lifetime = explicitLifetimeResult(
        function, {}, currentClass ? *currentClass : ClassId{0});
    const bool externalResult =
        lifetime.classBinder ||
        lifetime.kind == ExplicitLifetimeResult::Kind::Static ||
        (lifetime.kind == ExplicitLifetimeResult::Kind::Region &&
         !lifetime.parameters.empty());
    if (!externalResult && (returnType.kind == SemanticType::Reference ||
                            containsBorrowedState(returnType))) {
      fail(
          "A consuming operator cannot return borrowed state from its consumed "
          "receiver.");
    }
  }
  if ((comparisonOperator || name.kind == OverloadedOperator::ContextualBool) &&
      returnType != SemanticType::Bool) {
    fail(std::string(operatorSourceSpelling(name.kind)) + " must return bool.");
  }
  if (name.kind == OverloadedOperator::Conversion &&
      returnType != SemanticType::Unknown) {
    // One explicitly requested or implicit-declaration step to exactly this
    // value type. Reference and borrow-carrying results need the stored-borrow
    // provenance a conversion site does not yet record.
    if (returnType == SemanticType::Void) {
      fail("A conversion operator must produce a value, not void.");
    } else if (returnType == SemanticType::Bool) {
      fail("Declare the boolean conversion as 'operator bool()'.");
    } else if (returnType.kind == SemanticType::Reference) {
      fail("A conversion operator must produce a value; reference "
           "conversions are not supported yet.");
    } else if (conversionTargetCarriesBorrow(returnType)) {
      fail("A conversion operator cannot produce borrowed state yet; return "
           "an owned value, or provide a named method returning the view.");
    } else if (currentClass && returnType == openClassType(*currentClass)) {
      fail("A conversion operator cannot target its own class.");
    }
    // Every target shares one member name, so virtual dispatch would need a
    // slot per target that the C++ representation does not yet provide.
    const bool interfaceContract =
        currentClass && classInfo(*currentClass).kind == ClassKind::Interface;
    if (function.isVirtual() || function.isPure() || function.isOverride() ||
        interfaceContract) {
      fail("A conversion operator cannot be virtual yet; declare a virtual "
           "named method, and a conversion operator that calls it.");
    }
  }
  if (name.kind == OverloadedOperator::Dereference &&
      returnType.kind != SemanticType::Reference &&
      (function.receiverMutability() != ReceiverMutability::ReadOnly ||
       !readableIteratorYield(function, returnType,
                              currentClass ? *currentClass : ClassId{0}))) {
    fail("operator* must return a checked reference, or use a read-only "
         "receiver to return an independent copyable value without borrowed "
         "state, or one whose borrowed state names only the class's own "
         "lifetime parameters.");
  }
  if (name.kind == OverloadedOperator::Arrow &&
      returnType.kind != SemanticType::Reference) {
    fail(std::string(operatorSourceSpelling(name.kind)) +
         " must return a checked reference.");
  }
  if (name.kind == OverloadedOperator::Subscript &&
      returnType == SemanticType::Void) {
    fail("operator[] must return a value or checked reference.");
  }
  if (name.kind == OverloadedOperator::PreIncrement &&
      returnType != SemanticType::Void) {
    fail("Prefix operator++ must return void in GTI.");
  }
  if (name.kind == OverloadedOperator::PreIncrement &&
      function.receiverMutability() != ReceiverMutability::Mutable) {
    fail("Prefix operator++ must use a mutable receiver.");
  }
  if (mutableShift && currentClass) {
    if (returnType != SemanticType::referenceTo(openClassType(*currentClass),
                                                AccessMode::Mutable)) {
      fail(std::string(operatorSourceSpelling(name.kind)) +
           " with a mutable receiver must return a mutable reference to its "
           "receiver type.");
    } else {
      const auto &region = function.returnType().referenceLifetime;
      if (region && region->name.kind != TokenKind::THIS &&
          region->name.lexeme != "_")
        fail("A mutable shift result must borrow its receiver. Elide the "
             "result region or use 'this'.");
    }
  }
  if (valueOperator && (returnType == SemanticType::Void ||
                        returnType.kind == SemanticType::Reference ||
                        containsBorrowedState(returnType))) {
    fail(std::string(operatorSourceSpelling(name.kind)) +
         " must return an owned value, not void, a reference, or "
         "receiver-tied borrowed state.");
  }
  if (valueOperator &&
      function.receiverMutability() != ReceiverMutability::ReadOnly &&
      function.receiverMutability() != ReceiverMutability::Consuming) {
    fail(std::string(operatorSourceSpelling(name.kind)) +
         " must use a read-only or consuming receiver because it produces a "
         "value.");
  }
  if (mutationOperator && returnType != SemanticType::Void) {
    fail(std::string(operatorSourceSpelling(name.kind)) +
         " must return void in GTI.");
  }
  if (mutationOperator &&
      function.receiverMutability() != ReceiverMutability::Mutable) {
    fail(std::string(operatorSourceSpelling(name.kind)) +
         " must use a mutable receiver with trailing 'mut'.");
  }
  if (name.kind == OverloadedOperator::Assignment &&
      function.receiverMutability() != ReceiverMutability::Mutable) {
    fail("operator= must use a mutable receiver.");
  }
  if ((comparisonOperator || name.kind == OverloadedOperator::ContextualBool) &&
      function.receiverMutability() != ReceiverMutability::ReadOnly) {
    fail(std::string(operatorSourceSpelling(name.kind)) +
         " must use a read-only receiver.");
  }
}

auto SemanticVisitor::Impl::validateRuntimeBinding(const FunctionDecl &function)
    -> void {
  if (!function.runtimeBinding()) {
    return;
  }

  const RuntimeBinding &binding = *function.runtimeBinding();
  if (!isPreludeUnit(currentSourceUnit)) {
    report(binding.attribute,
           "@runtime is reserved for compiler-owned declarations in the "
           "trusted prelude.",
           "GTI-S2058");
    return;
  }
  const std::string functionName =
      qualifiedName(currentNamespace, function.name().lexeme);
  const auto hasParameters =
      [&](std::initializer_list<SemanticType::Kind> expected) {
        if (function.parameters().size() != expected.size()) {
          return false;
        }
        std::size_t index = 0;
        for (const SemanticType::Kind kind : expected) {
          const Parameter &parameter = function.parameters()[index++];
          if (typeOf(parameter.type).kind != kind ||
              parameter.mutability != Mutability::Immutable) {
            return false;
          }
        }
        return true;
      };
  const bool common = function.genericParameters().empty() && !function.body();
  const bool valid =
      common && ((binding.name == "stdout.write" &&
                  functionName == "gti_internal::runtime::write_stdout" &&
                  typeOf(function.returnType()) == SemanticType::Void &&
                  hasParameters({SemanticType::StringView})) ||
                 (binding.name == "stdin.read_byte" &&
                  functionName == "gti_internal::runtime::read_stdin_byte" &&
                  typeOf(function.returnType()) == SemanticType::Int32 &&
                  hasParameters({})) ||
                 (binding.name == "file.open_read" &&
                  functionName == "gti_internal::runtime::open_file_read" &&
                  typeOf(function.returnType()) == SemanticType::Int64 &&
                  hasParameters({SemanticType::StringView})) ||
                 (binding.name == "file.read_byte" &&
                  functionName == "gti_internal::runtime::read_file_byte" &&
                  typeOf(function.returnType()) == SemanticType::Int32 &&
                  hasParameters({SemanticType::Int64})) ||
                 (binding.name == "file.close" &&
                  functionName == "gti_internal::runtime::close_file" &&
                  typeOf(function.returnType()) == SemanticType::Int32 &&
                  hasParameters({SemanticType::Int64})));
  if (!valid) {
    report(binding.attribute,
           "Invalid declaration for runtime binding '" + binding.name + "'.");
  }
}

auto SemanticVisitor::Impl::isCAbiScalar(const SemanticType &type) -> bool {
  switch (type.kind) {
  case SemanticType::Bool:
  case SemanticType::Int8:
  case SemanticType::Int16:
  case SemanticType::Int32:
  case SemanticType::Int64:
  case SemanticType::UInt8:
  case SemanticType::UInt16:
  case SemanticType::UInt32:
  case SemanticType::UInt64:
  case SemanticType::Float:
  case SemanticType::Double:
    return true;
  default:
    return false;
  }
}

auto SemanticVisitor::Impl::isCAbiRecordType(const SemanticType &type) const
    -> bool {
  if (type.kind != SemanticType::Class) {
    return false;
  }
  const ClassTypeInfo *record = semanticModel.findClassType(type.classId);
  return record != nullptr && record->cAbiRecord && record->cAbiLayout;
}

auto SemanticVisitor::Impl::isCOpaqueHandleType(const SemanticType &type) const
    -> bool {
  if (type.kind != SemanticType::Class) {
    return false;
  }
  const ClassTypeInfo *handle = semanticModel.findClassType(type.classId);
  return handle != nullptr && handle->cOpaqueHandle;
}

auto SemanticVisitor::Impl::isCAbiRawPointer(const SemanticType &type) const
    -> bool {
  return type.kind == SemanticType::RawPointer && type.arguments.size() == 1 &&
         cAbiPointerPointeeAllowed(type.arguments.front());
}

auto SemanticVisitor::Impl::nativeFunctionBoundaryTypeAllowed(
    const SemanticType &type, bool returnPosition) const -> bool {
  if (returnPosition && type == SemanticType::Void) {
    return true;
  }
  if (type == SemanticType::StringView) {
    return !returnPosition;
  }
  if (isCAbiScalar(type) || type == SemanticType::CString) {
    return true;
  }
  if (type.kind == SemanticType::NativeFunction) {
    if (!type.hasNativeFunctionShape()) {
      return false;
    }
    const SemanticType *returnType = type.nativeFunctionReturnType();
    return returnType != nullptr &&
           nativeFunctionBoundaryTypeAllowed(*returnType, true) &&
           std::all_of(type.nativeFunctionParameterTypes().begin(),
                       type.nativeFunctionParameterTypes().end(),
                       [this](const SemanticType &parameter) {
                         return nativeFunctionBoundaryTypeAllowed(parameter,
                                                                  false);
                       });
  }
  if (type.kind == SemanticType::RawPointer && type.arguments.size() == 1) {
    return cAbiPointerPointeeAllowed(type.arguments.front());
  }
  return type.kind == SemanticType::Class && type.classId != 0 &&
         type.classId <= classes.size() && classInfo(type.classId).cAbiRecord;
}

auto SemanticVisitor::Impl::isCAbiNativeFunction(const SemanticType &type) const
    -> bool {
  if (!type.hasNativeFunctionShape()) {
    return false;
  }
  const SemanticType *returnType = type.nativeFunctionReturnType();
  return returnType != nullptr &&
         nativeFunctionBoundaryTypeAllowed(*returnType, true) &&
         std::all_of(type.nativeFunctionParameterTypes().begin(),
                     type.nativeFunctionParameterTypes().end(),
                     [this](const SemanticType &parameter) {
                       return nativeFunctionBoundaryTypeAllowed(parameter,
                                                                false);
                     });
}

auto SemanticVisitor::Impl::validateNativeCArrayAttribute(
    const FunctionDecl &function, const SemanticType &returnType) -> void {
  if (!function.nativeCArray()) {
    return;
  }
  const NativeCArrayAttribute &attribute = *function.nativeCArray();
  const auto fail = [&](const Token &location, std::string message) {
    report(location, std::move(message), "GTI-S2073");
  };
  if (!function.hasCLinkage()) {
    fail(attribute.attribute,
         "[[c_array(count)]] is valid only on an extern \"C\" function "
         "declaration.");
  }
  if (!isCAbiRawPointer(returnType)) {
    fail(attribute.attribute,
         "[[c_array(count)]] requires a returned C ABI pointer or the "
         "admitted recursive raw-pointer type.");
  }

  const FunctionInfo *info = semanticModel.findFunction(function);
  if (info == nullptr || !info->cArrayCountParameter ||
      *info->cArrayCountParameter >= function.parameters().size()) {
    fail(attribute.countParameter,
         "[[c_array(" + attribute.countParameter.lexeme +
             ")]] does not name a parameter of this function.");
    return;
  }
  const std::size_t index = *info->cArrayCountParameter;
  const Parameter &count = function.parameters()[index];
  const SemanticType countType = typeOf(count);
  const bool validCount =
      count.mutability == Mutability::Immutable && !count.pack &&
      !count.type.reference && count.type.arrayExtents.empty() &&
      countType.kind == SemanticType::RawPointer &&
      countType.pointerAccess == AccessMode::Mutable &&
      countType.arguments.size() == 1 && isInteger(countType.arguments.front());
  if (!validCount) {
    fail(attribute.countParameter,
         "[[c_array(count)]] must name an immutable one-level pointer to a "
         "mutable fixed-width integer count.");
    return;
  }

  if (const BindingInfo *binding = semanticModel.findBinding(count);
      binding != nullptr && binding->symbol != 0) {
    semanticModel.recordOccurrence({.sourceUnit = currentSourceUnit,
                                    .span = tokenSpan(attribute.countParameter),
                                    .kind = SemanticOccurrenceKind::Symbol,
                                    .symbol = binding->symbol,
                                    .roles = OccurrenceRole::Reference,
                                    .name = attribute.countParameter.lexeme,
                                    .type = countType});
  }
}

auto SemanticVisitor::Impl::validateNativeLinkNameAttribute(
    const FunctionDecl &function) -> void {
  if (!function.nativeLinkName()) {
    return;
  }
  const NativeLinkNameAttribute &attribute = *function.nativeLinkName();
  if (!function.hasCLinkage()) {
    report(attribute.attribute,
           "[[link_name(\"symbol\")]] is valid only on an extern \"C\" "
           "function declaration.",
           "GTI-S2054");
    return;
  }
  (void)validateNativeCIdentifierSpelling(attribute.name(), attribute.symbol,
                                          "GTI-S2054", "extern C link name",
                                          true, true, true);
}

auto SemanticVisitor::Impl::validateExternCVariable(
    const VariableDecl &variable, const SemanticType &type, SymbolId symbol)
    -> void {
  const auto fail = [&](const Token &where, std::string message) {
    report(where, std::move(message), "GTI-S2054");
  };
  const std::string name = variable.nativeLinkName()
                               ? std::string(variable.nativeLinkName()->name())
                               : variable.name().lexeme;
  const Token &location = variable.nativeLinkName()
                              ? variable.nativeLinkName()->symbol
                              : variable.name();
  (void)validateNativeCIdentifierSpelling(
      name, location, "GTI-S2054", "extern C variable", true, true, true);
  if (functionDepth != 0 || currentClass || variable.isStatic() ||
      variable.isConstexpr() || variable.initializer())
    fail(variable.name(),
         "An extern C variable must be a namespace-scope "
         "declaration without static, constexpr, or an initializer.");
  if (name == "main")
    fail(location,
         "The native symbol main is reserved for the GTI entry point.");
  if (!(isCAbiScalar(type) || isCAbiRawPointer(type) ||
        isCAbiRecordType(type) || isCAbiNativeFunction(type)))
    fail(variable.type().name.last(),
         "Foreign variables require a C ABI scalar, "
         "raw pointer, named native function pointer, or passive C ABI record "
         "type.");
  if (containsBorrowedState(type) || requiresActiveCleanupFor(type))
    fail(variable.name(),
         "Foreign storage cannot carry GTI loans or cleanup obligations.");
  const auto [previous, inserted] =
      requestSession.externCVariables.emplace(name, &variable);
  if (!inserted && previous->second != &variable) {
    Diagnostic diagnostic =
        makeDiagnostic("GTI-S2054", DiagnosticPhase::Semantics, location,
                       "C symbol '" + name + "' is declared more than once.");
    diagnostic.related.push_back(
        {tokenSpan(previous->second->name()), "Previous declaration is here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  if (const auto function = externCSymbols.find(name);
      function != externCSymbols.end()) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2054", DiagnosticPhase::Semantics, location,
        "C symbol '" + name + "' conflicts with a C function declaration.");
    diagnostic.related.push_back(
        {tokenSpan(function->second->name()), "Conflicting function is here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  if (const auto local = rootNativeStorageSymbols.find(name);
      local != rootNativeStorageSymbols.end() && local->second != &variable) {
    Diagnostic diagnostic =
        makeDiagnostic("GTI-S2054", DiagnosticPhase::Semantics, location,
                       "C symbol '" + name +
                           "' conflicts with a root namespace GTI variable.");
    diagnostic.related.push_back(
        {tokenSpan(local->second->name()), "Conflicting storage is here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  semanticModel.recordForeignStorage({.symbol = symbol,
                                      .type = type,
                                      .access = variable.isMutable()
                                                    ? AccessMode::Mutable
                                                    : AccessMode::ReadOnly,
                                      .externalSymbol = name});
}

auto SemanticVisitor::Impl::validateExternCFunction(
    const FunctionDecl &function, bool methodDeclaration,
    const SemanticType &returnType) -> void {
  if (!function.hasCLinkage()) {
    return;
  }

  const auto fail = [&](const Token &location, std::string message) {
    report(location, std::move(message), "GTI-S2054");
  };
  const FunctionInfo *functionInfo = semanticModel.findFunction(function);
  const std::string_view externalSymbol =
      functionInfo == nullptr ? std::string_view(function.name().lexeme)
                              : std::string_view(functionInfo->externalSymbol);
  const Token &externalLocation = function.nativeLinkName()
                                      ? function.nativeLinkName()->symbol
                                      : function.name();
  if (!function.nativeLinkName()) {
    (void)validateNativeCIdentifier(function.name(), "GTI-S2054",
                                    "extern C symbol", true, true, true);
  }
  if (methodDeclaration || currentClass) {
    fail(function.name(),
         "extern \"C\" declarations must be namespace-scope free "
         "functions.");
  }
  if (externalSymbol == "main") {
    fail(externalLocation,
         "The C symbol 'main' is reserved for the GTI entry point.");
  }
  if (function.body() || function.isPure()) {
    fail(function.name(),
         "An extern \"C\" function must be a bodyless declaration.");
  }
  if (!function.genericParameters().empty()) {
    fail(function.name(),
         "extern \"C\" functions cannot declare generic parameters.");
  }
  if (function.runtimeBinding()) {
    fail(function.name(),
         "extern \"C\" declarations cannot also be runtime bindings.");
  }
  if (function.isStatic() || function.isVirtual() || function.isOverride() ||
      function.operatorName() ||
      function.receiverMutability() == ReceiverMutability::Mutable) {
    fail(function.name(),
         "extern \"C\" functions cannot use static, virtual, override, "
         "operator, or receiver qualifiers.");
  }
  if (function.returnMutability() == Mutability::Mutable ||
      function.returnType().reference ||
      (returnType != SemanticType::Void &&
       returnType != SemanticType::CString && !isCAbiScalar(returnType) &&
       !isCAbiRawPointer(returnType) && !isCAbiRecordType(returnType) &&
       !isCAbiNativeFunction(returnType))) {
    fail(function.returnType().name.last(),
         "extern \"C\" return types are limited to void, fixed-width "
         "integer or float scalars, c_string, valid [[c_abi]] records, and "
         "recursive raw pointers to those types, opaque C handles, void, "
         "or an exact named native function type.");
  }

  for (const Parameter &parameter : function.parameters()) {
    if (!parameter.name.lexeme.empty()) {
      (void)validateNativeCIdentifier(parameter.name, "GTI-S2054",
                                      "extern C parameter name", true, false);
    }
    const SemanticType parameterType = typeOf(parameter);
    if (parameter.mutability == Mutability::Mutable || parameter.pack ||
        parameter.type.reference || !parameter.type.arrayExtents.empty() ||
        (!isCAbiScalar(parameterType) &&
         parameterType != SemanticType::StringView &&
         parameterType != SemanticType::CString &&
         !isCAbiRawPointer(parameterType) && !isCAbiRecordType(parameterType) &&
         !isCAbiNativeFunction(parameterType))) {
      const Token &location = parameter.name.lexeme.empty()
                                  ? parameter.type.name.last()
                                  : parameter.name;
      fail(location,
           "extern \"C\" parameters are limited to immutable by-value "
           "fixed-width scalars, valid [[c_abi]] records, std::string_view "
           "counted buffers, c_string NUL-terminated pointers, and "
           "recursive raw pointers to those record or scalar types, opaque "
           "C handles, void, or exact "
           "named native function types.");
    }
  }

  if (const auto variable =
          requestSession.externCVariables.find(std::string(externalSymbol));
      variable != requestSession.externCVariables.end()) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2054", DiagnosticPhase::Semantics, externalLocation,
        "C symbol '" + std::string(externalSymbol) +
            "' conflicts with a C variable declaration.");
    diagnostic.related.push_back(
        {tokenSpan(variable->second->name()), "Conflicting storage is here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
  const auto [previous, inserted] =
      externCSymbols.emplace(std::string(externalSymbol), &function);
  const FunctionInfo *previousInfo =
      inserted ? nullptr : semanticModel.findFunction(*previous->second);
  if (!inserted && previous->second != &function &&
      (functionInfo == nullptr || previousInfo == nullptr ||
       !compatibleExternCFunctions(*previousInfo, *functionInfo))) {
    const bool signatureConflict =
        previousInfo == nullptr || functionInfo == nullptr ||
        previousInfo->returnType != functionInfo->returnType ||
        previousInfo->parameterTypes != functionInfo->parameterTypes;
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2054", DiagnosticPhase::Semantics, externalLocation,
        "C symbol '" + std::string(externalSymbol) +
            (signatureConflict ? "' has conflicting function signatures."
                               : "' has conflicting safety contracts."));
    const Token &previousLocation =
        previous->second->nativeLinkName()
            ? previous->second->nativeLinkName()->symbol
            : previous->second->name();
    diagnostic.related.push_back({tokenSpan(previousLocation),
                                  "Previous C-linkage declaration is here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }

  if (const auto storage =
          rootNativeStorageSymbols.find(std::string(externalSymbol));
      storage != rootNativeStorageSymbols.end()) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2054", DiagnosticPhase::Semantics, externalLocation,
        "C symbol '" + std::string(externalSymbol) +
            "' conflicts with a root namespace GTI variable.");
    diagnostic.related.push_back(
        {tokenSpan(storage->second->name()),
         "Conflicting GTI variable is declared here."});
    diagnostics.emplace_back(std::move(diagnostic));
  }
}

} // namespace lang
