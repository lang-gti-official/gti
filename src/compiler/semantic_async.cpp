// Async functions and prefix `await` (draft RFC 0015).
//
// `async T f(...)` has call type `std::task<T>`; its body returns T. The
// compiler binds two declarations by trusted identity: the prelude class
// `std::task` (capability AsyncTask) and the protocol concept
// `std::awaitable` of the standard unit `std/async`. `await` knows nothing
// about the types that conform: it calls the selected block's
// `await_suspend` and `await_resume` functions as ordinary calls. Frame
// operations are prelude intrinsics; the scheduler is ordinary `std.async`
// source.
#include "semantic_analyzer_impl.h"

#include <algorithm>

namespace lang {

auto SemanticVisitor::Impl::asyncTaskClass() const -> ClassId {
  for (const ClassInfo &candidate : classes)
    if (candidate.compilerCapability == CompilerCapabilityTypeKind::AsyncTask &&
        isPreludeUnit(candidate.sourceUnit))
      return candidate.id;
  return 0;
}

auto SemanticVisitor::Impl::asyncTaskType(SemanticType result) const
    -> SemanticType {
  const ClassId task = asyncTaskClass();
  if (task == 0 || result == SemanticType::Unknown)
    return SemanticType::Unknown;
  return SemanticType::classType(task, {std::move(result)});
}

auto SemanticVisitor::Impl::isAsyncTaskType(const SemanticType &type) const
    -> bool {
  if (type.kind != SemanticType::Class || type.classId == 0 ||
      type.classId > classes.size())
    return false;
  return classInfo(type.classId).compilerCapability ==
         CompilerCapabilityTypeKind::AsyncTask;
}

auto SemanticVisitor::Impl::isAsyncTaskGroupType(const SemanticType &type) const
    -> bool {
  if (type.kind != SemanticType::Class || type.classId == 0 ||
      type.classId > classes.size())
    return false;
  const ClassInfo &owner = classInfo(type.classId);
  if (owner.compilerCapability == CompilerCapabilityTypeKind::AsyncTaskGroup)
    return true;
  // A group is the class that holds the token as its own field.
  for (const FieldInfo &field : owner.fields) {
    if (field.declaration == nullptr)
      continue;
    const auto member = owner.members.find(field.declaration->name().lexeme);
    if (member == owner.members.end())
      continue;
    const SemanticType &fieldType = member->second.symbol.type;
    if (fieldType.kind == SemanticType::Class && fieldType.classId != 0 &&
        fieldType.classId <= classes.size() &&
        classInfo(fieldType.classId).compilerCapability ==
            CompilerCapabilityTypeKind::AsyncTaskGroup)
      return true;
  }
  return false;
}

auto SemanticVisitor::Impl::isMustFinishType(const SemanticType &type) const
    -> bool {
  return isAsyncTaskType(type) || isAsyncTaskGroupType(type);
}

// The unborrowed-argument rule: the value's complete borrow dependency set is
// known and empty. A value whose set is unknown is not proven, so it is
// rejected; a direct call whose result borrows nothing qualifies, and so
// does a local that cannot be reassigned and was initialized by one.
auto SemanticVisitor::Impl::argumentCarriesNoBorrow(const Expr *argument) const
    -> bool {
  const auto ungroup = [&] {
    while (const auto *group = exprAs<Grouping>(argument))
      argument = group->expression().get();
  };
  ungroup();
  if (argument == nullptr)
    return false;
  if (const Expr *alias = semanticModel.findExpressionAlias(*argument)) {
    argument = alias;
    ungroup();
  }
  const ExpressionInfo *info = semanticModel.findExpression(*argument);
  if (info != nullptr && !info->traits.containsBorrowedState &&
      info->type.kind != SemanticType::Reference)
    return true;
  if (const auto complete = completeBorrowDependencySet(argument))
    return complete->dependencies.empty() &&
           complete->possibleAlternatives.empty();
  // A local that cannot be reassigned and never retained a dependency holds
  // only what its initializer gave it, which borrowed nothing.
  if (const auto *variable = exprAs<Variable>(argument)) {
    const Symbol *symbol = resolve(variable->name());
    return symbol != nullptr &&
           symbol->bindingKind == SemanticBindingKind::LocalVariable &&
           !symbol->assignable && !symbol->retainsDependency &&
           !symbol->completeBorrowSet &&
           symbol->variableDeclaration != nullptr &&
           argumentCarriesNoBorrow(
               symbol->variableDeclaration->initializer().get());
  }
  if (const auto *call = exprAs<Call>(argument)) {
    if (const ResolvedCallInfo *resolved = semanticModel.findCall(*call)) {
      // `std::move(local)`: the moved value's own set.
      if (resolved->intrinsic == IntrinsicKind::Move &&
          call->arguments().size() == 1)
        return argumentCarriesNoBorrow(call->arguments().front().get());
      return resolved->returnType.kind != SemanticType::Reference &&
             (resolved->borrowOrigin == BorrowOriginKind::Global ||
              resolved->borrowOrigin == BorrowOriginKind::None) &&
             resolved->borrowArguments.empty() &&
             resolved->borrowFields.empty() &&
             resolved->intrinsic == IntrinsicKind::None;
    }
  }
  return false;
}

// Each argument of an [[unborrowed(...)]] parameter must carry no borrow:
// the callee keeps it past the call (a task group keeps a member running),
// beyond every loan the caller could check.
auto SemanticVisitor::Impl::checkUnborrowedArguments(
    const Call &call, const FunctionInfo &target,
    std::span<const ExprPtr> arguments) -> void {
  const FunctionDecl *declaration = target.declaration;
  if (declaration == nullptr)
    return;
  for (const std::size_t index : declaration->unborrowedParameters()) {
    if (index >= arguments.size() || !arguments[index])
      continue;
    if (argumentCarriesNoBorrow(arguments[index].get()))
      continue;
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::UnborrowedArgumentBorrows,
        expressionToken(arguments[index]), {target.qualifiedName});
    diagnostic.related.push_back(
        {tokenSpan(declaration->parameters()[index].sourceAnchor()),
         "This parameter requires an argument that borrows nothing."});
    diagnostic.hints.emplace_back(
        isAsyncTaskType(semanticModel.typeOf(*arguments[index]))
            ? "A task group member must not borrow: await the task instead, "
              "or spawn a task whose call has no reference or borrowed-state "
              "argument."
            : "Pass a value that holds no reference to other storage.");
    diagnostics.push_back(std::move(diagnostic));
  }
  (void)call;
}

auto SemanticVisitor::Impl::awaitableConcept() const
    -> std::optional<ConceptId> {
  for (std::size_t index = 0; index < concepts.size(); ++index) {
    const RegisteredConcept &conceptInfo = concepts[index];
    if (conceptInfo.protocol && conceptInfo.qualifiedName == "std::awaitable" &&
        isAsyncLibraryUnit(conceptInfo.sourceUnit))
      return index + 1;
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::asyncLibraryVisible() const -> bool {
  const std::optional<ConceptId> awaitable = awaitableConcept();
  return awaitable && concepts[*awaitable - 1].declaration != nullptr &&
         declarationVisible(concepts[*awaitable - 1].sourceUnit,
                            concepts[*awaitable - 1].declaration->name());
}

// Inside the generated entry of `async int main`, `std::async::run` names the
// standard scheduler's declaration, whatever else the program declares or
// this unit can see.
auto SemanticVisitor::Impl::resolveAsyncEntryReference(
    const NamePath &path) const -> const Symbol * {
  if (currentFunctionDeclaration == nullptr ||
      !currentFunctionDeclaration->asyncProgramEntry() ||
      path.segments.size() != 3 || path.last().lexeme != "run")
    return nullptr;
  const auto &symbols = activeNamespaceSymbols();
  const auto found = symbols.find("std::async::run");
  return found != symbols.end() &&
                 found->second.type == SemanticType::Function &&
                 std::all_of(found->second.overloads.begin(),
                             found->second.overloads.end(),
                             [](const CallableCandidate &candidate) {
                               return candidate.record().asyncRun;
                             })
             ? &found->second
             : nullptr;
}

// The boundary of async declarations. Every rejected form is a structural
// shape, not a type: virtual, consuming and operator members, packs and
// linkage-bound forms. `async int main` needs the scheduler its generated
// entry runs it with (RFC 0015 question 11). Reference and
// borrowed-state parameters are admitted, of members too: the call's task
// holds their loans, and a member's task its receiver's, until it is consumed
// (genericReturnBorrowContract).
auto SemanticVisitor::Impl::checkAsyncDeclaration(
    const FunctionDecl &stmt, const FunctionInfo *functionInfo) -> void {
  if (!stmt.asyncKeyword() || instanceAnalysisActive)
    return;
  const Token &site = *stmt.asyncKeyword();
  const auto unsupported = [&](std::string message) {
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::AsyncFormNotSupported, site, {message}));
  };
  if (functionInfo == nullptr)
    return;
  if (functionInfo->ownerClass != 0 || stmt.definitionOwner()) {
    if (functionInfo->virtualMethod || functionInfo->overrideMethod ||
        functionInfo->pureVirtual) {
      unsupported("A virtual member function cannot be async yet.");
      return;
    }
    if (stmt.receiverMutability() == ReceiverMutability::Consuming) {
      unsupported("A consuming ('&&') member function cannot be async yet.");
      return;
    }
    if (stmt.name().lexeme.starts_with("operator")) {
      unsupported("An operator cannot be async yet.");
      return;
    }
  }
  if (functionInfo->entryPoint && !asyncLibraryVisible()) {
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::AwaitNotAwaitable, site,
        {"'async main' needs the task scheduler of the standard module "
         "'std.async', which this unit does not import."});
    diagnostic.hints.emplace_back("Add 'import std.async;' to this unit.");
    diagnostics.push_back(std::move(diagnostic));
    return;
  }
  if (functionInfo->parameterPack) {
    unsupported("Async functions with parameter packs are not supported yet.");
    return;
  }
  if (functionInfo->macroExpansion || stmt.macroKeyword() ||
      functionInfo->testFunction) {
    unsupported("A macro or test function cannot be async.");
    return;
  }
  if (functionInfo->linkage != LanguageLinkage::Gti ||
      !functionInfo->externalSymbol.empty() ||
      functionInfo->threadConfinedCallback) {
    unsupported("An async function cannot have native linkage or be a native "
                "callback.");
    return;
  }
  if (functionInfo->returnType == SemanticType::Unknown) {
    if (asyncTaskClass() == 0)
      unsupported("Async functions need the prelude's 'std::task'.");
    return;
  }
  const SemanticType result = functionInfo->asyncResultType();
  if (holdsTask(result))
    refuseAsyncResult(site, "An async function cannot return '" +
                                typeSpelling(result) +
                                "': a task must be awaited where it starts.");
  else if (holdsOpaqueResultBorrows(result))
    refuseAsyncResult(site, "An async function cannot return '" +
                                typeSpelling(result) +
                                "' yet: awaiting it would not keep what its "
                                "elements borrow.");
}

// RFC 0003 M6: the result of awaiting a task keeps only borrows its type
// names through stored-reference paths (`lendsResult`). A value that holds
// borrows elsewhere, such as a container of borrowing values, would lose
// them at the await, so such a result is rejected until awaits track it.
auto SemanticVisitor::Impl::holdsOpaqueResultBorrows(
    const SemanticType &result) const -> bool {
  return result.kind != SemanticType::Reference &&
         !containsBorrowedState(result) && holdsOpaqueBorrows(result);
}

auto SemanticVisitor::Impl::refuseAsyncResult(const Token &site,
                                              std::string message) -> void {
  Diagnostic diagnostic = makeDiagnostic(DiagnosticId::AsyncResultBorrowed,
                                         site, {std::move(message)});
  diagnostic.hints.emplace_back("Return an owned value.");
  diagnostics.emplace_back(std::move(diagnostic));
}

// Whether a value of this type owns a task.
auto SemanticVisitor::Impl::holdsTask(const SemanticType &type,
                                      std::size_t depth) const -> bool {
  if (isAsyncTaskType(type))
    return true;
  if (depth > 8 || type.kind == SemanticType::Reference ||
      !containsBorrowedState(type))
    return false;
  const auto held = [&](const SemanticType &candidate) {
    return holdsTask(candidate, depth + 1);
  };
  const ClassInfo *owner =
      type.kind == SemanticType::Class ? classInfo(type) : nullptr;
  if (owner == nullptr)
    return std::any_of(type.arguments.begin(), type.arguments.end(), held);
  const auto substitution = classSubstitution(type);
  for (const FieldInfo &field : owner->fields) {
    const auto member =
        field.declaration == nullptr
            ? owner->members.end()
            : owner->members.find(field.declaration->name().lexeme);
    if (member != owner->members.end() && !member->second.symbol.staticMember &&
        held(substituteType(member->second.symbol.type, substitution)))
      return true;
  }
  return false;
}

auto SemanticVisitor::Impl::insideAsyncBody() const -> bool {
  if (lambdaDepth != 0)
    return currentLambdaReturn && currentLambdaReturn->declaration != nullptr &&
           currentLambdaReturn->declaration->isAsync();
  return currentFunctionDeclaration != nullptr &&
         currentFunctionDeclaration->isAsync();
}

auto SemanticVisitor::Impl::checkAsyncLambda(const Lambda &lambda,
                                             const SemanticType &result)
    -> void {
  const Token &site = *lambda.asyncKeyword();
  if (result.kind == SemanticType::Reference ||
      result.kind == SemanticType::StringView ||
      result.kind == SemanticType::CString || containsBorrowedState(result))
    refuseAsyncResult(site, "An async lambda cannot return '" +
                                typeSpelling(result) +
                                "' yet: its result "
                                "cannot hold a borrow. Use a function.");
  else if (holdsOpaqueResultBorrows(result))
    refuseAsyncResult(site, "An async lambda cannot return '" +
                                typeSpelling(result) +
                                "' yet: awaiting it would not keep what its "
                                "elements borrow.");
  if (instanceAnalysisActive)
    return;
  const auto unsupported = [&](std::string message) {
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::AsyncFormNotSupported, site, {message}));
  };
  if (!lambda.parameters().empty() && lambda.parameters().back().pack)
    unsupported("Async lambdas with parameter packs are not supported yet.");
  else if (asyncTaskClass() == 0)
    unsupported("Async lambdas need the prelude's 'std::task'.");
}

// Whether a task may borrow what an argument of this type borrows. Text by
// value may have an owner that its type does not show.
auto SemanticVisitor::Impl::suppliesTask(const SemanticType &type) const
    -> bool {
  return type.kind == SemanticType::Reference || containsBorrowedState(type) ||
         holdsText(type);
}

// A call's task holds only what this call's arguments lend: text that nobody
// owns, such as a literal, lends nothing.
auto SemanticVisitor::Impl::narrowTaskSuppliers(
    const Call &call, ResolvedCallInfo &resolved) const -> void {
  const std::size_t count = resolvedCallArgumentCount(call, &resolved);
  const auto lends = [&](std::size_t position) {
    const ExprPtr *argument =
        position < count ? resolvedCallArgument(call, &resolved, position)
                         : nullptr;
    // A position past the parameters (a receiver or pack) keeps its loan.
    if (position >= resolved.parameterTypes.size())
      return true;
    const SemanticType &type = resolved.parameterTypes[position];
    if (argument == nullptr || *argument == nullptr ||
        type.kind == SemanticType::Reference || containsBorrowedState(type))
      return true;
    if (type.kind != SemanticType::Class)
      return !ownerlessTextOrigin(argument->get());
    const ExpressionInfo *info = semanticModel.findExpression(**argument);
    return info == nullptr || info->traits.containsBorrowedState;
  };
  std::vector<std::size_t> suppliers = resolved.borrowArguments;
  if (resolved.borrowOrigin == BorrowOriginKind::Argument && suppliers.empty())
    suppliers.push_back(resolved.borrowArgument);
  std::erase_if(suppliers,
                [&](std::size_t position) { return !lends(position); });
  if (resolved.borrowOrigin == BorrowOriginKind::Argument) {
    resolved.borrowArgument = suppliers.empty() ? 0 : suppliers.front();
    if (suppliers.empty())
      resolved.borrowOrigin = BorrowOriginKind::Global;
    if (suppliers.size() < 2)
      suppliers.clear();
  }
  resolved.borrowArguments = std::move(suppliers);
}

// A lambda that captured text by value keeps no trace of the text's owner, so
// no task that outlives the statement may own it.
auto SemanticVisitor::Impl::checkTaskLambdaArguments(const Call &call) -> void {
  if (immediateTaskCalls.contains(&call))
    return;
  for (const ExprPtr &argument : call.arguments()) {
    const SemanticType type = semanticModel.typeOf(*argument);
    const auto captures = type.lambdaCaptureTypes();
    if (std::none_of(captures.begin(), captures.end(),
                     [&](const SemanticType &capture) {
                       return lambdaHoldsText(capture);
                     }))
      continue;
    report(expressionToken(argument),
           "A task that is kept cannot hold this lambda, which captures text "
           "that it may not own.",
           "GTI-S2045");
    diagnostics.back().hints.emplace_back(
        "Capture an owning std::string, or await the call where it is "
        "written.");
  }
}

auto SemanticVisitor::Impl::lambdaHoldsText(const SemanticType &capture) const
    -> bool {
  const auto captures = capture.lambdaCaptureTypes();
  return holdsText(capture) || std::any_of(captures.begin(), captures.end(),
                                           [&](const SemanticType &nested) {
                                             return lambdaHoldsText(nested);
                                           });
}

// Whether an object of this type stores, at any depth, a lambda that captured
// text by value.
auto SemanticVisitor::Impl::storesTextLambda(const SemanticType &type,
                                             std::size_t depth) const -> bool {
  if (type.kind == SemanticType::Lambda) {
    const auto captures = type.lambdaCaptureTypes();
    return std::any_of(
        captures.begin(), captures.end(), [&](const SemanticType &capture) {
          return lambdaHoldsText(capture) ||
                 (depth < 8 && storesTextLambda(capture, depth + 1));
        });
  }
  const ClassInfo *owner =
      type.kind == SemanticType::Class ? classInfo(type) : nullptr;
  return owner != nullptr && depth < 8 &&
         std::any_of(
             owner->fields.begin(), owner->fields.end(),
             [&](const FieldInfo &field) {
               const auto member =
                   field.declaration == nullptr
                       ? owner->members.end()
                       : owner->members.find(field.declaration->name().lexeme);
               return member != owner->members.end() &&
                      storesTextLambda(
                          substituteType(member->second.symbol.type,
                                         classSubstitution(type)),
                          depth + 1);
             });
}

// Whether an object of this type stores, at any depth, a lambda whose captures
// keep text in any form, also as the payload of an enum.
auto SemanticVisitor::Impl::storesCapturedText(const SemanticType &type,
                                               std::size_t depth) const
    -> bool {
  if (type.kind == SemanticType::Lambda) {
    const auto captures = type.lambdaCaptureTypes();
    return std::ranges::any_of(captures, [&](const SemanticType &capture) {
      return (capture.kind != SemanticType::Lambda &&
              mayRetainText(capture, TextStorageCheck::StoredValue)) ||
             (depth < 8 && storesCapturedText(capture, depth + 1));
    });
  }
  const ClassInfo *owner =
      type.kind == SemanticType::Class ? classInfo(type) : nullptr;
  return owner != nullptr && depth < 8 &&
         std::ranges::any_of(
             owner->fields,
             [&](const FieldInfo &field) {
               const auto member =
                   field.declaration == nullptr
                       ? owner->members.end()
                       : owner->members.find(field.declaration->name().lexeme);
               return member != owner->members.end() &&
                      storesCapturedText(
                          substituteType(member->second.symbol.type,
                                         classSubstitution(type)),
                          depth + 1);
             });
}

// Whether something stored in an object of this type may keep, behind a raw
// pointer, a value of a generic argument that borrows. Its fields don't show
// it. The object's own arguments are the caller's to judge (depth 0).
auto SemanticVisitor::Impl::mayHideBorrowedArgument(const SemanticType &type,
                                                    std::size_t depth) const
    -> bool {
  if (type.kind == SemanticType::Lambda) {
    const auto captures = type.lambdaCaptureTypes();
    return depth < 8 &&
           std::ranges::any_of(
               captures,
               [&](const auto &capture) {
                 return mayHideBorrowedArgument(capture, depth + 1);
               });
  }
  if (type.kind == SemanticType::Array && type.arguments.size() == 1)
    return depth < 8 &&
           mayHideBorrowedArgument(type.arguments.front(), depth + 1);
  if (type.kind != SemanticType::Class || classInfo(type) == nullptr)
    return false;
  const bool borrows =
      std::ranges::any_of(type.arguments, [&](const SemanticType &argument) {
        return argument.kind == SemanticType::Reference ||
               containsBorrowedState(argument) ||
               mayRetainText(argument, TextStorageCheck::StoredValue);
      });
  bool pointer = false;
  std::vector<SemanticType> fields;
  for (std::optional<SemanticType> current = type; current;) {
    const ClassInfo *owner = classInfo(*current);
    if (owner == nullptr)
      break;
    for (const FieldInfo &field : owner->fields) {
      const auto member =
          field.declaration == nullptr
              ? owner->members.end()
              : owner->members.find(field.declaration->name().lexeme);
      if (member == owner->members.end())
        continue;
      auto held = substituteType(member->second.symbol.type,
                                 classSubstitution(*current));
      const SemanticType *element = &held;
      while (element->kind == SemanticType::Array &&
             element->arguments.size() == 1)
        element = &element->arguments.front();
      pointer = pointer || element->kind == SemanticType::RawPointer;
      fields.push_back(std::move(held));
    }
    const auto *base = concreteBase(*owner);
    current = base == nullptr ? std::nullopt
                              : std::optional(substituteType(
                                    base->type, classSubstitution(*current)));
  }
  return (depth != 0 && borrows && pointer) ||
         (depth < 8 && std::ranges::any_of(
                           fields,
                           [&](const SemanticType &field) {
                             return mayHideBorrowedArgument(field, depth + 1);
                           }));
}

auto SemanticVisitor::Impl::asyncBorrowingParameters(
    std::span<const SemanticType> parameterTypes) const
    -> std::vector<std::size_t> {
  std::vector<std::size_t> suppliers;
  for (std::size_t index = 0; index < parameterTypes.size(); ++index)
    if (suppliesTask(parameterTypes[index]))
      suppliers.push_back(index);
  return suppliers;
}

// The parameters of the async lambda that `callee` writes in place or moves
// out of a local, and so leaves to the call alone.
auto SemanticVisitor::Impl::consumedAsyncLambda(const ExprPtr &callee) const
    -> std::optional<std::span<const Parameter>> {
  const Expr *written = callee.get();
  while (const auto *group = exprAs<Grouping>(written))
    written = group->expression().get();
  if (const auto *lambda = exprAs<Lambda>(written))
    return lambda->isAsync()
               ? std::optional(std::span<const Parameter>(lambda->parameters()))
               : std::nullopt;
  const auto *move = exprAs<Call>(written);
  if (move == nullptr || move->arguments().size() != 1)
    return std::nullopt;
  const auto intrinsic = intrinsicCandidate(move->callee());
  const auto *variable = exprAs<Variable>(move->arguments().front().get());
  if (!intrinsic || intrinsic->record().intrinsic != IntrinsicKind::Move ||
      variable == nullptr)
    return std::nullopt;
  const Symbol *symbol = resolve(variable->name());
  if (symbol == nullptr || symbol->type.kind != SemanticType::Lambda)
    return std::nullopt;
  const LambdaInfo *lambda = semanticModel.findLambda(symbol->type.lambdaId);
  if (lambda == nullptr && instanceBaseModel != nullptr)
    lambda = instanceBaseModel->findLambda(symbol->type.lambdaId);
  return lambda != nullptr && lambda->async && lambda->declaration != nullptr
             ? std::optional(std::span<const Parameter>(
                   lambda->declaration->parameters()))
             : std::nullopt;
}

// Whether `argument` is a number literal that `type` names a type for.
[[nodiscard]] static bool numberTyped(const Expr &argument,
                                      const TypeRef &type) {
  const Expr *number = &argument;
  if (const auto *negated = exprAs<Unary>(number);
      negated != nullptr && negated->oper().kind == TokenKind::MINUS)
    number = negated->right().get();
  const auto *literal = exprAs<LiteralExpr>(number);
  if (literal == nullptr || type.name.segments.size() != 1 ||
      !type.pointers.empty() || !type.arrayExtents.empty() ||
      type.isNativeFunction() || type.isFunctionSignature())
    return false;
  switch (type.name.last().kind) {
  case TokenKind::INT:
  case TokenKind::INT8:
  case TokenKind::INT16:
  case TokenKind::INT32:
  case TokenKind::INT64:
  case TokenKind::UINT:
  case TokenKind::UINT8:
  case TokenKind::UINT16:
  case TokenKind::UINT32:
  case TokenKind::UINT64:
    return literal->token().kind == TokenKind::INT_LITERAL;
  case TokenKind::FLOAT:
  case TokenKind::DOUBLE:
    return literal->token().kind == TokenKind::FLOAT_LITERAL;
  default:
    return false;
  }
}

// A kept task of such a call has nobody else to hold its closure, so it holds
// the closure itself: the call is `std::async::call(closure, arguments...)`,
// whose frame owns both. An argument that the task must borrow is not owned,
// so its call is not this one.
auto SemanticVisitor::Impl::analyzeOwnedAsyncCall(const Call &expr) -> bool {
  constexpr std::size_t arityLimit = 3;
  if (immediateTaskCalls.contains(&expr) || !expr.typeArguments().empty() ||
      expr.arguments().size() > arityLimit || !asyncLibraryVisible())
    return false;
  const auto parameters = consumedAsyncLambda(expr.callee());
  if (!parameters || parameters->size() != expr.arguments().size() ||
      std::any_of(parameters->begin(), parameters->end(),
                  [](const Parameter &parameter) {
                    return parameter.pack ||
                           parameter.type.reference.has_value();
                  }))
    return false;
  const Token &anchor = expr.paren();
  const auto generated = [&](std::string lexeme) {
    return Token(TokenKind::IDENTIFIER, std::move(lexeme), std::monostate{},
                 anchor.position, anchor.line, anchor.source, false, true);
  };
  ExprList arguments;
  arguments.push_back(cloneExpr(*expr.callee()));
  for (std::size_t index = 0; index < expr.arguments().size(); ++index) {
    ExprPtr argument = cloneExpr(*expr.arguments()[index]);
    // A literal takes its parameter's type.
    if (const TypeRef &type = (*parameters)[index].type;
        numberTyped(*argument, type))
      argument =
          std::make_unique<Conversion>(type, anchor, std::move(argument));
    arguments.push_back(std::move(argument));
  }
  auto call = std::make_shared<Call>(
      std::make_unique<QualifiedName>(NamePath(std::vector<Token>{
          generated("std"), generated("async"), generated("call")})),
      std::vector<TypeRef>{}, anchor, std::move(arguments));
  synthesizedExpressions.push_back(call);
  const Expr &alias = semanticModel.recordExpressionAlias(expr, call);
  currentType = analyze(alias);
  if (const auto *info = semanticModel.findExpression(alias))
    semanticModel.record(expr, *info);
  if (const auto *dependencies = semanticModel.findBorrowDependencySet(alias))
    semanticModel.recordBorrowDependencySet(expr, *dependencies);
  return true;
}

// A function without a GTI body keeps the contract of an ordinary borrowing
// result; so does a result written with a region.
auto SemanticVisitor::Impl::relaysTask(const FunctionInfo &function) const
    -> bool {
  const FunctionDecl *syntax = function.declaration;
  const FunctionDecl *body = function.bodyDeclaration();
  return syntax != nullptr && body != nullptr &&
         (body->body() != nullptr || dispatchesTask(function)) &&
         !function.isAsync && isAsyncTaskType(function.returnType) &&
         function.intrinsic == IntrinsicKind::None &&
         function.linkage == LanguageLinkage::Gti &&
         function.externalSymbol.empty() && !function.macroExpansion &&
         !syntax->isMacro() && !hasExplicitBorrowContract(*syntax) &&
         !syntax->returnType().reference &&
         syntax->returnType().lifetimeArguments.empty();
}

auto SemanticVisitor::Impl::dispatchesTask(const FunctionInfo &function)
    -> bool {
  return function.virtualMethod || function.overrideMethod ||
         function.pureVirtual;
}

auto SemanticVisitor::Impl::dispatchedTaskResult(
    const FunctionDecl &syntax, const SemanticType &returnType) const -> bool {
  if (syntax.isAsync() || !isAsyncTaskType(returnType) ||
      syntax.returnType().reference || hasExplicitBorrowContract(syntax))
    return false;
  const FunctionInfo *function = semanticModel.findFunction(syntax);
  if (function == nullptr && instanceBaseModel != nullptr)
    function = instanceBaseModel->findFunction(syntax);
  return function != nullptr && dispatchesTask(*function) &&
         function->returnType.kind == SemanticType::TypeParameter;
}

auto SemanticVisitor::Impl::taskRelay(const FunctionDecl &syntax) const
    -> const FunctionInfo * {
  const FunctionInfo *function = semanticModel.findFunction(syntax);
  if (function == nullptr && instanceBaseModel != nullptr)
    function = instanceBaseModel->findFunction(syntax);
  return function != nullptr && relaysTask(*function) ? function : nullptr;
}

// Which inputs the task of a synchronous function may borrow: those its
// returned expressions reach. It only has to cover them. MIR checks every
// returned task's loans against the contract made of these inputs, so a
// missing one rejects the body rather than releasing the input.
auto SemanticVisitor::Impl::returnedTaskInputs(
    const FunctionInfo &function) const -> FunctionInfo::TaskInputs {
  FunctionInfo::TaskInputs inputs;
  const FunctionDecl &body = *function.bodyDeclaration();
  std::vector<const ExprPtr *> returns;
  std::vector<const VariableDecl *> locals;
  collectBorrowReturnExpressions(body.body().get(), returns, &locals);
  std::unordered_map<SymbolId, std::size_t> parameters;
  for (std::size_t index = 0; index < body.parameters().size(); ++index)
    if (const BindingInfo *binding =
            semanticModel.findBinding(body.parameters()[index]))
      parameters.emplace(binding->symbol, index);
  std::unordered_map<SymbolId, const VariableDecl *> variables;
  for (const VariableDecl *local : locals)
    if (const BindingInfo *binding = semanticModel.findBinding(*local))
      variables.emplace(binding->symbol, local);

  std::unordered_set<std::size_t> reached;
  const auto everything = [&] {
    inputs.receiver = true;
    for (std::size_t index = 0; index < body.parameters().size(); ++index)
      reached.insert(index);
  };
  std::unordered_set<const Expr *> visited;
  std::vector<const Expr *> pending;
  for (const ExprPtr *returned : returns)
    pending.push_back(returned == nullptr ? nullptr : returned->get());
  while (!pending.empty()) {
    const Expr *expression = pending.back();
    pending.pop_back();
    if (expression == nullptr) {
      everything();
      break;
    }
    if (!visited.insert(expression).second)
      continue;
    if (const Expr *alias = semanticModel.findExpressionAlias(*expression)) {
      pending.push_back(alias);
      continue;
    }
    if (const auto *group = exprAs<Grouping>(expression)) {
      pending.push_back(group->expression().get());
    } else if (const auto *index = exprAs<Index>(expression)) {
      pending.push_back(index->object().get());
    } else if (const auto *field = exprAs<Get>(expression)) {
      pending.push_back(field->object().get());
    } else if (const auto *choice = exprAs<ConditionalExpr>(expression)) {
      pending.push_back(choice->thenExpression().get());
      pending.push_back(choice->elseExpression().get());
    } else if (const auto *list = exprAs<DirectInitializer>(expression)) {
      for (const ExprPtr &argument : list->arguments())
        pending.push_back(argument.get());
    } else if (exprAs<This>(expression) != nullptr) {
      inputs.receiver = true;
    } else if (exprAs<LiteralExpr>(expression) != nullptr) {
      continue;
    } else if (exprAs<Variable>(expression) != nullptr ||
               exprAs<QualifiedName>(expression) != nullptr) {
      const SymbolId symbol = semanticModel.findResolvedSymbol(*expression);
      if (const auto parameter = parameters.find(symbol);
          parameter != parameters.end()) {
        reached.insert(parameter->second);
        continue;
      }
      if (const auto local = variables.find(symbol); local != variables.end()) {
        const BindingInfo *binding = semanticModel.findBinding(*local->second);
        // An immutable local holds what initialized it. One that can be
        // replaced may hold a loan of anything in scope, unless its type
        // holds none.
        if (local->second->initializer() && !local->second->isMutable())
          pending.push_back(local->second->initializer().get());
        else if (binding == nullptr ||
                 binding->type.kind == SemanticType::Reference ||
                 containsOpenTypeParameter(binding->type) ||
                 containsBorrowedState(binding->type))
          everything();
        continue;
      }
      const SymbolRecord *record =
          symbol == 0 ? nullptr : semanticModel.database().findSymbol(symbol);
      if (record != nullptr && record->kind == SymbolKind::Field &&
          !record->staticMember)
        inputs.receiver = true;
      else if (record == nullptr ||
               (record->kind != SymbolKind::GlobalVariable &&
                record->kind != SymbolKind::Field &&
                record->kind != SymbolKind::Function &&
                record->kind != SymbolKind::Enumerator))
        everything();
    } else if (const auto *call = exprAs<Call>(expression)) {
      const ResolvedCallInfo *resolved = borrowingCall(*call);
      const auto receiver = [&]() -> const Expr * {
        const auto *member = exprAs<Get>(call->callee().get());
        return member == nullptr ? nullptr : member->object().get();
      };
      if (resolved != nullptr && resolved->intrinsic == IntrinsicKind::Move &&
          call->arguments().size() == 1) {
        pending.push_back(call->arguments().front().get());
        continue;
      }
      const std::size_t count =
          resolved == nullptr ? 0 : resolvedCallArgumentCount(*call, resolved);
      if (resolved != nullptr && !resolved->provisionalRequirement &&
          resolved->borrowFields.empty() &&
          resolved->borrowOrigin != BorrowOriginKind::None) {
        std::vector<std::size_t> suppliers = resolved->borrowArguments;
        if (resolved->borrowOrigin == BorrowOriginKind::Receiver) {
          if (receiver() != nullptr)
            pending.push_back(receiver());
          else // `f(x)` for `this.f(x)`, or a call operator's object.
            everything();
        } else if (resolved->borrowOrigin == BorrowOriginKind::Argument &&
                   suppliers.empty()) {
          suppliers.push_back(resolved->borrowArgument);
        }
        // An open argument may become a borrow in an instance.
        for (std::size_t index = 0; index < count; ++index)
          if (std::find(suppliers.begin(), suppliers.end(), index) ==
                  suppliers.end() &&
              (index >= resolved->parameterTypes.size() ||
               containsOpenTypeParameter(resolved->parameterTypes[index])))
            suppliers.push_back(index);
        for (const std::size_t supplier : suppliers)
          pending.push_back(
              supplier < count
                  ? resolvedCallArgument(*call, resolved, supplier)->get()
                  : nullptr);
        continue;
      }
      // A construction, a generic callable or another call without a
      // contract: whatever it is given.
      if (const ExpressionInfo *info = semanticModel.findExpression(*call);
          info != nullptr && info->type.kind != SemanticType::Reference &&
          info->type != SemanticType::Unknown &&
          info->category != ValueCategory::Place &&
          !containsOpenTypeParameter(info->type) &&
          !info->traits.containsBorrowedState &&
          !containsBorrowedState(info->type))
        continue;
      for (const ExprPtr &argument : call->arguments())
        pending.push_back(argument.get());
      pending.push_back(receiver() != nullptr ? receiver()
                                              : call->callee().get());
    } else {
      everything();
    }
  }
  inputs.parameters.assign(reached.begin(), reached.end());
  std::sort(inputs.parameters.begin(), inputs.parameters.end());
  return inputs;
}

auto SemanticVisitor::Impl::recordTaskInputs(const FunctionDecl &syntax)
    -> void {
  if (instanceAnalysisActive)
    return;
  const FunctionInfo *function = semanticModel.findFunction(syntax);
  // An override may tie its task to other inputs than the function it
  // overrides, and an operator's call does not wait for its body.
  if (function == nullptr || !relaysTask(*function) ||
      dispatchesTask(*function) || syntax.operatorName() ||
      requestSession.pinnedTaskContracts.contains(&syntax))
    return;
  FunctionInfo updated = *function;
  updated.taskInputs = returnedTaskInputs(*function);
  const FunctionDecl &declaration = *updated.declaration;
  semanticModel.record(declaration, updated);
  const GenericReturnBorrowContract contract = genericReturnBorrowContract(
      declaration, updated.returnType, updated.parameterTypes,
      updated.ownerClass, updated.staticMember);
  updated.explicitReturnBorrowOrigin = true;
  updated.returnBorrowOrigin = contract.origin;
  updated.returnBorrowParameter = contract.parameter;
  updated.returnBorrowAccess = contract.access;
  updated.returnBorrowParameters = contract.parameters;
  semanticModel.record(declaration, std::move(updated));
}

auto SemanticVisitor::Impl::checkTaskReceiver(const ExprPtr &receiver) -> void {
  const Expr *object = receiver.get();
  while (const auto *group = exprAs<Grouping>(object))
    object = group->expression().get();
  if (explicitMoveSource(object) == nullptr)
    return;
  diagnostics.push_back(makeDiagnostic(
      DiagnosticId::AsyncFormNotSupported, expressionToken(receiver),
      {"This call's task borrows the object it is called on, which "
       "'std::move' would consume. Call it on the object by name."}));
}

// A task borrows the closure it runs until it finishes. A closure that only
// this full expression owns, a temporary or a moved-from value, must
// therefore be awaited (or run) in it.
auto SemanticVisitor::Impl::validateAsyncLambdaCallee(const Call &call)
    -> bool {
  if (immediateTaskCalls.contains(&call))
    return true;
  const ExpressionInfo *info = semanticModel.findExpression(*call.callee());
  if (info == nullptr || info->category == ValueCategory::Place)
    return true;
  report(expressionToken(call.callee()),
         "This async lambda is destroyed at the end of its full expression, "
         "but the task its call returns borrows it.",
         "GTI-S2045");
  diagnostics.back().hints.emplace_back(
      "Await the call where it is written, or name the lambda first so that "
      "it outlives the task.");
  return false;
}

// The call's loan contract is an async member's: the task borrows the
// receiver, here the closure, and every borrowing argument. Loan analysis
// reads the equivalent call of a function whose first parameter is a
// reference to the closure.
auto SemanticVisitor::Impl::recordAsyncLambdaCall(
    const Call &call, const SemanticType &closureType, AccessMode access,
    ResolvedLambdaCallInfo &resolved) const -> void {
  resolved.borrowOrigin = BorrowOriginKind::Receiver;
  resolved.borrowArgument = 0;
  resolved.borrowAccess = access;
  resolved.borrowArguments = asyncBorrowingParameters(resolved.parameterTypes);

  SemanticType closure = closureType;
  if (closure.kind == SemanticType::Reference && closure.arguments.size() == 1)
    closure = SemanticType(closure.arguments.front());
  ResolvedCallInfo task{
      .returnType = resolved.returnType,
      .parameterTypes = {SemanticType::referenceTo(closure, access)},
      .borrowOrigin = BorrowOriginKind::Argument,
      .argumentReceiver = &call.callee()};
  task.parameterTypes.insert(task.parameterTypes.end(),
                             resolved.parameterTypes.begin(),
                             resolved.parameterTypes.end());
  task.borrowAccess = access;
  std::vector<std::size_t> suppliers{0};
  for (const std::size_t parameter : resolved.borrowArguments) {
    suppliers.push_back(parameter + 1);
    if (borrowAccess(resolved.parameterTypes[parameter]) == AccessMode::Mutable)
      task.borrowAccess = AccessMode::Mutable;
  }
  const auto primary =
      std::find_if(suppliers.begin(), suppliers.end(), [&](auto position) {
        return borrowAccess(task.parameterTypes[position]) == task.borrowAccess;
      });
  if (primary != suppliers.end())
    std::rotate(suppliers.begin(), primary, primary + 1);
  task.borrowArgument = suppliers.front();
  if (suppliers.size() > 1)
    task.borrowArguments = std::move(suppliers);
  resolved.taskCall = std::make_shared<const ResolvedCallInfo>(std::move(task));
}

auto SemanticVisitor::Impl::noteImmediateTaskArguments(const Call &call)
    -> void {
  const auto *callee = exprAs<QualifiedName>(call.callee().get());
  if (callee == nullptr || callee->name().last().lexeme != "run" ||
      call.arguments().size() != 1)
    return;
  const Call *argument = directCall(call.arguments().front());
  if (argument == nullptr)
    return;
  const Symbol *symbol = resolveQualified(callee->name());
  if (symbol != nullptr && !symbol->overloads.empty() &&
      std::all_of(symbol->overloads.begin(), symbol->overloads.end(),
                  [](const CallableCandidate &candidate) {
                    return candidate.record().asyncRun;
                  }))
    immediateTaskCalls.insert(argument);
}

auto SemanticVisitor::Impl::borrowingCall(const Call &call) const
    -> const ResolvedCallInfo * {
  if (const ResolvedCallInfo *resolved = semanticModel.findCall(call))
    return resolved;
  const ResolvedLambdaCallInfo *lambda = semanticModel.findLambdaCall(call);
  return lambda == nullptr ? nullptr : lambda->taskCall.get();
}

// Where a failure report says a task waits (RFC 0015 question 16).
auto SemanticVisitor::Impl::suspensionLocation(const Token &site)
    -> CallerLocationOrigin {
  if (const auto *context = macroContext(site); context && context->caller)
    return *context->caller;
  const SourceSpan span = tokenSpan(site);
  return {.sourceUnit = sourceUnitFor(site),
          .start = span.start,
          .end = span.end,
          .line = span.line};
}

// Whether awaiting this task gives a result that may hold what the task held
// (RFC 0015 question 8). Such a result is taken straight from the frame.
// Text inside an owned result has no owner: what makes it requires that.
auto SemanticVisitor::Impl::lendsResult(const SemanticType &task) const
    -> bool {
  if (!isAsyncTaskType(task) || task.arguments.size() != 1)
    return false;
  const SemanticType &result = task.arguments.front();
  return result.kind == SemanticType::Reference ||
         result.kind == SemanticType::StringView ||
         result.kind == SemanticType::CString || containsBorrowedState(result);
}

auto SemanticVisitor::Impl::taskTakeCall(const SemanticType &task) const
    -> ResolvedCallInfo {
  const SemanticType &result = task.arguments.front();
  return {.returnType = result,
          .parameterTypes = {task},
          .typeArguments = {result},
          .intrinsic = IntrinsicKind::AsyncTaskTake,
          .borrowAccess = isBorrowReturningType(result) ? borrowAccess(result)
                                                        : AccessMode::ReadOnly};
}

// Whether the result of awaiting this task keeps its borrows.
auto SemanticVisitor::Impl::awaitedTaskLends(const ExprPtr &operand,
                                             const SemanticType &task) -> bool {
  if (!lendsResult(task))
    return false;
  const SemanticType &result = task.arguments.front();
  if (result.kind == SemanticType::Reference || containsBorrowedState(result))
    return true;
  // Only a task known to borrow nothing yields text that nobody owns.
  const Expr *value = operand.get();
  while (value != nullptr) {
    if (const auto *group = exprAs<Grouping>(value)) {
      value = group->expression().get();
    } else if (const auto *call = exprAs<Call>(value);
               call != nullptr && call->arguments().size() == 1 &&
               resolvedIntrinsicKind(*call) == IntrinsicKind::Move) {
      value = call->arguments().front().get();
    } else {
      break;
    }
  }
  const auto lends = [](BorrowOriginKind origin) {
    return origin == BorrowOriginKind::Argument ||
           origin == BorrowOriginKind::Receiver;
  };
  if (const auto *call = exprAs<Call>(value)) {
    if (const ResolvedCallInfo *started = borrowingCall(*call))
      return lends(started->borrowOrigin);
    if (const ResolvedOperatorInfo *started = semanticModel.findOperator(*call))
      return lends(started->borrowOrigin);
    return true;
  }
  if (const auto *variable = exprAs<Variable>(value)) {
    const Symbol *symbol = resolvedBorrowVariable(*variable);
    return symbol == nullptr || symbol->variableDeclaration == nullptr ||
           symbol->variableDeclaration->isMutable() ||
           !symbol->variableDeclaration->initializer() ||
           awaitedTaskLends(symbol->variableDeclaration->initializer(), task);
  }
  return true;
}

auto SemanticVisitor::Impl::analyzeAwait(const Unary &expr,
                                         const SemanticType &operandType)
    -> SemanticType {
  const Token &site = expr.oper();
  const std::string operand = typeSpelling(operandType);
  const auto reject = [&](std::string message) {
    diagnostics.push_back(
        makeDiagnostic(DiagnosticId::AwaitNotAwaitable, site, {message}));
    return SemanticType(SemanticType::Unknown);
  };
  if (operandType == SemanticType::Unknown)
    return SemanticType::Unknown;
  // The protocol belongs to the scheduler: a unit that awaits imports it,
  // whether or not another unit of the program already loaded it.
  const std::optional<ConceptId> awaitable = awaitableConcept();
  if (!asyncLibraryVisible()) {
    Diagnostic diagnostic = makeDiagnostic(
        DiagnosticId::AwaitNotAwaitable, site,
        {"'await' needs the 'std::awaitable' protocol of the standard module "
         "'std.async', which this unit does not import."});
    diagnostic.hints.emplace_back("Add 'import std.async;' to this unit.");
    diagnostics.push_back(std::move(diagnostic));
    return SemanticType::Unknown;
  }
  const RegisteredConcept &conceptInfo = concepts[*awaitable - 1];
  const auto operation = [&](std::string_view name) {
    const auto found = std::find_if(
        conceptInfo.operations.begin(), conceptInfo.operations.end(),
        [&](const auto &candidate) { return candidate.name == name; });
    return found == conceptInfo.operations.end()
               ? std::optional<std::size_t>{}
               : static_cast<std::size_t>(found -
                                          conceptInfo.operations.begin());
  };
  const auto resultMember =
      std::find(conceptInfo.associatedTypes.begin(),
                conceptInfo.associatedTypes.end(), "result_type");
  const std::optional<std::size_t> suspend = operation("await_suspend");
  const std::optional<std::size_t> resume = operation("await_resume");
  if (resultMember == conceptInfo.associatedTypes.end() || !suspend || !resume)
    return reject("The 'std::awaitable' concept lacks a member that 'await' "
                  "uses.");

  // The operand is owned by the await. A temporary is consumed in place; a
  // named local or by-value parameter is moved, so it is unavailable
  // afterwards. Any other place (a field, a referent, global storage) would
  // leave its owner without the value across a suspension.
  const ExpressionInfo *operandInfo =
      semanticModel.findExpression(*expr.right());
  bool movesLocal = false;
  const bool lent = awaitedTaskLends(expr.right(), operandType);
  if (operandInfo != nullptr && operandInfo->category == ValueCategory::Place) {
    const Variable *variable = movedVariable(expr.right());
    const Symbol *symbol =
        variable == nullptr ? nullptr : resolve(variable->name());
    const SemanticPlace place = semanticPlace(expr.right());
    const bool local =
        symbol != nullptr &&
        (symbol->bindingKind == SemanticBindingKind::LocalVariable ||
         symbol->bindingKind == SemanticBindingKind::Parameter) &&
        symbol->type.kind != SemanticType::Reference &&
        (symbol->variableDeclaration == nullptr ||
         (!symbol->variableDeclaration->isThreadLocal() &&
          !structuredBindingElements.contains(symbol->variableDeclaration))) &&
        place.root != nullptr && place.projections.empty() && !place.receiver;
    if (!local) {
      diagnostics.push_back(
          makeDiagnostic(DiagnosticId::AwaitOperandPlace, site));
      return SemanticType::Unknown;
    }
    if (symbol->valueState != ValueState::Available)
      return SemanticType::Unknown; // The use itself was reported.
    Symbol *mutableSymbol = resolveMutable(variable->name());
    if (mutableSymbol == nullptr)
      return SemanticType::Unknown;
    const ValueState before = mutableSymbol->valueState;
    mutableSymbol->completeBorrowSet.reset();
    invalidateRawPointerOrigins(placeForSymbol(*mutableSymbol));
    mutableSymbol->valueState = ValueState::Moved;
    mutableSymbol->moveOrigins = {tokenSpan(variable->name())};
    if (mutableSymbol->variableDeclaration != nullptr)
      semanticModel.recordExplicitMove(*mutableSymbol->variableDeclaration);
    else if (mutableSymbol->parameterDeclaration != nullptr)
      semanticModel.recordExplicitMove(*mutableSymbol->parameterDeclaration);
    semanticModel.recordOwnershipEvent(
        *expr.right(), {.kind = OwnershipEventKind::Move,
                        .place = placeKey(placeForSymbol(*mutableSymbol)),
                        .before = before,
                        .after = ValueState::Moved});
    semanticModel.recordImplicitReturnMove(
        *expr.right(), {.borrowOrigin = BorrowOriginKind::None,
                        .borrowAccess = AccessMode::ReadOnly});
    movesLocal = true;
  }
  if (!typeTraits(operandType).movable)
    return reject("'await' owns its operand, but '" + operand +
                  "' is not movable.");

  const std::vector<SemanticType> arguments{operandType};
  if (containsOpenTypeParameter(operandType)) {
    // Each concrete instance selects the block and records the plan.
    if (isAsyncTaskType(operandType) && operandType.arguments.size() == 1) {
      const SemanticType &result = operandType.arguments.front();
      return result.kind == SemanticType::Reference &&
                     result.arguments.size() == 1
                 ? result.arguments.front()
                 : result;
    }
    if (firstConceptApplicationFailure(
            {.conceptId = *awaitable, .arguments = arguments}))
      return reject("'await' on '" + operand + "' requires 'requires " +
                    "std::awaitable<" + operand +
                    ">' on the enclosing declaration.");
    return associatedTypeProjection(
        *awaitable,
        static_cast<std::uint32_t>(resultMember -
                                   conceptInfo.associatedTypes.begin()),
        arguments);
  }
  const std::optional<ConformanceMatch> match =
      matchConformance(*awaitable, arguments);
  if (!match)
    return reject("'await' needs an awaitable operand, such as the task an "
                  "async function returns, but received '" +
                  operand + "'.");
  if (const std::optional<ConstraintFailure> failure =
          protocolConformanceFailure(
              {.conceptId = *awaitable, .arguments = arguments})) {
    reportConstraintFailure(site, *failure);
    return SemanticType::Unknown;
  }
  const RegisteredConformance &conformance =
      conformances[match->conformance - 1];
  for (const std::size_t index : {*suspend, *resume})
    if (index < conformance.operations.size() &&
        conformance.operations[index].overloads.size() == 1)
      (void)requireBody(
          conformance.operations[index].overloads.front().bodyDeclaration());
  std::optional<ResolvedCallInfo> suspendCall =
      protocolOperationCall(conformance, match->binding, *suspend);
  std::optional<ResolvedCallInfo> resumeCall =
      protocolOperationCall(conformance, match->binding, *resume);
  if (!suspendCall || !resumeCall)
    return SemanticType::Unknown; // The incomplete block was reported.
  for (const std::size_t index : {*suspend, *resume})
    requireFunctionDefinition(conformance.operations[index].overloads.front(),
                              site);
  const bool lending = lendsResult(operandType);
  SemanticType resultType = resumeCall->returnType;
  if (suspendCall->returnType != SemanticType::Bool ||
      suspendCall->parameterTypes.size() != 2 ||
      resumeCall->parameterTypes.size() != 2 || holdsTask(resultType) ||
      (!lending && (resultType.kind == SemanticType::Reference ||
                    containsBorrowedState(resultType))))
    return reject("The 'std::awaitable' block for '" + operand +
                  "' must return an owned result.");
  if (isAsyncTaskType(operandType)) {
    resumeCall = taskTakeCall(operandType);
    if (lent)
      resumeCall->borrowOrigin = BorrowOriginKind::Argument;
    if (resultType.kind == SemanticType::Reference &&
        resultType.arguments.size() == 1)
      resultType = SemanticType(resultType.arguments.front());
  }
  semanticModel.recordAwait(expr, {.operandType = operandType,
                                   .resultType = resultType,
                                   .movesLocal = movesLocal,
                                   .suspend = std::move(*suspendCall),
                                   .resume = std::move(*resumeCall),
                                   .location = suspensionLocation(site)});
  return resultType;
}

// RFC 0015 Q4, narrowed by the 2026-12-06 decision: a `?` exit from an async
// function cancels and waits for each task or task group that a local binding
// or by-value parameter in scope definitely owns. Semantics owns definite move
// state, so it chooses the set; HIR makes the calls and MIR schedules them on
// the residual path, where the task audit still rejects any task left owned (a
// maybe-moved binding, an aggregate, a temporary of the `?` expression).
// Entries are in reverse declaration order.
auto SemanticVisitor::Impl::propagationExitWaits(const Token &site)
    -> std::vector<ResolvedTryablePropagationInfo::ExitWait> {
  std::vector<ResolvedTryablePropagationInfo::ExitWait> waits;
  if (!insideAsyncBody())
    return waits;
  const std::optional<ConceptId> awaitable = awaitableConcept();
  if (!awaitable)
    return waits;
  const RegisteredConcept &conceptInfo = concepts[*awaitable - 1];
  const auto operation = [&](std::string_view name) {
    const auto found = std::find_if(
        conceptInfo.operations.begin(), conceptInfo.operations.end(),
        [&](const auto &candidate) { return candidate.name == name; });
    return found == conceptInfo.operations.end()
               ? std::optional<std::size_t>{}
               : static_cast<std::size_t>(found -
                                          conceptInfo.operations.begin());
  };
  const std::optional<std::size_t> cancel = operation("await_cancel");
  const std::optional<std::size_t> suspend = operation("await_suspend");
  const std::optional<std::size_t> resume = operation("await_resume");
  if (!cancel || !suspend || !resume)
    return waits;
  struct Owned {
    Symbol *symbol = nullptr;
    std::size_t position = 0;
  };
  std::vector<Owned> owned;
  for (Scope &scope : scopes)
    for (auto &[name, symbol] : scope) {
      if ((symbol.bindingKind != SemanticBindingKind::LocalVariable &&
           symbol.bindingKind != SemanticBindingKind::Parameter) ||
          symbol.lambdaCapture || !isMustFinishType(symbol.type) ||
          containsOpenTypeParameter(symbol.type) ||
          symbol.valueState != ValueState::Available ||
          !symbol.projectedValueStates.empty() ||
          (symbol.variableDeclaration != nullptr &&
           (symbol.variableDeclaration->isThreadLocal() ||
            symbol.variableDeclaration->isStatic() ||
            structuredBindingElements.contains(symbol.variableDeclaration))))
        continue;
      owned.push_back({&symbol, symbol.declaration.position});
    }
  std::sort(owned.begin(), owned.end(),
            [](const Owned &left, const Owned &right) {
              return left.position > right.position;
            });
  for (const Owned &entry : owned) {
    Symbol &symbol = *entry.symbol;
    const std::vector<SemanticType> arguments{symbol.type};
    const std::optional<ConformanceMatch> match =
        matchConformance(*awaitable, arguments);
    if (!match)
      continue;
    const RegisteredConformance &conformance =
        conformances[match->conformance - 1];
    for (const std::size_t index : {*cancel, *suspend, *resume})
      if (index < conformance.operations.size() &&
          conformance.operations[index].overloads.size() == 1)
        (void)requireBody(
            conformance.operations[index].overloads.front().bodyDeclaration());
    std::optional<ResolvedCallInfo> cancelCall =
        protocolOperationCall(conformance, match->binding, *cancel);
    std::optional<ResolvedCallInfo> suspendCall =
        protocolOperationCall(conformance, match->binding, *suspend);
    std::optional<ResolvedCallInfo> resumeCall =
        protocolOperationCall(conformance, match->binding, *resume);
    if (!cancelCall || !suspendCall || !resumeCall ||
        cancelCall->parameterTypes.size() != 1 ||
        cancelCall->returnType != SemanticType::Void ||
        suspendCall->parameterTypes.size() != 2 ||
        resumeCall->parameterTypes.size() != 2)
      continue;
    for (const std::size_t index : {*cancel, *suspend, *resume})
      requireFunctionDefinition(conformance.operations[index].overloads.front(),
                                site);
    if (isAsyncTaskType(symbol.type)) {
      resumeCall = taskTakeCall(symbol.type);
      if (lendsResult(symbol.type))
        resumeCall->borrowOrigin = BorrowOriginKind::Argument;
    }
    // The generated await moves the binding on the residual path only, so
    // its storage keeps a drop flag like any explicitly moved local.
    if (symbol.variableDeclaration != nullptr)
      semanticModel.recordExplicitMove(*symbol.variableDeclaration);
    else if (symbol.parameterDeclaration != nullptr)
      semanticModel.recordExplicitMove(*symbol.parameterDeclaration);
    waits.push_back({.binding = toolingSymbolFor(symbol),
                     .taskType = symbol.type,
                     .cancel = std::move(*cancelCall),
                     .suspend = std::move(*suspendCall),
                     .resume = std::move(*resumeCall)});
  }
  return waits;
}

// Frame intrinsics are checked against their prelude signatures, with the
// task's result type inferred from the task argument, or named explicitly
// when a released frame is adopted.
auto SemanticVisitor::Impl::analyzeAsyncIntrinsicCall(
    const Call &expr, const CallableCandidate &declaration) -> void {
  const IntrinsicKind intrinsic = declaration.record().intrinsic;
  std::vector<SemanticType> argumentTypes;
  for (const ExprPtr &argument : expr.arguments())
    argumentTypes.push_back(analyze(argument));
  for (const TypeRef &argument : expr.typeArguments())
    validateType(argument);
  const auto reject = [&](std::string message) {
    report(expr.paren(), std::move(message), "GTI-S2019");
    currentType = SemanticType::Unknown;
  };
  const auto valueType = [](SemanticType type) {
    if (type.kind == SemanticType::Reference && type.arguments.size() == 1)
      return type.arguments.front();
    return type;
  };
  const auto &generics = declaration.record().genericParameters;
  std::vector<SemanticType> typeArguments;
  GenericSubstitution substitution;
  if (!generics.empty() && intrinsic == IntrinsicKind::AsyncTaskAdopt) {
    // Adopting names the released frame's result type explicitly.
    if (generics.size() != 1 || expr.typeArguments().size() != 1)
      return reject("Adopting a frame needs its result type, as in "
                    "'async_task_adopt<T>(frame)'.");
    const SemanticType result = typeOf(expr.typeArguments().front());
    if (result == SemanticType::Unknown)
      return reject("Adopting a frame needs a known result type.");
    typeArguments.push_back(result);
    substitution.types.emplace(generics.front().id, result);
  } else if (!generics.empty()) {
    if (generics.size() != 1 || argumentTypes.empty())
      return reject("A task operation needs a task argument.");
    const SemanticType task = valueType(argumentTypes.front());
    if (!isAsyncTaskType(task) || task.arguments.size() != 1)
      return reject("A task operation needs a 'std::task' argument.");
    typeArguments.push_back(task.arguments.front());
    substitution.types.emplace(generics.front().id, task.arguments.front());
  }
  std::vector<SemanticType> parameters;
  for (const SemanticType &parameter : declaration.parameterTypes)
    parameters.push_back(substituteType(parameter, substitution));
  const SemanticType result =
      substituteType(declaration.returnType, substitution);
  if (parameters.size() != argumentTypes.size())
    return reject("A frame operation received the wrong number of arguments.");
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const SemanticType &parameter = parameters[index];
    const ExpressionInfo *info =
        semanticModel.findExpression(*expr.arguments()[index]);
    if (valueType(argumentTypes[index]) != valueType(parameter) ||
        info == nullptr)
      return reject("A frame operation received an argument of the wrong "
                    "type.");
    if (parameter.kind == SemanticType::Reference) {
      if (info->category != ValueCategory::Place ||
          (parameter.referenceAccess == AccessMode::Mutable &&
           info->access != AccessMode::Mutable))
        return reject("A frame operation needs stable storage for its task.");
    } else if (!typeTraits(parameter).copyable &&
               info->category != ValueCategory::Value) {
      return reject("A frame operation consumes its task; pass "
                    "std::move(task).");
    }
  }
  currentType = result;
  semanticModel.record(
      expr, ResolvedCallInfo{.returnType = result,
                             .parameterTypes = std::move(parameters),
                             .typeArguments = std::move(typeArguments),
                             .intrinsic = intrinsic});
}

} // namespace lang
