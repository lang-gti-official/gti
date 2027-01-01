// Protocol concepts and conformance blocks.
//
// A concept with a body declares associated types and operation signatures.
// A type satisfies it only through a `for <Parameters> concept C<Pattern>`
// block, which supplies a `using` type for each associated name and a
// function for each operation. The parser places the block's functions in a
// generated namespace as ordinary generic functions over the block's
// parameters, so calls to them are ordinary calls through HIR and MIR. This
// file owns the registry: block validation, selection for a concrete type,
// associated type projection, and resolution of `C<X>::operation(...)`.
#include "semantic_analyzer_impl.h"

#include <algorithm>
#include <map>
#include <unordered_set>
#include <utility>

namespace lang {

namespace {

// Projections reduce through block types, which may themselves name
// projections; a cyclic block must not recurse without bound.
constexpr std::size_t maximumProjectionDepth = 64;
constexpr std::size_t maximumProjectionWork = 16384;
thread_local std::vector<SemanticType> activeProjections;
thread_local std::size_t projectionWork = 0;

template <class Names>
[[nodiscard]] std::optional<std::uint32_t> memberIndex(const Names &names,
                                                       std::string_view name) {
  for (std::size_t index = 0; index < names.size(); ++index) {
    if (names[index] == name) {
      return static_cast<std::uint32_t>(index);
    }
  }
  return std::nullopt;
}

template <class Operations>
[[nodiscard]] std::optional<std::size_t>
operationIndex(const Operations &operations, std::string_view name) {
  for (std::size_t index = 0; index < operations.size(); ++index) {
    if (operations[index].name == name) {
      return index;
    }
  }
  return std::nullopt;
}

// `C<A, B>` for diagnostics.
template <class Spell>
[[nodiscard]] std::string
applicationText(const std::string &name,
                const std::vector<SemanticType> &arguments, Spell spell) {
  std::string text = name + "<";
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if (index != 0)
      text += ", ";
    text += spell(arguments[index]);
  }
  return text + ">";
}

} // namespace

auto SemanticVisitor::Impl::reportConformanceError(const Token &site,
                                                   std::string message,
                                                   const Token *related,
                                                   std::string relatedMessage)
    -> void {
  Diagnostic diagnostic = makeDiagnostic(
      "GTI-S2123", DiagnosticPhase::Semantics, site, std::move(message));
  if (related != nullptr) {
    diagnostic.related.push_back(
        {tokenSpan(*related), std::move(relatedMessage)});
  }
  diagnostics.emplace_back(std::move(diagnostic));
}

auto SemanticVisitor::Impl::makeAssociatedTypeParameters(
    const std::vector<GenericParameter> &parameters, const Token &name,
    const std::vector<std::string> &fromScope,
    const std::vector<std::string> &enclosingNames)
    -> std::vector<GenericParameterInfo> {
  for (const GenericParameter &parameter : parameters) {
    if (parameter.pack || parameter.valueType || parameter.equal) {
      reportConformanceError(
          parameter.name,
          "Associated type families accept type parameters without packs, "
          "value parameters or defaults.");
    }
    if (std::find(enclosingNames.begin(), enclosingNames.end(),
                  parameter.name.lexeme) != enclosingNames.end()) {
      reportConformanceError(
          parameter.name,
          "Associated type parameter '" + parameter.name.lexeme +
              "' cannot shadow an enclosing parameter or concept member.");
    }
  }
  return makeGenericParameters(parameters, name, fromScope, false);
}

// The same lexical bindings serve concept signatures and block alias targets.
// Keep unapplied families symbolic; only an application substitutes binders.
auto SemanticVisitor::Impl::bindAssociatedTypeNames(
    ConceptId id, const std::vector<SemanticType> &arguments) -> void {
  const auto &names = concepts[id - 1].associatedTypes;
  for (std::size_t member = 0; member < names.size(); ++member) {
    SemanticType projection(SemanticType::TypeParameter, arguments);
    projection.projectionConcept = id;
    projection.projectionMember = static_cast<std::uint32_t>(member);
    typeParameterScopes.back().emplace(names[member], std::move(projection));
  }
}

auto SemanticVisitor::Impl::associatedTypeSymbol(ConceptId id,
                                                 std::uint32_t member) const
    -> SymbolId {
  const auto &info = concepts[id - 1];
  if (member >= info.associatedTypes.size())
    return 0;
  for (const auto &declaration :
       info.declaration->protocolBody()->associatedTypes)
    if (declaration.name.lexeme == info.associatedTypes[member])
      return symbolForDeclaration(declaration.name);
  return 0;
}

// Called by resolveConcept with the concept's parameter scope active.
auto SemanticVisitor::Impl::resolveProtocolConcept(
    RegisteredConcept &conceptInfo, bool &valid) -> void {
  const ConceptDecl &declaration = *conceptInfo.declaration;
  const ProtocolConceptBody &body = *declaration.protocolBody();
  conceptInfo.protocol = true;
  conceptInfo.associatedTypes.clear();
  conceptInfo.associatedTypeParameters.clear();
  conceptInfo.operations.clear();
  if (declaration.typeParameters().empty() ||
      conceptInfo.parameterIds.size() != declaration.typeParameters().size()) {
    reportConformanceError(
        declaration.name(),
        "A concept with a body declares at least one type parameter.");
    valid = false;
    return;
  }
  std::vector<SemanticType> parameters;
  for (const GenericParameterId id : conceptInfo.parameterIds) {
    parameters.push_back(SemanticType::typeParameter(id));
  }
  std::unordered_set<std::string> names;
  for (const Token &parameter : declaration.typeParameters()) {
    names.insert(parameter.lexeme);
  }
  names.insert(declaration.name().lexeme);
  const auto claim = [&](const Token &name) {
    if (!names.insert(name.lexeme).second) {
      reportConformanceError(name, "Duplicate member name '" + name.lexeme +
                                       "' in concept '" +
                                       conceptInfo.qualifiedName + "'.");
      valid = false;
      return false;
    }
    return true;
  };

  std::vector<std::string> enclosingNames(names.begin(), names.end());
  for (const auto &associated : body.associatedTypes)
    enclosingNames.push_back(associated.name.lexeme);
  for (const auto &statement : body.operations)
    if (const auto *operation = stmtAs<FunctionDecl>(statement.get()))
      enclosingNames.push_back(operation->name().lexeme);
  const std::size_t diagnosticsBefore = diagnostics.size();
  for (const ProtocolAssociatedType &associated : body.associatedTypes) {
    if (!claim(associated.name)) {
      continue;
    }
    conceptInfo.associatedTypes.push_back(associated.name.lexeme);
    conceptInfo.associatedTypeParameters.push_back(makeAssociatedTypeParameters(
        associated.genericParameters, associated.name,
        conceptInfo.namespaceScope, enclosingNames));
  }
  valid = valid && diagnostics.size() == diagnosticsBefore;
  bindAssociatedTypeNames(conceptInfo.id, parameters);
  for (const auto &associated : body.associatedTypes) {
    const auto member =
        memberIndex(conceptInfo.associatedTypes, associated.name.lexeme);
    if (!member)
      continue;
    std::vector<SemanticType> inputs;
    for (const auto &parameter : conceptInfo.associatedTypeParameters[*member])
      inputs.push_back(SemanticType::typeParameter(parameter.id));
    const auto type =
        associatedTypeProjection(conceptInfo.id, *member, parameters, inputs);
    const auto symbol = recordToolingSymbol(
        associated.name, SymbolKind::TypeAlias,
        conceptInfo.qualifiedName + "::" + associated.name.lexeme, type);
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(associated.name),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = symbol,
         .roles = OccurrenceRole::Declaration | OccurrenceRole::TypeUse,
         .name = associated.name.lexeme,
         .type = type});
  }

  semanticModel.recordProtocolConcept(
      conceptInfo.id, {.qualifiedName = conceptInfo.qualifiedName,
                       .associatedTypes = conceptInfo.associatedTypes,
                       .parameterCount = conceptInfo.parameterIds.size()});

  // Qualified operations inhabit the concept's member scope, so an ordinary
  // function may share its enclosing concept's name (C<T>::C). Associated
  // type names and parameter names remain protected above.
  if (std::none_of(declaration.typeParameters().begin(),
                   declaration.typeParameters().end(), [&](const Token &name) {
                     return name.lexeme == declaration.name().lexeme;
                   }))
    names.erase(declaration.name().lexeme);
  for (const StmtPtr &statement : body.operations) {
    const auto *operation = stmtAs<FunctionDecl>(statement.get());
    if (operation == nullptr || !claim(operation->name())) {
      continue;
    }
    const auto reject = [&](const Token &site, std::string_view what) {
      reportConformanceError(site, "Concept operation '" +
                                       operation->name().lexeme + "' " +
                                       std::string(what) + ".");
      valid = false;
    };
    if (operation->operatorName()) {
      reject(operation->name(), "cannot be an operator");
      continue;
    }
    if (!operation->genericParameters().empty()) {
      reject(operation->name(), "cannot declare generic parameters");
    }
    // Lifetime relations (`outlives`) are part of an operation's signature
    // contract; type-level requirements belong to the concept.
    if (operation->requiresClause() &&
        operation->requiresClause()->expression.root !=
            ConstraintExpressionNode::invalidIndex) {
      reject(operation->requiresClause()->keyword,
             "cannot declare a type-level requires clause");
    }
    if (operation->isStatic() || operation->isVirtual() ||
        operation->isConstexpr() || operation->unsafeKeyword() ||
        operation->receiverMutability() != ReceiverMutability::ReadOnly ||
        operation->runtimeBinding() || operation->hasCLinkage()) {
      reject(operation->name(),
             "is a free function signature and takes no modifiers, "
             "runtime binding or receiver qualifier");
    }
    validateType(operation->returnType());
    RegisteredConcept::ProtocolOperation resolved{
        .name = operation->name().lexeme,
        .declaration = operation,
        .returnType =
            typeOf(operation->returnType(), operation->returnMutability(),
                   conceptInfo.namespaceScope)};
    for (const Parameter &formal : operation->parameters()) {
      if (formal.pack || formal.hasDefault()) {
        reject(formal.name, "cannot declare a parameter pack or default");
      }
      validateType(formal.type);
      resolved.parameterTypes.push_back(
          typeOf(formal, conceptInfo.namespaceScope));
    }
    for (const FunctionAttribute &attribute : operation->functionAttributes())
      reject(attribute.name, "accepts no function attributes; name a "
                             "borrowed result's supplier with a region");
    // RFC 0004: a result region the operation binds names its supplying
    // parameter. The result may be dependent, made a reference only by an
    // instance.
    if (!resolved.returnBorrowParameter &&
        hasExplicitBorrowContract(*operation)) {
      const auto lifetime =
          explicitLifetimeResult(*operation, resolved.parameterTypes, 0);
      if (lifetime.kind == ExplicitLifetimeResult::Kind::Region &&
          lifetime.parameters.size() == 1)
        resolved.returnBorrowParameter = lifetime.parameters.front();
      else
        reject(operation->name(),
               "must bind its result region to exactly one parameter");
    }
    conceptInfo.operations.push_back(std::move(resolved));
  }
}

auto SemanticVisitor::Impl::registerConformances(const StmtList &statements,
                                                 std::vector<std::string> scope)
    -> void {
  const SourceUnitId enclosingSourceUnit = currentSourceUnit;
  const std::vector<std::string> enclosingNamespace = currentNamespace;
  for (const StmtPtr &statement : statements) {
    if (const auto *conditional = stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target)) {
        registerConformances(*branch, scope);
      }
      continue;
    }
    if (const auto *namespaceDecl = stmtAs<NamespaceDecl>(statement.get())) {
      scope.emplace_back(namespaceDecl->name().lexeme);
      registerConformances(namespaceDecl->declarations(), scope);
      scope.pop_back();
      continue;
    }
    const auto *declaration = stmtAs<ConformanceDecl>(statement.get());
    if (declaration == nullptr) {
      continue;
    }

    // The block is declared in the namespace enclosing its generated one.
    std::vector<std::string> enclosing = scope;
    if (!enclosing.empty()) {
      enclosing.pop_back();
    }
    currentSourceUnit = sourceUnitFor(declaration->forKeyword());
    currentNamespace = enclosing;
    // The header owns these parameters and their diagnostics. Operations share
    // their resolved identities, rather than registering each written copy.
    std::vector<GenericParameterInfo> parameters = makeGenericParameters(
        declaration->genericParameters(), declaration->forKeyword(), enclosing);
    for (const StmtPtr &member : declaration->members()) {
      if (const auto *function = stmtAs<FunctionDecl>(member.get())) {
        functionGenericParameters.emplace(function, parameters);
      }
    }
    const ConceptApplication &target = declaration->target();
    const Token &site = target.name.last();
    if (reportCompilerPrivatePath(target.name)) {
      continue;
    }
    const std::optional<ConceptId> conceptId =
        resolveConceptPath(target.name, enclosing);
    if (!conceptId || *conceptId == 0 || *conceptId > concepts.size()) {
      const auto global = resolveConceptPathGlobally(target.name, enclosing);
      if (!(global && *global != 0 && *global <= concepts.size() &&
            reportInvisibleDeclaration(
                site, pathSpelling(target.name),
                concepts[*global - 1].declaration->name(),
                concepts[*global - 1].sourceUnit))) {
        reportConformanceError(site, "Unknown or invisible concept '" +
                                         pathSpelling(target.name) + "'.");
        diagnostics.back().missingIncludeName = site.lexeme;
      }
      continue;
    }
    recordQualifiedPathUses(target.name);
    semanticModel.recordOccurrence(
        {.sourceUnit = currentSourceUnit,
         .span = tokenSpan(site),
         .kind = SemanticOccurrenceKind::Symbol,
         .symbol = concepts[*conceptId - 1].symbol,
         .roles = OccurrenceRole::Reference | OccurrenceRole::TypeUse,
         .name = site.lexeme});
    (void)resolveConcept(*conceptId, &site);
    const RegisteredConcept &conceptInfo = concepts[*conceptId - 1];
    if (!conceptInfo.protocol) {
      reportConformanceError(
          site,
          "Concept '" + conceptInfo.qualifiedName +
              "' has no body; a conformance block supplies only a concept "
              "declared with '{ ... }'.",
          &conceptInfo.declaration->name(), "Concept declared here.");
      continue;
    }
    const std::size_t arity = conceptInfo.parameterIds.size();
    if (target.arguments.size() != arity) {
      reportConformanceError(site, "A conformance block applies concept '" +
                                       conceptInfo.qualifiedName + "' to " +
                                       std::to_string(arity) + " type" +
                                       (arity == 1 ? "" : "s") + ".");
      continue;
    }
    if (const Token *lifetime = surplusConceptLifetime(target, conceptInfo)) {
      reportConformanceError(
          *lifetime, surplusConceptLifetimeMessage(*lifetime, conceptInfo));
      continue;
    }

    bool valid = parameters.size() == declaration->genericParameters().size();
    for (const GenericParameterInfo &parameter : parameters) {
      if (parameter.pack || parameter.value) {
        reportConformanceError(parameter.name,
                               "Conformance block parameters are type "
                               "parameters; packs and value parameters are "
                               "not supported.");
        valid = false;
      }
    }

    // Each argument is a closed type, a parameter, or a class/enum template,
    // pointer or fixed-length array type applied to block parameters; every
    // block parameter appears in some argument. A repeated parameter must bind
    // the same type at each of its occurrences.
    beginTypeParameterScope(parameters);
    registeringConformanceParameters = &parameters;
    // Registration needs only the types' identities; validateConformanceTypes
    // validates the written types once what they depend on is known.
    ConformanceTypeCheck typeCheck{.declaration = declaration,
                                   .sourceUnit = currentSourceUnit,
                                   .namespaceScope = enclosing,
                                   .genericParameters = parameters};
    std::vector<SemanticType> patterns;
    std::unordered_set<GenericParameterId> used;
    const auto ownParameter = [&](const SemanticType &type) {
      return type.kind == SemanticType::TypeParameter &&
             !type.isAssociatedTypeProjection() &&
             std::any_of(parameters.begin(), parameters.end(),
                         [&](const GenericParameterInfo &parameter) {
                           return parameter.id == type.genericParameterId;
                         });
    };
    for (const TypeRef &argument : target.arguments) {
      typeCheck.types.push_back(&argument);
      SemanticType pattern = typeOf(argument, enclosing);
      if (pattern == SemanticType::Unknown) {
        valid = false;
      } else if (!containsOpenTypeParameter(pattern)) {
        pattern = canonicalExactSpecializationType(std::move(pattern));
      } else if (ownParameter(pattern)) {
        used.insert(pattern.genericParameterId);
      } else {
        const bool nominalTemplate =
            (pattern.kind == SemanticType::Class && pattern.classId != 0 &&
             pattern.classId <= classes.size() &&
             classInfo(pattern.classId).exactSpecializationPrimary == 0) ||
            (pattern.kind == SemanticType::Enum && pattern.enumId != 0 &&
             pattern.enumId <= enums.size());
        const bool shape =
            (nominalTemplate || builtinConformanceConstructor(pattern)) &&
            pattern.valueArguments.empty() && !pattern.arguments.empty() &&
            std::all_of(pattern.arguments.begin(), pattern.arguments.end(),
                        ownParameter);
        if (!shape) {
          reportConformanceError(
              argument.name.last(),
              "Each argument of a conformance block is a concrete type, a "
              "block type parameter, or "
              "one class or enum template, pointer or array type applied to "
              "the block's parameters, such as 'Box<T>', 'T*' or 'T[3]'.");
          valid = false;
        } else {
          for (const SemanticType &parameter : pattern.arguments) {
            used.insert(parameter.genericParameterId);
          }
        }
      }
      patterns.push_back(std::move(pattern));
    }
    if (valid) {
      for (const GenericParameterInfo &parameter : parameters) {
        if (!used.contains(parameter.id)) {
          reportConformanceError(parameter.name,
                                 "Block parameter '" + parameter.name.lexeme +
                                     "' does not appear in the concept's "
                                     "arguments.");
          valid = false;
        }
      }
    }
    std::string application = conceptInfo.qualifiedName + "<";
    for (std::size_t position = 0; position < patterns.size(); ++position) {
      application +=
          (position == 0 ? "" : ", ") + typeSpelling(patterns[position]);
    }
    application += ">";

    // Draft RFC 0015: the frame contract behind `await` (resume exactly once
    // per wake, schedule on completion) is not yet a checked source contract,
    // so only standard units declare awaitable blocks for now.
    if (valid && conceptInfo.qualifiedName == "std::awaitable" &&
        isAsyncLibraryUnit(conceptInfo.sourceUnit)) {
      const SourceUnit *unit =
          sourceGraph ? sourceGraph->findUnit(currentSourceUnit) : nullptr;
      if (unit == nullptr ||
          (!unit->prelude && unit->role != SourceUnitRole::StandardLibrary)) {
        diagnostics.push_back(makeDiagnostic(
            DiagnosticId::AwaitNotAwaitable, site,
            {"Only the standard library declares 'std::awaitable' blocks "
             "for now; await a task or a standard awaitable instead."}));
        valid = false;
      }
    }

    if (valid) {
      // A nominal template/type or the concept owns its module's blocks.
      // Registration closes that module's implementation sources, preserving
      // one canonical conformance regardless of the requester's imports.
      bool owns = declarationOwner(currentSourceUnit) ==
                  declarationOwner(conceptInfo.sourceUnit);
      bool uncoveredParameter = false;
      for (std::size_t position = 0; !owns && position < patterns.size();
           ++position) {
        uncoveredParameter |= ownParameter(patterns[position]);
        owns = ownsNominalSpecializationArgument(currentSourceUnit,
                                                 patterns[position]);
        if (owns && uncoveredParameter) {
          reportConformanceError(
              site, "A conformance for a foreign concept cannot place an "
                    "uncovered type parameter before its first locally owned "
                    "argument type.");
          valid = false;
        }
      }
      if (!owns) {
        Diagnostic diagnostic = makeDiagnostic(
            "GTI-S2123", DiagnosticPhase::Semantics, site,
            "This module cannot declare a conformance block for '" +
                application + "'; it owns neither the concept nor " +
                (arity == 1 ? "the type." : "any of the argument types."));
        diagnostic.related.push_back(
            {tokenSpan(conceptInfo.declaration->name()),
             "Concept declared here."});
        diagnostic.hints.emplace_back(
            "Declare the block in the concept's module or in the module of "
            "one of its argument types, or wrap a type in one this module "
            "owns.");
        diagnostics.emplace_back(std::move(diagnostic));
        valid = false;
      }
    }

    if (valid) {
      for (const RegisteredConformance &other : conformances) {
        if (other.conceptId == *conceptId &&
            conformancePatternsOverlap(other, patterns)) {
          reportConformanceError(
              site,
              "This conformance block for concept '" +
                  conceptInfo.qualifiedName +
                  "' overlaps another; the same types match at most one "
                  "block.",
              &other.declaration->target().name.last(),
              "Overlapping conformance block is here.");
          valid = false;
          break;
        }
      }
    }

    std::vector<SemanticType> associatedTypes(
        conceptInfo.associatedTypes.size(), SemanticType::Unknown);
    std::vector<std::vector<GenericParameterInfo>> associatedTypeParameters(
        conceptInfo.associatedTypes.size());
    typeCheck.conceptId = *conceptId;
    typeCheck.patterns = patterns;
    bindAssociatedTypeNames(*conceptId, patterns);
    std::vector<std::string> enclosingNames = conceptInfo.associatedTypes;
    enclosingNames.push_back(conceptInfo.declaration->name().lexeme);
    for (const auto &parameter : parameters)
      enclosingNames.push_back(parameter.name.lexeme);
    for (const auto &operation : conceptInfo.operations)
      enclosingNames.push_back(operation.name);
    std::vector<bool> defined(conceptInfo.associatedTypes.size(), false);
    // Problems below leave the block registered, so its operations are still
    // checked and uses of it do not report a second, missing-block error.
    for (const StmtPtr &member : declaration->members()) {
      const auto *alias = stmtAs<TypeAliasDecl>(member.get());
      if (alias == nullptr) {
        continue;
      }
      const std::optional<std::uint32_t> index =
          memberIndex(conceptInfo.associatedTypes, alias->name().lexeme);
      if (!index) {
        reportConformanceError(alias->name(), "'" + alias->name().lexeme +
                                                  "' is not an associated "
                                                  "type of concept '" +
                                                  conceptInfo.qualifiedName +
                                                  "'.");
        continue;
      }
      if (defined[*index]) {
        reportConformanceError(alias->name(),
                               "Duplicate definition of associated type '" +
                                   alias->name().lexeme + "'.");
        continue;
      }
      defined[*index] = true;
      auto familyParameters = makeAssociatedTypeParameters(
          alias->genericParameters(), alias->name(), enclosing, enclosingNames);
      const auto &required = conceptInfo.associatedTypeParameters[*index];
      if (familyParameters.size() != required.size()) {
        reportConformanceError(
            alias->name(), "Associated type '" + alias->name().lexeme +
                               "' requires " + std::to_string(required.size()) +
                               " type parameters.");
      } else {
        for (std::size_t parameter = 0; parameter < required.size();
             ++parameter)
          if (familyParameters[parameter].conceptId !=
                  required[parameter].conceptId ||
              familyParameters[parameter].constraints !=
                  required[parameter].constraints)
            reportConformanceError(familyParameters[parameter].name,
                                   "Associated type parameter constraints must "
                                   "match the concept declaration.",
                                   &required[parameter].name,
                                   "Declared parameter contract.");
      }
      beginTypeParameterScope(familyParameters);
      associatedTypes[*index] = typeOf(alias->target(), enclosing);
      semanticModel.recordOccurrence(
          {.sourceUnit = currentSourceUnit,
           .span = tokenSpan(alias->name()),
           .kind = SemanticOccurrenceKind::Symbol,
           .symbol = associatedTypeSymbol(*conceptId, *index),
           .roles = OccurrenceRole::Definition | OccurrenceRole::TypeUse,
           .name = alias->name().lexeme,
           .type = associatedTypes[*index]});
      endTypeParameterScope();
      typeCheck.associatedTypes.push_back({alias, familyParameters});
      associatedTypeParameters[*index] = std::move(familyParameters);
    }
    for (std::size_t index = 0; index < defined.size(); ++index) {
      if (!defined[index]) {
        reportConformanceError(
            site, "The conformance block does not define associated type '" +
                      conceptInfo.associatedTypes[index] + "' of concept '" +
                      conceptInfo.qualifiedName + "'.");
      }
    }
    // All conformance heads are registered before their written type contracts
    // are validated. Resolve only identities here; the lexical validation pass
    // checks the source clause after class members and other blocks are known.
    auto requirements = resolveRequirements(
        declaration->requiresClause() ? &*declaration->requiresClause()
                                      : nullptr,
        enclosing, false);
    endTypeParameterScope();
    registeringConformanceParameters = nullptr;
    conformanceTypeChecks.push_back(std::move(typeCheck));
    if (!valid) {
      continue;
    }
    conformances.push_back(
        {.conceptId = *conceptId,
         .sourceUnit = currentSourceUnit,
         .declaration = declaration,
         .namespaceScope = enclosing,
         .functionScope = scope,
         .genericParameters = std::move(parameters),
         .patterns = std::move(patterns),
         .requirements = std::move(requirements),
         .associatedTypes = std::move(associatedTypes),
         .associatedTypeParameters = std::move(associatedTypeParameters)});
  }
  currentSourceUnit = enclosingSourceUnit;
  currentNamespace = enclosingNamespace;
}

// After namespace symbols exist: select each block's function for every
// operation and require the concept's exact signature.
auto SemanticVisitor::Impl::bindConformanceOperations() -> void {
  for (RegisteredConformance &conformance : conformances) {
    if (conformance.operationsBound) {
      continue;
    }
    conformance.operationsBound = true;
    const RegisteredConcept &conceptInfo = concepts[conformance.conceptId - 1];
    conformance.operations.assign(conceptInfo.operations.size(), Symbol{});
    const ConformanceDecl &declaration = *conformance.declaration;
    const Token &site = declaration.target().name.last();
    currentSourceUnit = conformance.sourceUnit;
    currentNamespace = conformance.namespaceScope;

    // Both signatures in the block's parameter space, with projections of
    // the block's own patterns resolved to its types.
    const auto resolveOwn = [&](const auto &self,
                                SemanticType value) -> SemanticType {
      if (value.isAssociatedTypeProjection() &&
          value.projectionConcept == conformance.conceptId &&
          value.projectionMember < conformance.associatedTypes.size() &&
          value.arguments.size() ==
              conformance.patterns.size() +
                  conformance.associatedTypeParameters[value.projectionMember]
                      .size() &&
          std::equal(conformance.patterns.begin(), conformance.patterns.end(),
                     value.arguments.begin())) {
        GenericSubstitution family;
        const auto &parameters =
            conformance.associatedTypeParameters[value.projectionMember];
        for (std::size_t index = 0; index < parameters.size(); ++index)
          family.types.emplace(
              parameters[index].id,
              value.arguments[conformance.patterns.size() + index]);
        return substituteType(
            conformance.associatedTypes[value.projectionMember], family);
      }
      for (SemanticType &argument : value.arguments) {
        argument = self(self, std::move(argument));
      }
      return value;
    };
    GenericSubstitution toBlock;
    for (std::size_t position = 0; position < conceptInfo.parameterIds.size();
         ++position) {
      toBlock.types.emplace(conceptInfo.parameterIds[position],
                            conformance.patterns[position]);
    }
    const auto expected = [&](const SemanticType &type) {
      return resolveOwn(resolveOwn, substituteType(type, toBlock));
    };

    std::vector<bool> defined(conceptInfo.operations.size(), false);
    for (const StmtPtr &member : declaration.members()) {
      const auto *function = stmtAs<FunctionDecl>(member.get());
      if (function == nullptr) {
        continue;
      }
      const std::optional<std::size_t> index =
          operationIndex(conceptInfo.operations, function->name().lexeme);
      if (!index) {
        reportConformanceError(function->name(),
                               "'" + function->name().lexeme +
                                   "' is not an operation of concept '" +
                                   conceptInfo.qualifiedName + "'.");
        continue;
      }
      if (defined[*index]) {
        reportConformanceError(function->name(),
                               "Duplicate definition of operation '" +
                                   function->name().lexeme + "'.");
        continue;
      }
      defined[*index] = true;
      if (function->operatorName() || function->isStatic() ||
          function->isVirtual() || function->unsafeKeyword() ||
          function->receiverMutability() != ReceiverMutability::ReadOnly ||
          function->runtimeBinding() || function->hasCLinkage()) {
        reportConformanceError(function->name(),
                               "Conformance block operation '" +
                                   function->name().lexeme +
                                   "' is an ordinary function definition "
                                   "without modifiers.");
        continue;
      }
      // A concept operation declares no defaults, so its block function may
      // not offer arguments the concept's interface lacks: a concrete call
      // and a call through the requirement accept the same arguments. The
      // function stays bound, so its uses report nothing further.
      for (const Parameter &parameter : function->parameters()) {
        if (parameter.hasDefault()) {
          reportConformanceError(
              parameter.name,
              "Conformance block operation '" + function->name().lexeme +
                  "' cannot declare a default argument; concept '" +
                  conceptInfo.qualifiedName + "' declares none.",
              &conceptInfo.operations[*index].declaration->name(),
              "Operation declared here.");
          break;
        }
      }
      const auto found = catalog.namespaceSymbols.find(
          qualifiedName(conformance.functionScope, function->name().lexeme));
      if (found == catalog.namespaceSymbols.end() ||
          found->second.overloads.size() != 1) {
        continue;
      }
      const CallableCandidate &candidate = found->second.overloads.front();
      const std::vector<GenericParameterInfo> &functionParameters =
          candidate.record().genericParameters;
      if (functionParameters.size() != conformance.genericParameters.size()) {
        continue;
      }
      GenericSubstitution toBlockParameters;
      for (std::size_t parameter = 0; parameter < functionParameters.size();
           ++parameter) {
        toBlockParameters.types.emplace(
            functionParameters[parameter].id,
            SemanticType::typeParameter(
                conformance.genericParameters[parameter].id));
      }
      const RegisteredConcept::ProtocolOperation &operation =
          conceptInfo.operations[*index];
      if (std::find(conformance.associatedTypes.begin(),
                    conformance.associatedTypes.end(), SemanticType::Unknown) !=
          conformance.associatedTypes.end()) {
        // Already reported; an incomplete block's signatures cannot be
        // compared.
        conformance.operations[*index] = found->second;
        continue;
      }
      const auto actual = [&](const SemanticType &type) {
        return resolveOwn(resolveOwn, substituteType(type, toBlockParameters));
      };
      const SemanticType expectedReturn = expected(operation.returnType);
      bool exact =
          actual(candidate.returnType) == expectedReturn &&
          candidate.parameterTypes.size() == operation.parameterTypes.size();
      std::string expectedSignature =
          typeSpelling(expectedReturn) + " " + operation.name + "(";
      for (std::size_t parameter = 0;
           parameter < operation.parameterTypes.size(); ++parameter) {
        const SemanticType expectedParameter =
            expected(operation.parameterTypes[parameter]);
        expectedSignature +=
            (parameter == 0 ? "" : ", ") + typeSpelling(expectedParameter);
        exact =
            exact && parameter < candidate.parameterTypes.size() &&
            actual(candidate.parameterTypes[parameter]) == expectedParameter;
      }
      expectedSignature += ")";
      // A protocol's result-origin contract is part of its signature. A
      // concrete owned result makes it inert; a borrowed result must publish
      // the same parameter index, independently of parameter spelling. Defer
      // dependent returns until concrete conformance selection: an open type
      // can instantiate to an owned result with no origin contract. Bodies are
      // checked against the declaration in the ordinary return-origin checker.
      if (operation.returnBorrowParameter &&
          expectedReturn.kind == SemanticType::Reference) {
        const auto parameter = *operation.returnBorrowParameter;
        const std::optional<std::size_t> declared = declaredContractParameter(
            *function, candidate.returnType, candidate.parameterTypes);
        if (!declared || parameter >= function->parameters().size() ||
            *declared != parameter) {
          reportConformanceError(
              function->name(),
              "Operation '" + function->name().lexeme +
                  "' must preserve the concept's result region parameter "
                  "contract.",
              &operation.declaration->name(), "Operation declared here.");
          continue;
        }
      }
      if (!exact) {
        reportConformanceError(
            function->name(),
            "Operation '" + function->name().lexeme +
                "' must have the signature '" + expectedSignature +
                "' that concept '" + conceptInfo.qualifiedName +
                "' declares for this block.",
            &operation.declaration->name(), "Operation declared here.");
        continue;
      }
      if (const auto failure = conformanceOperationLifetimeFailure(
              declaration, *conceptInfo.declaration, *operation.declaration,
              *function)) {
        reportConformanceError(
            function->name(),
            "Operation '" + function->name().lexeme + "' " + *failure +
                "; a conformance operation keeps the lifetime contract "
                "concept '" +
                conceptInfo.qualifiedName + "' declares for this block.",
            &operation.declaration->name(), "Operation declared here.");
        continue;
      }
      conformance.operations[*index] = found->second;
    }
    for (std::size_t index = 0; index < defined.size(); ++index) {
      if (!defined[index]) {
        reportConformanceError(
            site,
            "The conformance block does not define operation '" +
                conceptInfo.operations[index].name + "' of concept '" +
                conceptInfo.qualifiedName + "'.",
            &conceptInfo.operations[index].declaration->name(),
            "Operation declared here.");
      }
    }
  }
}

// A block's patterns and `using` types are validated here, once, as a type
// alias's constraints are: at its lexical position, after registration made
// every block and class signature available and preceding constexpr bodies
// have been analyzed. This also preserves definition-before-use for source
// predicates while allowing projections through blocks declared later.
// The requirement each operation restates is not validated again.
auto SemanticVisitor::Impl::validateConformanceTypes(
    const ConformanceDecl &declaration) -> void {
  const SourceUnitId enclosingUnit = currentSourceUnit;
  const auto enclosingNamespace = currentNamespace;
  const auto enclosingClass = currentClass;
  currentClass.reset();
  for (const ConformanceTypeCheck &check : conformanceTypeChecks) {
    if (check.declaration != &declaration)
      continue;
    currentSourceUnit = check.sourceUnit;
    currentNamespace = check.namespaceScope;
    beginTypeParameterScope(check.genericParameters);
    registeringConformanceParameters = &check.genericParameters;
    auto requirements = resolveRequirements(
        declaration.requiresClause() ? &*declaration.requiresClause() : nullptr,
        check.namespaceScope);
    requirementScopes.push_back(std::move(requirements));
    for (const TypeRef *type : check.types) {
      validateType(*type);
    }
    bindAssociatedTypeNames(check.conceptId, check.patterns);
    for (const auto &associated : check.associatedTypes) {
      beginTypeParameterScope(associated.parameters);
      const auto before = diagnostics.size();
      validateType(associated.declaration->target());
      if (diagnostics.size() == before &&
          typeOf(associated.declaration->target()) == SemanticType::Unknown)
        reportConformanceError(associated.declaration->name(),
                               "Associated type definition is unresolved, "
                               "cyclic, or exceeds the projection limit.");
      endTypeParameterScope();
    }
    validateConformanceAssociatedRegions(check);
    registeringConformanceParameters = nullptr;
    requirementScopes.pop_back();
    endTypeParameterScope();
  }
  currentSourceUnit = enclosingUnit;
  currentNamespace = enclosingNamespace;
  currentClass = enclosingClass;
}

auto SemanticVisitor::Impl::classTemplateArguments(const SemanticType &type,
                                                   ClassId owner) const
    -> std::optional<std::vector<SemanticType>> {
  if (type.kind != SemanticType::Class || type.classId == 0 ||
      type.classId > classes.size()) {
    return std::nullopt;
  }
  if (type.classId == owner) {
    return type.arguments;
  }
  const ClassInfo &info = classInfo(type.classId);
  // A definition family selects representation and members, not a different
  // public template. Protocol deduction binds the public arguments just like
  // ordinary generic call deduction; object compatibility remains exact.
  const auto family = [&](ClassId id) {
    const ClassId primary = classInfo(id).definitionFamilyPrimary;
    return primary == 0 ? id : primary;
  };
  if (owner != 0 && owner <= classes.size() &&
      family(type.classId) == family(owner)) {
    return type.arguments;
  }
  if (info.exactSpecializationPrimary != 0 &&
      info.exactSpecializationPrimary == owner) {
    return info.exactTypeArguments;
  }
  return std::nullopt;
}

// A block's pattern is open when it is or contains a block parameter;
// a closed pattern is one concrete type.
auto SemanticVisitor::Impl::openConformancePattern(const SemanticType &pattern)
    -> bool {
  return containsOpenTypeParameter(pattern);
}

// A built-in type that a pattern may apply to block parameters, as it applies
// a class or enum template: a raw pointer `T*` or `const T*`, or a
// fixed-length array `T[3]`. Its type arguments are the pattern's arguments.
auto SemanticVisitor::Impl::builtinConformanceConstructor(
    const SemanticType &type) -> bool {
  switch (type.kind) {
  case SemanticType::RawPointer:
    return type.arguments.size() == 1;
  case SemanticType::Array:
    // A fixed length; a length parameter is not a type argument.
    return type.arguments.size() == 1 && type.arrayLength != 0 &&
           type.arrayLengthParameterId == 0;
  default:
    return false;
  }
}

// Whether two types apply the same constructor, ignoring its type arguments.
auto SemanticVisitor::Impl::sameConformanceConstructor(
    const SemanticType &left, const SemanticType &right) -> bool {
  return left.kind == right.kind && left.classId == right.classId &&
         left.enumId == right.enumId &&
         (left.kind != SemanticType::RawPointer ||
          left.pointerAccess == right.pointerAccess) &&
         (left.kind != SemanticType::Array ||
          (left.arrayLength == right.arrayLength &&
           left.arrayLengthParameterId == right.arrayLengthParameterId));
}

// The arguments that make `type` an instance of an open pattern's class or
// enum template or built-in type, or nothing when it is not one.
auto SemanticVisitor::Impl::patternInstanceArguments(
    const SemanticType &pattern, const SemanticType &type) const
    -> std::optional<std::vector<SemanticType>> {
  if (pattern.kind == SemanticType::Class) {
    return classTemplateArguments(type, pattern.classId);
  }
  if (pattern.kind == SemanticType::Enum && type.kind == SemanticType::Enum &&
      type.enumId == pattern.enumId && type.valueArguments.empty()) {
    return type.arguments;
  }
  if (builtinConformanceConstructor(pattern) &&
      sameConformanceConstructor(pattern, type) &&
      type.arguments.size() == pattern.arguments.size()) {
    return type.arguments;
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::matchConformance(
    ConceptId id, const std::vector<SemanticType> &arguments) const
    -> std::optional<ConformanceMatch> {
  // Match a declared family structurally even when its arguments are open.
  // This establishes only the conformance head and substitution; constraints
  // and operation borrow contracts are checked separately. A bare parameter
  // binds a whole type; a repeated binder must agree at every occurrence.
  for (std::size_t index = 0; index < conformances.size(); ++index) {
    const RegisteredConformance &conformance = conformances[index];
    if (conformance.conceptId != id ||
        conformance.patterns.size() != arguments.size()) {
      continue;
    }
    ConformanceMatch match{.conformance = index + 1};
    match.binding.assign(conformance.genericParameters.size(),
                         SemanticType::Unknown);
    // A repeated parameter binds once and must agree at later occurrences.
    const auto bind = [&](GenericParameterId parameter, SemanticType type) {
      type = canonicalExactSpecializationType(std::move(type));
      for (std::size_t slot = 0; slot < conformance.genericParameters.size();
           ++slot) {
        if (conformance.genericParameters[slot].id != parameter) {
          continue;
        }
        if (match.binding[slot] == SemanticType::Unknown) {
          match.binding[slot] = std::move(type);
          return true;
        }
        return match.binding[slot] == type;
      }
      return false;
    };
    bool matches = true;
    for (std::size_t position = 0; matches && position < arguments.size();
         ++position) {
      const SemanticType &pattern = conformance.patterns[position];
      if (pattern.kind == SemanticType::TypeParameter &&
          !pattern.isAssociatedTypeProjection()) {
        matches = bind(pattern.genericParameterId, arguments[position]);
        continue;
      }
      if (!openConformancePattern(pattern)) {
        matches =
            pattern == canonicalExactSpecializationType(arguments[position]);
        continue;
      }
      const std::optional<std::vector<SemanticType>> instance =
          patternInstanceArguments(pattern, arguments[position]);
      matches = instance && instance->size() == pattern.arguments.size();
      for (std::size_t inner = 0; matches && inner < pattern.arguments.size();
           ++inner) {
        matches = bind(pattern.arguments[inner].genericParameterId,
                       (*instance)[inner]);
      }
    }
    if (matches) {
      return match;
    }
  }
  return std::nullopt;
}

// Whether some finite concrete argument list matches both blocks. Requirements
// never distinguish overlapping heads; structural unification owns coherence.
auto SemanticVisitor::Impl::conformancePatternsOverlap(
    const RegisteredConformance &existing,
    const std::vector<SemanticType> &patterns) const -> bool {
  if (existing.patterns.size() != patterns.size()) {
    return false;
  }
  // Unify both heads with variables scoped to their declaring block. Bare
  // parameters can bind whole type applications, so an occurs check matters:
  // C<T, Box<T>> and C<Box<U>, U> have no finite common instance.
  using Variable = std::pair<int, GenericParameterId>;
  struct Term {
    int block;
    SemanticType type;
  };
  std::map<Variable, Term> bindings;
  const auto variable = [](const Term &term) -> std::optional<Variable> {
    if (term.type.kind == SemanticType::TypeParameter &&
        !term.type.isAssociatedTypeProjection())
      return Variable{term.block, term.type.genericParameterId};
    return std::nullopt;
  };
  const auto resolve = [&](Term term) {
    while (const auto key = variable(term)) {
      const auto found = bindings.find(*key);
      if (found == bindings.end())
        break;
      term = found->second;
    }
    return term;
  };
  std::size_t work = 0;
  bool exhausted = false;
  const auto charge = [&]() {
    if (++work <= maximumProjectionWork)
      return true;
    exhausted = true;
    return false;
  };
  const auto occurs = [&](const auto &self, Variable key, Term term) -> bool {
    if (!charge())
      return true;
    term = resolve(std::move(term));
    if (const auto other = variable(term))
      return *other == key;
    for (const auto &argument : term.type.arguments)
      if (self(self, key, Term{term.block, argument}))
        return true;
    return false;
  };
  const auto unify = [&](const auto &self, Term left, Term right) -> bool {
    if (!charge())
      return false;
    left = resolve(std::move(left));
    right = resolve(std::move(right));
    const auto leftVariable = variable(left);
    const auto rightVariable = variable(right);
    if (leftVariable || rightVariable) {
      if (leftVariable && rightVariable && *leftVariable == *rightVariable)
        return true;
      const Variable key = leftVariable ? *leftVariable : *rightVariable;
      Term term = leftVariable ? right : left;
      if (occurs(occurs, key, term))
        return false;
      bindings.emplace(key, std::move(term));
      return true;
    }
    const bool leftOpen = openConformancePattern(left.type);
    const bool rightOpen = openConformancePattern(right.type);
    if (!leftOpen && !rightOpen)
      return canonicalExactSpecializationType(left.type) ==
             canonicalExactSpecializationType(right.type);
    auto leftArguments = left.type.arguments;
    auto rightArguments = right.type.arguments;
    if (leftOpen && rightOpen) {
      if (!sameConformanceConstructor(left.type, right.type))
        return false;
    } else {
      const auto instance = patternInstanceArguments(
          leftOpen ? left.type : right.type, leftOpen ? right.type : left.type);
      if (!instance)
        return false;
      (leftOpen ? rightArguments : leftArguments) = *instance;
    }
    if (leftArguments.size() != rightArguments.size())
      return false;
    for (std::size_t index = 0; index < leftArguments.size(); ++index)
      if (!self(self, Term{left.block, leftArguments[index]},
                Term{right.block, rightArguments[index]}))
        return false;
    return true;
  };
  for (std::size_t position = 0; position < patterns.size(); ++position)
    if (!unify(unify, Term{0, existing.patterns[position]},
               Term{1, patterns[position]}))
      // Exhaustion rejects a potentially overlapping block, never admits it.
      return exhausted;
  return true;
}

auto SemanticVisitor::Impl::protocolConceptOwner(
    const TypeRef &owner, const std::vector<std::string> &fromScope) const
    -> std::optional<ConceptId> {
  if (owner.qualifiedOwner) {
    return std::nullopt;
  }
  const std::optional<ConceptId> id = resolveConceptPath(owner.name, fromScope);
  if (!id || *id == 0 || *id > concepts.size() || !concepts[*id - 1].protocol) {
    return std::nullopt;
  }
  return id;
}

auto SemanticVisitor::Impl::associatedTypeProjection(
    ConceptId id, std::uint32_t member, std::vector<SemanticType> arguments,
    std::vector<SemanticType> familyArguments) const -> SemanticType {
  arguments.insert(arguments.end(), familyArguments.begin(),
                   familyArguments.end());
  SemanticType projection(SemanticType::TypeParameter, std::move(arguments));
  projection.projectionConcept = id;
  projection.projectionMember = member;
  return reduceAssociatedTypeProjection(std::move(projection));
}

auto SemanticVisitor::Impl::reduceAssociatedTypeProjection(
    SemanticType projection) const -> SemanticType {
  if (!projection.isAssociatedTypeProjection() ||
      projection.arguments.empty()) {
    return projection;
  }
  if (activeProjections.empty())
    projectionWork = 0;
  const auto charge = [&](const auto &self, const SemanticType &type) -> bool {
    if (++projectionWork > maximumProjectionWork)
      return false;
    for (const auto &argument : type.arguments)
      if (!self(self, argument))
        return false;
    return true;
  };
  if (activeProjections.size() >= maximumProjectionDepth ||
      !charge(charge, projection) ||
      std::find(activeProjections.begin(), activeProjections.end(),
                projection) != activeProjections.end())
    return SemanticType::Unknown;
  struct ProjectionScope {
    explicit ProjectionScope(const SemanticType &projection) {
      activeProjections.push_back(projection);
    }
    ~ProjectionScope() { activeProjections.pop_back(); }
    ProjectionScope(const ProjectionScope &) = delete;
    ProjectionScope &operator=(const ProjectionScope &) = delete;
  } scope(projection);
  const auto unknown = [&](const auto &self, const SemanticType &type) -> bool {
    return type == SemanticType::Unknown ||
           std::any_of(
               type.arguments.begin(), type.arguments.end(),
               [&](const auto &argument) { return self(self, argument); });
  };
  if (unknown(unknown, projection))
    return SemanticType::Unknown;
  const auto &conceptInfo = concepts[projection.projectionConcept - 1];
  const std::size_t ownerArity = conceptInfo.parameterIds.size();
  if (projection.projectionMember >=
          conceptInfo.associatedTypeParameters.size() ||
      projection.arguments.size() !=
          ownerArity +
              conceptInfo.associatedTypeParameters[projection.projectionMember]
                  .size())
    return projection;
  const std::vector<SemanticType> ownerArguments(
      projection.arguments.begin(), projection.arguments.begin() + ownerArity);
  const std::optional<ConformanceMatch> match =
      matchConformance(projection.projectionConcept, ownerArguments);
  if (!match) {
    return projection;
  }
  const RegisteredConformance &conformance =
      conformances[match->conformance - 1];
  if (projection.projectionMember >= conformance.associatedTypes.size()) {
    return SemanticType::Unknown;
  }
  GenericSubstitution substitution;
  for (std::size_t parameter = 0;
       parameter < conformance.genericParameters.size(); ++parameter) {
    substitution.types.emplace(conformance.genericParameters[parameter].id,
                               match->binding[parameter]);
  }
  const auto &familyParameters =
      conformance.associatedTypeParameters[projection.projectionMember];
  if (projection.arguments.size() != ownerArity + familyParameters.size())
    return SemanticType::Unknown;
  for (std::size_t parameter = 0; parameter < familyParameters.size();
       ++parameter)
    substitution.types.emplace(familyParameters[parameter].id,
                               projection.arguments[ownerArity + parameter]);
  SemanticType result = substituteType(
      conformance.associatedTypes[projection.projectionMember], substitution);
  return unknown(unknown, result) ? SemanticType::Unknown : result;
}

// The block whose functions are declared in fromScope, if any.
auto SemanticVisitor::Impl::enclosingConformance(
    const std::vector<std::string> &fromScope) const
    -> const RegisteredConformance * {
  if (fromScope.empty() ||
      !fromScope.back().starts_with("__gti_conformance_")) {
    return nullptr;
  }
  const auto found =
      std::find_if(conformances.begin(), conformances.end(),
                   [&](const RegisteredConformance &conformance) {
                     return conformance.functionScope == fromScope;
                   });
  return found == conformances.end() ? nullptr : &*found;
}

// Block types are in the block's parameter space. A block function names the
// same parameters through its own copies, found by name in its scope.
auto SemanticVisitor::Impl::blockScopeType(
    const RegisteredConformance &conformance, const SemanticType &type) const
    -> SemanticType {
  GenericSubstitution substitution;
  for (const GenericParameterInfo &parameter : conformance.genericParameters) {
    if (const std::optional<SemanticType> own =
            resolveTypeParameter(NamePath(parameter.name))) {
      substitution.types.emplace(parameter.id, *own);
    }
  }
  return substituteType(
      substituteType(type, substitution),
      GenericSubstitution{.types = instanceTypeSubstitution,
                          .values = instanceValueSubstitution});
}

// Inside a block's function its own associated types are transparent: an
// associated name, or a projection of the block's own pattern, is the
// block's `using` type.
auto SemanticVisitor::Impl::blockDeclaresAssociatedType(
    std::string_view name, const std::vector<std::string> &fromScope) const
    -> bool {
  const RegisteredConformance *conformance = enclosingConformance(fromScope);
  return conformance != nullptr &&
         memberIndex(concepts[conformance->conceptId - 1].associatedTypes, name)
             .has_value();
}

auto SemanticVisitor::Impl::blockAssociatedType(
    std::string_view name, const std::vector<std::string> &fromScope,
    const std::vector<SemanticType> &familyArguments) const
    -> std::optional<SemanticType> {
  const RegisteredConformance *conformance = enclosingConformance(fromScope);
  if (conformance == nullptr) {
    return std::nullopt;
  }
  const std::optional<std::uint32_t> member =
      memberIndex(concepts[conformance->conceptId - 1].associatedTypes, name);
  if (!member || *member >= conformance->associatedTypes.size()) {
    return std::nullopt;
  }
  const auto &parameters = conformance->associatedTypeParameters[*member];
  if (parameters.size() != familyArguments.size())
    return SemanticType::Unknown;
  GenericSubstitution substitution;
  for (std::size_t index = 0; index < parameters.size(); ++index)
    substitution.types.emplace(parameters[index].id, familyArguments[index]);
  return substituteType(
      blockScopeType(*conformance, conformance->associatedTypes[*member]),
      substitution);
}

auto SemanticVisitor::Impl::ownBlockProjection(
    ConceptId id, std::uint32_t member,
    const std::vector<SemanticType> &arguments,
    const std::vector<std::string> &fromScope,
    const std::vector<SemanticType> &familyArguments) const
    -> std::optional<SemanticType> {
  const RegisteredConformance *conformance = enclosingConformance(fromScope);
  if (conformance == nullptr || conformance->conceptId != id ||
      member >= conformance->associatedTypes.size() ||
      conformance->declaration->target().arguments.size() != arguments.size()) {
    return std::nullopt;
  }
  for (std::size_t position = 0; position < arguments.size(); ++position) {
    if (typeOf(conformance->declaration->target().arguments[position],
               fromScope) != arguments[position]) {
      return std::nullopt;
    }
  }
  return blockAssociatedType(concepts[id - 1].associatedTypes[member],
                             fromScope, familyArguments);
}

auto SemanticVisitor::Impl::protocolOperationType(
    ConceptId id, const SemanticType &type,
    const std::vector<SemanticType> &arguments) const -> SemanticType {
  const RegisteredConcept &conceptInfo = concepts[id - 1];
  GenericSubstitution substitution;
  for (std::size_t position = 0; position < conceptInfo.parameterIds.size() &&
                                 position < arguments.size();
       ++position) {
    substitution.types.emplace(conceptInfo.parameterIds[position],
                               arguments[position]);
  }
  return substituteType(type, substitution);
}

auto SemanticVisitor::Impl::protocolConformanceFailure(
    const AppliedConceptRequirement &requirement) const
    -> std::optional<ConstraintFailure> {
  const RegisteredConcept &conceptInfo = concepts[requirement.conceptId - 1];
  const SemanticType argument = requirement.arguments.empty()
                                    ? SemanticType::Unknown
                                    : requirement.arguments.front();
  ConstraintFailure failure{
      .parameter = requirement.syntax != nullptr &&
                           !requirement.syntax->arguments.empty()
                       ? requirement.syntax->arguments.front().name.last()
                   : requirement.syntax != nullptr
                       ? requirement.syntax->name.last()
                       : conceptInfo.declaration->name(),
      .argument = argument,
      .constraintName = requirement.syntax != nullptr
                            ? std::optional<NamePath>(requirement.syntax->name)
                            : std::nullopt,
      .application = requirement.syntax,
      .leafApplication = requirement.syntax,
      .applicationArgumentIndex = 0,
      .missingConformance = true,
      .conformanceArguments = requirement.arguments,
      .conceptExplanation = conceptInfo.explanation()};
  if (requirement.arguments.size() != conceptInfo.parameterIds.size()) {
    return failure;
  }
  if (activeConformanceRequirements.empty())
    conformanceRequirementWork = 0;
  const auto charge = [&](const auto &self, const SemanticType &type) -> bool {
    if (++conformanceRequirementWork > maximumProjectionWork)
      return false;
    for (const auto &argument : type.arguments)
      if (!self(self, argument))
        return false;
    return true;
  };
  const bool withinBudget =
      std::all_of(requirement.arguments.begin(), requirement.arguments.end(),
                  [&](const auto &type) { return charge(charge, type); });
  const auto key = std::pair{requirement.conceptId, requirement.arguments};
  if (!withinBudget ||
      activeConformanceRequirements.size() >= maximumProjectionDepth ||
      std::find(activeConformanceRequirements.begin(),
                activeConformanceRequirements.end(),
                key) != activeConformanceRequirements.end()) {
    failure.missingConformance = false;
    failure.expressionFailure =
        "Conformance requirements are cyclic or exceed the nesting limit or "
        "type-expansion budget.";
    return failure;
  }
  activeConformanceRequirements.push_back(key);
  struct RequirementScope {
    decltype(activeConformanceRequirements) &active;
    ~RequirementScope() { active.pop_back(); }
  } activeScope{activeConformanceRequirements};
  const std::optional<ConformanceMatch> match =
      matchConformance(requirement.conceptId, requirement.arguments);
  if (!match) {
    return failure;
  }
  const RegisteredConformance &conformance =
      conformances[match->conformance - 1];
  if (auto constraint = firstConstraintFailure(conformance.genericParameters,
                                               match->binding)) {
    if (failure.conceptExplanation)
      constraint->conceptExplanation = failure.conceptExplanation;
    return constraint;
  }
  GenericSubstitution substitution;
  for (std::size_t index = 0; index < conformance.genericParameters.size();
       ++index) {
    substitution.types.emplace(conformance.genericParameters[index].id,
                               match->binding[index]);
  }
  auto requirements = conformance.requirements;
  for (auto &nested : requirements) {
    for (auto &argument : nested.arguments)
      argument = substituteType(argument, substitution);
  }
  if (auto constraint = firstRequirementFailure(requirements))
    return constraint;
  if (const auto operation =
          protocolBorrowContractFailure(conformance, match->binding)) {
    failure.missingConformance = false;
    failure.conformanceBorrowOperation =
        conceptInfo.operations[*operation].declaration->name();
    return failure;
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::protocolBorrowContractFailure(
    const RegisteredConformance &conformance,
    const std::vector<SemanticType> &binding) const
    -> std::optional<std::size_t> {
  const auto &operations = concepts[conformance.conceptId - 1].operations;
  for (std::size_t index = 0; index < operations.size(); ++index) {
    const auto &operation = operations[index];
    if (!operation.returnBorrowParameter)
      continue;
    if (index >= conformance.operations.size() ||
        conformance.operations[index].overloads.size() != 1)
      return index;
    const auto &candidate = conformance.operations[index].overloads.front();
    const auto &parameters = candidate.record().genericParameters;
    if (parameters.size() != binding.size())
      return index;
    GenericSubstitution substitution;
    for (std::size_t parameter = 0; parameter < parameters.size(); ++parameter)
      substitution.types.emplace(parameters[parameter].id, binding[parameter]);
    const auto returnType = substituteType(candidate.returnType, substitution);
    if (returnType == SemanticType::Unknown)
      return index;
    // An open result may become a reference. Require the declared dependency
    // already; concrete analysis still verifies its exact origins and access.
    if (returnType.kind != SemanticType::Reference &&
        !containsOpenTypeParameter(returnType))
      continue;
    const auto *function = candidate.declaration;
    const auto parameter = *operation.returnBorrowParameter;
    const std::optional<std::size_t> declared =
        function ? declaredContractParameter(*function, candidate.returnType,
                                             candidate.parameterTypes)
                 : std::nullopt;
    if (!declared || *declared != parameter)
      return index;
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::validateAssociatedTypeArguments(
    const TypeRef &type, ConceptId id, std::uint32_t member) -> bool {
  const auto before = diagnostics.size();
  const auto &parameters = concepts[id - 1].associatedTypeParameters[member];
  if (type.arguments.size() != parameters.size()) {
    reportConformanceError(type.name.last(),
                           "Associated type '" + type.name.last().lexeme +
                               "' takes " + std::to_string(parameters.size()) +
                               " type arguments.");
    return false;
  }
  std::vector<SemanticType> arguments;
  for (const TypeRef &argument : type.arguments) {
    if (argument.genericArgumentSyntax == GenericArgumentSyntax::Value ||
        argument.packExpansion) {
      reportConformanceError(
          argument.name.last(),
          "Associated type families require individual type arguments.");
      return false;
    }
    validateType(argument);
    arguments.push_back(typeOf(argument));
  }
  if (const auto failure = firstConstraintFailure(parameters, arguments))
    reportConstraintFailure(type.name.last(), *failure);
  return diagnostics.size() == before;
}

auto SemanticVisitor::Impl::validateAssociatedTypePath(const TypeRef &type,
                                                       ConceptId id) -> void {
  const TypeRef &owner = *type.qualifiedOwner;
  const RegisteredConcept &conceptInfo = concepts[id - 1];
  for (const TypeRef &argument : owner.arguments) {
    validateType(argument);
  }
  const Token &site = type.name.last();
  if (site.completion) {
    captureQualifiedCompletion(type.name, type.qualifiedOwner.get(), true);
    return;
  }
  const std::size_t arity = conceptInfo.parameterIds.size();
  if (owner.arguments.size() != arity) {
    reportConformanceError(site, "Concept '" + conceptInfo.qualifiedName +
                                     "' takes " + std::to_string(arity) +
                                     " type argument" +
                                     (arity == 1 ? "" : "s") + ".");
    return;
  }
  const auto member = memberIndex(conceptInfo.associatedTypes, site.lexeme);
  if (!member) {
    reportConformanceError(site, "Concept '" + conceptInfo.qualifiedName +
                                     "' has no associated type '" +
                                     site.lexeme + "'.");
    return;
  }
  if (!validateAssociatedTypeArguments(type, id, *member))
    return;
  if (deferringTypeAliasConstraints)
    return;
  std::vector<SemanticType> arguments;
  for (const TypeRef &argument : owner.arguments) {
    arguments.push_back(typeOf(argument));
    if (arguments.back() == SemanticType::Unknown) {
      return;
    }
  }
  const std::string application = applicationText(
      conceptInfo.qualifiedName, arguments,
      [&](const SemanticType &argument) { return typeSpelling(argument); });
  if (std::any_of(arguments.begin(), arguments.end(),
                  [&](const SemanticType &argument) {
                    return containsOpenTypeParameter(argument);
                  })) {
    if (firstConceptApplicationFailure(
            {.conceptId = id, .arguments = arguments})) {
      reportConformanceError(site, "'" + application + "::" + site.lexeme +
                                       "' requires 'requires " + application +
                                       "' on the enclosing declaration.");
      return;
    }
    if (typeOf(type) == SemanticType::Unknown)
      reportConformanceError(site, "Associated type application is unresolved, "
                                   "cyclic, or exceeds the projection limit.");
    return;
  }
  // The selected block must also accept the arguments, exactly as
  // `requires` checks it, so a type cannot name an associated type through
  // a block whose constraints it fails.
  const std::optional<ConstraintFailure> failure =
      protocolConformanceFailure({.conceptId = id, .arguments = arguments});
  if (failure && failure->missingConformance) {
    reportConformanceError(site, "No conformance block 'for concept " +
                                     application + "' is declared.");
  } else if (failure) {
    reportConstraintFailure(site, *failure);
  } else if (typeOf(type) == SemanticType::Unknown) {
    reportConformanceError(site, "Associated type application is unresolved, "
                                 "cyclic, or exceeds the projection limit.");
  }
}

auto SemanticVisitor::Impl::protocolOperationTarget(const QualifiedName &callee)
    const -> std::optional<ProtocolOperationTarget> {
  if (!callee.ownerType()) {
    return std::nullopt;
  }
  const TypeRef &owner = *callee.ownerType();
  const std::optional<ConceptId> id =
      protocolConceptOwner(owner, currentNamespace);
  if (!id || owner.arguments.size() != concepts[*id - 1].parameterIds.size()) {
    return std::nullopt;
  }
  std::vector<SemanticType> arguments;
  for (const TypeRef &argument : owner.arguments) {
    arguments.push_back(substituteType(
        typeOf(argument),
        GenericSubstitution{.types = instanceTypeSubstitution,
                            .values = instanceValueSubstitution}));
  }
  const std::optional<ConformanceMatch> match =
      matchConformance(*id, arguments);
  if (!match) {
    return std::nullopt;
  }
  const RegisteredConformance &conformance =
      conformances[match->conformance - 1];
  if (protocolBorrowContractFailure(conformance, match->binding))
    return std::nullopt;
  const std::optional<std::size_t> operation =
      operationIndex(concepts[*id - 1].operations, callee.name().last().lexeme);
  if (!operation || *operation >= conformance.operations.size() ||
      conformance.operations[*operation].overloads.empty()) {
    return std::nullopt;
  }
  return ProtocolOperationTarget{.symbol = conformance.operations[*operation],
                                 .typeArguments = match->binding};
}

// Returns true when the call is fully analyzed here: an error, or a call
// through `requires C<T>` in a generic body. A concrete operand continues on
// the ordinary call path with the selected block function.
auto SemanticVisitor::Impl::analyzeProtocolOperationCall(
    const Call &expr, const QualifiedName &callee, ConceptId id) -> bool {
  const TypeRef &owner = *callee.ownerType();
  const RegisteredConcept &conceptInfo = concepts[id - 1];
  const auto fail = [&]() {
    for (const ExprPtr &argument : expr.arguments()) {
      analyze(argument);
    }
    currentType = SemanticType::Unknown;
    return true;
  };
  for (const TypeRef &argument : owner.arguments) {
    validateType(argument);
  }
  const Token &site = callee.name().last();
  const std::size_t arity = conceptInfo.parameterIds.size();
  if (owner.arguments.size() != arity) {
    reportConformanceError(site, "Concept '" + conceptInfo.qualifiedName +
                                     "' takes " + std::to_string(arity) +
                                     " type argument" +
                                     (arity == 1 ? "" : "s") + ".");
    return fail();
  }
  if (!expr.typeArguments().empty()) {
    reportConformanceError(
        site, "A concept operation takes no explicit generic arguments.");
    return fail();
  }
  const std::optional<std::size_t> index =
      operationIndex(conceptInfo.operations, site.lexeme);
  if (!index) {
    reportConformanceError(site, "Concept '" + conceptInfo.qualifiedName +
                                     "' has no operation '" + site.lexeme +
                                     "'.");
    return fail();
  }
  std::vector<SemanticType> arguments;
  for (const TypeRef &argument : owner.arguments) {
    arguments.push_back(substituteType(
        typeOf(argument),
        GenericSubstitution{.types = instanceTypeSubstitution,
                            .values = instanceValueSubstitution}));
    if (arguments.back() == SemanticType::Unknown) {
      return fail();
    }
  }
  const std::string application = applicationText(
      conceptInfo.qualifiedName, arguments,
      [&](const SemanticType &argument) { return typeSpelling(argument); });
  if (std::none_of(arguments.begin(), arguments.end(),
                   [&](const SemanticType &argument) {
                     return containsOpenTypeParameter(argument);
                   })) {
    if (const auto match = matchConformance(id, arguments)) {
      const auto &conformance = conformances[match->conformance - 1];
      if (const auto failed =
              protocolBorrowContractFailure(conformance, match->binding)) {
        const auto &operation = conceptInfo.operations[*failed];
        reportConformanceError(
            site,
            "Operation '" + operation.name +
                "' must preserve the concept's result region parameter "
                "contract for its concrete reference result.",
            &operation.declaration->name(), "Operation declared here.");
        return fail();
      }
    }
    // Preserve the direct operation's precise signature diagnostic above.
    // An invalid contract reached through a nested requirement instead makes
    // that requirement unsatisfied and keeps its constraint provenance here.
    if (const auto failure = protocolConformanceFailure(
            {.conceptId = id, .arguments = arguments});
        failure && !failure->missingConformance) {
      reportConstraintFailure(site, *failure);
      return fail();
    }
    if (!protocolOperationTarget(callee)) {
      reportConformanceError(site, "No conformance block 'for concept " +
                                       application + "' is declared.");
      return fail();
    }
    return false;
  }
  if (firstConceptApplicationFailure(
          {.conceptId = id, .arguments = arguments})) {
    reportConformanceError(site, "Calling '" + application +
                                     "::" + site.lexeme +
                                     "' requires 'requires " + application +
                                     "' on the enclosing declaration.");
    return fail();
  }

  // Through the requirement: check the arguments against the declared
  // signature. Each concrete instance resolves the block function itself.
  const RegisteredConcept::ProtocolOperation &operation =
      conceptInfo.operations[*index];
  std::vector<SemanticType> parameterTypes;
  parameterTypes.reserve(operation.parameterTypes.size());
  for (const SemanticType &parameter : operation.parameterTypes) {
    parameterTypes.push_back(protocolOperationType(id, parameter, arguments));
  }
  const SemanticType returnType =
      protocolOperationType(id, operation.returnType, arguments);
  if (expr.arguments().size() != parameterTypes.size()) {
    report(expr.paren(),
           "Function expects " + std::to_string(parameterTypes.size()) +
               " argument" + (parameterTypes.size() == 1 ? "" : "s") +
               " but received " + std::to_string(expr.arguments().size()) + ".",
           "GTI-S2005");
    return fail();
  }
  bool valid = true;
  for (std::size_t position = 0; position < parameterTypes.size(); ++position) {
    const SemanticType actual = analyze(expr.arguments()[position]);
    if (actual == SemanticType::Unknown) {
      valid = false;
      continue;
    }
    if (!callArgumentMatches(parameterTypes[position], actual,
                             expr.arguments()[position])) {
      report(expressionToken(expr.arguments()[position]),
             "Argument " + std::to_string(position + 1) + " of '" +
                 site.lexeme + "' has type '" + typeSpelling(actual) +
                 "' but the operation expects '" +
                 typeSpelling(parameterTypes[position]) + "'.",
             "GTI-S2005");
      valid = false;
    }
  }
  if (valid) {
    ResolvedCallInfo selected{.returnType = returnType,
                              .parameterTypes = parameterTypes};
    const auto inferred = functionReturnBorrowSummary(
        returnType, parameterTypes, 0, false, IntrinsicKind::None);
    selected.borrowOrigin = inferred.origin;
    selected.borrowArgument = inferred.parameter;
    selected.borrowAccess = inferred.access;
    selected.borrowArguments = inferred.parameters;
    if (returnType.kind == SemanticType::Reference &&
        operation.returnBorrowParameter) {
      selected.borrowOrigin = BorrowOriginKind::Argument;
      selected.borrowArgument = *operation.returnBorrowParameter;
      selected.borrowAccess = returnType.referenceAccess;
    }
    semanticModel.record(expr, std::move(selected));
  }
  currentType = !valid ? SemanticType::Unknown
                : returnType.kind == SemanticType::Reference &&
                        returnType.arguments.size() == 1
                    ? returnType.arguments.front()
                    : returnType;
  return true;
}

auto SemanticVisitor::Impl::visitConformanceDecl(const ConformanceDecl &stmt)
    -> void {
  const DeclarationOrderScope declarationOrder{*this, stmt};
  validateConformanceTypes(stmt);
  const auto found =
      std::find_if(conformances.begin(), conformances.end(),
                   [&](const RegisteredConformance &conformance) {
                     return conformance.declaration == &stmt;
                   });
  if (found == conformances.end()) {
    return;
  }
  const RegisteredConcept &conceptInfo = concepts[found->conceptId - 1];
  semanticModel.recordOccurrence(
      {.sourceUnit = currentSourceUnit,
       .span = tokenSpan(stmt.target().name.last()),
       .kind = SemanticOccurrenceKind::Symbol,
       .symbol = conceptInfo.symbol,
       .roles = OccurrenceRole::Reference | OccurrenceRole::TypeUse,
       .name = stmt.target().name.last().lexeme});
}

} // namespace lang
