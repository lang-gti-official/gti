// RFC 0004 signature lifetime contracts.
//
// Lifetimes never reach SemanticType: the parser moves every lifetime
// argument out of a type's argument list and `outlives<...>` out of the
// type-level requirement expression. A declaration's lifetime contract is
// therefore read from its written signature here, and translated into the
// core borrow facts semantics publishes. Body-local
// lifetime validity is not decided here (see docs/architecture/mir.md).

#include "semantic_analyzer_impl.h"

#include <algorithm>
#include <functional>

namespace lang {

namespace {

// Every region name written in a type: its reference region and the lifetime
// arguments of it and its nested type arguments.
void collectRegionNames(const TypeRef &type, std::vector<std::string> &names) {
  if (type.referenceLifetime &&
      type.referenceLifetime->name.kind == TokenKind::IDENTIFIER)
    names.push_back(type.referenceLifetime->name.lexeme);
  for (const auto &argument : type.lifetimeArguments)
    if (argument.name.segments.size() == 1)
      names.push_back(argument.name.last().lexeme);
  for (const auto &argument : type.arguments)
    collectRegionNames(argument, names);
}

// The single region a result names, from the reference or its first lifetime
// argument; empty when the result elides every region.
std::optional<Token> resultRegion(const TypeRef &result) {
  if (result.referenceLifetime)
    return result.referenceLifetime->name;
  if (!result.lifetimeArguments.empty() &&
      result.lifetimeArguments.front().name.segments.size() == 1)
    return result.lifetimeArguments.front().name.last();
  // A region written inside a type argument, as in `Result<int&<a>, E>`,
  // is the region of the reference the result carries.
  for (const TypeRef &argument : result.arguments)
    if (auto nested = resultRegion(argument))
      return nested;
  return std::nullopt;
}

// The region one `outlives` argument names: a bare region, or a type's
// written reference region (`int&<a>`) or first lifetime argument.
std::optional<std::string> argumentRegion(const TypeRef &argument) {
  if (argument.referenceLifetime)
    return argument.referenceLifetime->name.lexeme;
  // A raw pointer carries no region: `outlives<T*, r>` holds for every T and
  // states nothing about its pointee.
  if (!argument.pointers.empty() && !argument.reference)
    return std::nullopt;
  if (!argument.lifetimeArguments.empty() &&
      argument.lifetimeArguments.front().name.segments.size() == 1)
    return argument.lifetimeArguments.front().name.last().lexeme;
  if (argument.name.segments.size() == 1 && !argument.reference &&
      argument.arguments.empty())
    return argument.name.last().lexeme;
  return std::nullopt;
}

bool contains(const std::vector<std::string> &names, const std::string &name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

// The position among a function's type parameters (its explicit type
// arguments) of the one `type` names bare, by value or by reference.
std::optional<std::size_t> typeParameterPosition(const FunctionDecl &function,
                                                 const TypeRef &type) {
  if (type.name.segments.size() != 1 || !type.arguments.empty() ||
      !type.lifetimeArguments.empty())
    return std::nullopt;
  std::size_t position = 0;
  for (const auto &parameter : function.genericParameters()) {
    if (parameter.lifetimeKeyword)
      continue;
    if (parameter.name.lexeme == type.name.last().lexeme) {
      if (parameter.pack || parameter.valueType)
        return std::nullopt;
      return position;
    }
    ++position;
  }
  return std::nullopt;
}

using Relations = std::vector<std::pair<std::string, std::string>>;

// Whether `longer` outlives `shorter` under `relations`: by identity,
// through a chain of relations, or through `static`, which outlives all.
bool outlivesUnder(const Relations &relations, const std::string &longer,
                   const std::string &shorter) {
  if (longer == shorter || longer == "static")
    return true;
  std::vector<std::string> reached{longer};
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto &[from, to] : relations)
      if (contains(reached, from) && !contains(reached, to)) {
        reached.push_back(to);
        grew = true;
      }
  }
  return contains(reached, shorter) || contains(reached, "static");
}

// The region one lifetime position names; empty when elided (`_` included).
std::optional<std::string> writtenRegion(const TypeRef &argument) {
  if (argument.name.segments.size() != 1)
    return std::nullopt;
  const std::string &name = argument.name.last().lexeme;
  if (name == "_")
    return std::nullopt;
  return name;
}

std::optional<std::string>
writtenReferenceRegion(const std::optional<LifetimeArgument> &region) {
  if (!region || region->name.lexeme == "_")
    return std::nullopt;
  return region->name.lexeme;
}

// The bounds a class's fields imply between its type and lifetime
// parameters, as (type position, lifetime position): a field written
// `X<..T..>&<a>` holds a reference valid for `a` to a value of T, so a
// well-formed application requires T's argument to outlive a's (Rust's
// implied bounds of a struct with `&'a T`).
std::vector<std::pair<std::size_t, std::size_t>>
classOutlivesBounds(const ClassDecl &declaration) {
  std::vector<std::pair<std::size_t, std::size_t>> bounds;
  if (!declaration.genericArgumentPatterns().empty())
    return bounds;
  const auto &types = declaration.genericParameters();
  const auto lifetimes = declaration.lifetimeParameters();
  const auto typeIndex =
      [&](const std::string &name) -> std::optional<std::size_t> {
    for (std::size_t index = 0; index < types.size(); ++index)
      if (!types[index].valueType && types[index].name.lexeme == name)
        return index;
    return std::nullopt;
  };
  const auto lifetimeIndex =
      [&](const std::string &name) -> std::optional<std::size_t> {
    for (std::size_t index = 0; index < lifetimes.size(); ++index)
      if (lifetimes[index].name.lexeme == name)
        return index;
    return std::nullopt;
  };
  const auto mentioned = [&](const auto &self, const TypeRef &type,
                             std::vector<std::size_t> &found) -> void {
    if (type.name.segments.size() == 1)
      if (const auto index = typeIndex(type.name.last().lexeme))
        found.push_back(*index);
    for (const auto &argument : type.arguments)
      self(self, argument, found);
  };
  const auto visit = [&](const auto &self, const TypeRef &type) -> void {
    if (const auto region = writtenReferenceRegion(type.referenceLifetime))
      if (const auto lifetime = lifetimeIndex(*region)) {
        std::vector<std::size_t> found;
        mentioned(mentioned, type, found);
        for (const auto index : found)
          bounds.emplace_back(index, *lifetime);
      }
    for (const auto &argument : type.arguments)
      self(self, argument);
  };
  for (const auto &member : declaration.members())
    if (const auto *field = stmtAs<VariableDecl>(member.get()))
      visit(visit, field->type());
  return bounds;
}

} // namespace

auto SemanticVisitor::Impl::explicitLifetimeResult(
    const FunctionDecl &syntax, std::span<const SemanticType> parameterTypes,
    ClassId ownerClass) const -> ExplicitLifetimeResult {
  ExplicitLifetimeResult result;
  const auto region = resultRegion(syntax.returnType());
  if (!region)
    return result;
  const std::string &name = region->lexeme;
  if (region->kind == TokenKind::THIS || name == "this") {
    result.kind = ExplicitLifetimeResult::Kind::This;
    return result;
  }
  if (region->kind == TokenKind::STATIC || name == "static") {
    result.kind = ExplicitLifetimeResult::Kind::Static;
    return result;
  }
  if (name == "_")
    return result; // An explicit inference request is still elision.
  result.kind = ExplicitLifetimeResult::Kind::Region;
  result.region = name;

  // A region bound by the enclosing class is a stored region: the receiver's
  // fields that name it supply the result, never the receiver borrow itself.
  if (ownerClass != 0) {
    const auto *declaration = classInfo(ownerClass).declaration;
    if (declaration != nullptr) {
      for (const auto &parameter : declaration->lifetimeParameters())
        if (parameter.name.lexeme == name)
          result.classBinder = true;
      // A class argument pattern such as `int&<source>` binds `source`.
      std::vector<std::string> patternRegions;
      for (const auto &pattern : declaration->genericArgumentPatterns())
        collectRegionNames(pattern, patternRegions);
      if (contains(patternRegions, name))
        result.classBinder = true;
      if (result.classBinder) {
        result.classStoresRegion = !declaration->bases().empty();
        for (const auto &member : declaration->members())
          if (const auto *field = stmtAs<VariableDecl>(member.get())) {
            std::vector<std::string> names;
            collectRegionNames(field->type(), names);
            if (contains(names, name))
              result.classStoresRegion = true;
          }
      }
    }
  }

  // Regions that outlive the result's region also supply it.
  std::vector<std::string> suppliers{name};
  // `outlives<longer, shorter>` pairs, written directly or through a named
  // concept whose definition states them over its lifetime parameters.
  const auto regionPair = [](const ConceptApplication &requirement) {
    std::vector<std::string> pair;
    for (const auto &argument : requirement.arguments)
      if (argument.name.segments.size() == 1)
        pair.push_back(argument.name.last().lexeme);
    for (const auto &argument : requirement.arguments)
      collectRegionNames(argument, pair);
    return pair;
  };
  // Relations every alternative holds, plus each alternative's own.
  std::vector<std::pair<std::string, std::string>> outlives;
  std::vector<std::vector<std::pair<std::string, std::string>>> alternatives;
  if (const auto &clause = syntax.requiresClause()) {
    for (const auto &requirement : clause->expression.lifetimeRequirements)
      if (const auto pair = regionPair(requirement); pair.size() >= 2)
        outlives.emplace_back(pair[0], pair[1]);
    for (const auto &alternative : clause->expression.lifetimeAlternatives) {
      auto &relations = alternatives.emplace_back();
      for (const auto &requirement : alternative)
        if (const auto pair = regionPair(requirement); pair.size() >= 2)
          relations.emplace_back(pair[0], pair[1]);
    }
    for (const auto &application : clause->expression.applications) {
      auto id = resolveConceptPath(application.name, currentNamespace);
      if (!id)
        id = resolveConceptPathGlobally(application.name, currentNamespace);
      const ConceptDecl *named = id && *id <= concepts.size()
                                     ? concepts[*id - 1].declaration
                                     : nullptr;
      if (named == nullptr)
        continue;
      const auto parameters = named->lifetimeParameters();
      const auto arguments = regionPair(application);
      const auto rename = [&](const std::string &region) -> std::string {
        for (std::size_t index = 0;
             index < parameters.size() && index < arguments.size(); ++index)
          if (parameters[index].name.lexeme == region)
            return arguments[index];
        return region;
      };
      for (const auto &requirement :
           named->constraintExpression().lifetimeRequirements)
        if (const auto pair = regionPair(requirement); pair.size() >= 2)
          outlives.emplace_back(rename(pair[0]), rename(pair[1]));
    }
  }
  // A region supplies the result when, in every alternative, it outlives
  // the result's region through a chain of relations.
  if (alternatives.empty())
    alternatives.emplace_back();
  const auto outlivesIn = [&](const auto &relations, const std::string &from) {
    std::vector<std::string> reached{from};
    for (bool grew = true; grew;) {
      grew = false;
      for (const auto &[longer, shorter] : relations)
        if (contains(reached, longer) && !contains(reached, shorter)) {
          reached.push_back(shorter);
          grew = true;
        }
    }
    return contains(reached, name);
  };
  std::vector<std::string> candidates;
  for (const auto &[longer, shorter] : outlives)
    candidates.push_back(longer);
  for (const auto &relations : alternatives)
    for (const auto &[longer, shorter] : relations)
      candidates.push_back(longer);
  for (const auto &candidate : candidates) {
    if (contains(suppliers, candidate))
      continue;
    const bool always = std::all_of(
        alternatives.begin(), alternatives.end(), [&](const auto &relations) {
          auto all = outlives;
          all.insert(all.end(), relations.begin(), relations.end());
          return outlivesIn(all, candidate);
        });
    if (always)
      suppliers.push_back(candidate);
  }

  // Expanded parameter positions, so the index agrees with MIR's bindings.
  std::vector<SemanticType> expanded;
  for (const SemanticType &type : parameterTypes)
    SemanticType::appendExpandedArgument(expanded, type);
  const auto &parameters = syntax.parameters();
  std::size_t position = 0;
  for (std::size_t index = 0;
       index < parameters.size() && index < parameterTypes.size(); ++index) {
    // A pack's lanes are what the fixed formals leave, whether the types
    // arrive grouped or already expanded.
    const std::size_t width =
        parameters[index].pack ? expanded.size() - (parameters.size() - 1) : 1;
    std::vector<std::string> names;
    collectRegionNames(parameters[index].type, names);
    const bool supplies = std::any_of(names.begin(), names.end(),
                                      [&](const std::string &candidate) {
                                        return contains(suppliers, candidate);
                                      });
    if (supplies)
      for (std::size_t element = position;
           element < position + width && element < expanded.size(); ++element)
        result.parameters.push_back(element);
    position += width;
  }
  return result;
}

auto SemanticVisitor::Impl::declaredStores(const FunctionDecl &syntax,
                                           ClassId ownerClass) const
    -> std::vector<DeclaredStore> {
  const auto &parameters = syntax.parameters();
  // A pack's lanes have no fixed index here; its callee's body still answers.
  if (std::any_of(parameters.begin(), parameters.end(),
                  [](const Parameter &parameter) { return parameter.pack; }))
    return {};
  struct Input {
    // Regions of what the input holds, and of the reference that passes it.
    std::vector<std::string> held;
    std::optional<std::string> reference;
    // Type parameters carry regions of their own.
    std::vector<std::string> types;
    bool destination = false;
    bool readOnly = false;
  };
  const ClassDecl *owner =
      ownerClass != 0 ? classInfo(ownerClass).declaration : nullptr;
  std::vector<std::string> generic;
  const auto addGeneric = [&](const auto &declared) {
    for (const auto &parameter : declared)
      if (!parameter.lifetimeKeyword && !parameter.valueType)
        generic.push_back(parameter.name.lexeme);
  };
  addGeneric(syntax.genericParameters());
  if (owner != nullptr)
    addGeneric(owner->genericParameters());
  const auto typeNames = [&](const auto &self, const TypeRef &type,
                             std::vector<std::string> &names) -> void {
    if (type.name.segments.size() == 1 &&
        contains(generic, type.name.last().lexeme))
      names.push_back(type.name.last().lexeme);
    for (const TypeRef &argument : type.arguments)
      self(self, argument, names);
  };
  std::vector<Input> inputs(parameters.size() + 1);
  if (owner != nullptr && !syntax.isStatic()) {
    Input &receiver = inputs.front();
    for (const auto &parameter : owner->lifetimeParameters())
      receiver.held.push_back(parameter.name.lexeme);
    for (const auto &pattern : owner->genericArgumentPatterns())
      collectRegionNames(pattern, receiver.held);
    for (const auto &parameter : owner->genericParameters())
      if (!parameter.lifetimeKeyword && !parameter.valueType)
        receiver.types.push_back(parameter.name.lexeme);
    receiver.destination =
        syntax.receiverMutability() == ReceiverMutability::Mutable;
  }
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    Input &input = inputs[index + 1];
    TypeRef type = parameters[index].type;
    input.reference = writtenReferenceRegion(type.referenceLifetime);
    type.referenceLifetime.reset();
    collectRegionNames(type, input.held);
    std::erase(input.held, "_");
    typeNames(typeNames, type, input.types);
    input.readOnly =
        type.reference && parameters[index].mutability == Mutability::Immutable;
    input.destination =
        type.reference && parameters[index].mutability == Mutability::Mutable;
  }
  const auto alternatives =
      declaredOutlivesAlternatives(syntax.requiresClause());
  const auto covers = [&](const std::string &source, const Input &destination) {
    return std::any_of(destination.held.begin(), destination.held.end(),
                       [&](const std::string &held) {
                         return std::all_of(
                             alternatives.begin(), alternatives.end(),
                             [&](const Relations &relations) {
                               return outlivesUnder(relations, source, held);
                             });
                       });
  };
  std::vector<DeclaredStore> stores;
  for (std::size_t to = 0; to < inputs.size(); ++to) {
    const Input &destination = inputs[to];
    if (!destination.destination || destination.held.empty())
      continue;
    for (std::size_t from = 0; from < inputs.size(); ++from) {
      // A destination may always rearrange what it already holds.
      if (from == to)
        continue;
      const Input &source = inputs[from];
      const bool held = std::any_of(source.held.begin(), source.held.end(),
                                    [&](const std::string &region) {
                                      return covers(region, destination);
                                    });
      const bool typed = std::any_of(source.types.begin(), source.types.end(),
                                     [&](const std::string &name) {
                                       return contains(destination.types, name);
                                     });
      const bool borrowed =
          source.reference && covers(*source.reference, destination);
      stores.push_back({.destination = to,
                        .source = from,
                        .permitted = held || typed || borrowed,
                        .assumed = held || borrowed,
                        .referent = borrowed && source.readOnly});
    }
  }
  return stores;
}

auto SemanticVisitor::Impl::resultBorrowsOnlyStoredRegions(
    const FunctionDecl &syntax, ClassId ownerClass, bool elidedPositions) const
    -> bool {
  if (ownerClass == 0)
    return false;
  const auto *declaration = classInfo(ownerClass).declaration;
  if (declaration == nullptr)
    return false;
  // The regions the receiver stores, and `static`, outlive any one receiver
  // borrow; `this`, `_` and a method's own binder do not.
  std::vector<std::string> external{"static"};
  for (const auto &parameter : declaration->lifetimeParameters())
    external.push_back(parameter.name.lexeme);
  for (const auto &pattern : declaration->genericArgumentPatterns())
    collectRegionNames(pattern, external);
  bool written = false;
  const auto externalRegion = [&](const std::string &name) {
    written = true;
    return contains(external, name);
  };
  const auto covered = [&](const auto &self, const TypeRef &type) -> bool {
    if (type.reference &&
        (!type.referenceLifetime ||
         !externalRegion(type.referenceLifetime->name.lexeme)))
      return false;
    for (const auto &argument : type.lifetimeArguments)
      if (argument.name.segments.size() != 1 ||
          !externalRegion(argument.name.last().lexeme))
        return false;
    if (elidedPositions && !type.reference && type.lifetimeArguments.empty()) {
      // A position written without regions elides them to the receiver
      // unless its borrowed state comes only through its type arguments.
      const SemanticType resolved = typeOf(type);
      if (resolved.kind == SemanticType::Class && resolved.classId != 0)
        if (const auto *owner = classInfo(resolved.classId).declaration;
            owner != nullptr && !owner->lifetimeParameters().empty())
          return false;
      if (containsBorrowedState(resolved) &&
          std::none_of(type.arguments.begin(), type.arguments.end(),
                       [&](const TypeRef &argument) {
                         return containsBorrowedState(typeOf(argument));
                       }))
        return false;
    }
    for (const TypeRef &argument : type.arguments)
      if (!self(self, argument))
        return false;
    return true;
  };
  return covered(covered, syntax.returnType()) && written;
}

auto SemanticVisitor::Impl::constructorLifetimeSuppliers(
    const ClassDecl &owner, const ConstructorDecl &constructor) const
    -> std::vector<std::size_t> {
  std::vector<std::string> classRegions;
  for (const auto &parameter : owner.lifetimeParameters())
    classRegions.push_back(parameter.name.lexeme);
  for (const auto &pattern : owner.genericArgumentPatterns())
    collectRegionNames(pattern, classRegions);
  std::vector<std::size_t> suppliers;
  if (classRegions.empty())
    return suppliers;
  const auto &parameters = constructor.parameters();
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    if (parameters[index].pack)
      return {};
    std::vector<std::string> names;
    collectRegionNames(parameters[index].type, names);
    if (std::any_of(names.begin(), names.end(), [&](const std::string &name) {
          return contains(classRegions, name);
        }))
      suppliers.push_back(index);
  }
  return suppliers;
}

auto SemanticVisitor::Impl::validateSignatureRegions(
    const FunctionDecl &syntax, const FunctionInfo &function) -> void {
  for (const auto &parameter : syntax.parameters())
    validateWrittenPatternRegions(parameter.type, parameter.name);
  validateWrittenPatternRegions(syntax.returnType(), syntax.name());
  // RFC 0004 elision: an omitted result region uses the sole eligible input
  // (or a method's receiver). With several, the result is ambiguous and needs
  // a declared relationship (Rust E0106). The legacy body inference reports
  // the same programs from their bodies.
  // A by-value result carrying borrowed state elides its regions the same
  // way when none is written.
  const TypeRef &written = syntax.returnType();
  const bool elidedReference = written.reference && !written.referenceLifetime;
  const bool elidedCarrier = !written.reference &&
                             written.lifetimeArguments.empty() &&
                             containsBorrowedState(function.returnType);
  // An out-of-class definition repeats a declaration whose signature, not
  // the definition's spelling, states the contract.
  const bool separateDefinition =
      function.declaration != nullptr && function.declaration != &syntax;
  // An async call's task is supplied by every borrowing parameter (draft RFC
  // 0015): its region is their union, never an elision among them. So is the
  // task a synchronous function relays.
  if (!separateDefinition && !syntax.isAsync() && !relaysTask(function) &&
      (function.ownerClass == 0 || function.staticMember) &&
      (elidedReference || elidedCarrier) &&
      std::none_of(syntax.parameters().begin(), syntax.parameters().end(),
                   [](const Parameter &parameter) { return parameter.pack; })) {
    std::size_t eligible = 0;
    for (const auto &type : function.parameterTypes)
      if (type.kind == SemanticType::Reference || containsBorrowedState(type))
        ++eligible;
    if (eligible > 1) {
      Diagnostic diagnostic = makeDiagnostic(
          "GTI-S2017", DiagnosticPhase::Semantics, syntax.name(),
          std::string(elidedReference ? "The returned reference's"
                                      : "The returned borrowing value's") +
              " elided region is ambiguous among " + std::to_string(eligible) +
              " borrowed parameters; name the suppliers with a lifetime "
              "parameter.");
      for (std::size_t index = 0; index < function.parameterTypes.size() &&
                                  index < syntax.parameters().size();
           ++index) {
        const auto &type = function.parameterTypes[index];
        if (type.kind != SemanticType::Reference &&
            !containsBorrowedState(type))
          continue;
        const Token &name = syntax.parameters()[index].name;
        diagnostic.related.push_back(
            {tokenSpan(name), "Parameter '" + name.lexeme +
                                  "' can supply a borrow to the result."});
      }
      diagnostic.hints.emplace_back(
          "Declare a lifetime parameter and use it on the result and its "
          "intended input supplier or suppliers. The signature must describe "
          "which inputs the returned borrow depends on.");
      diagnostics.emplace_back(std::move(diagnostic));
    }
  }
  std::vector<std::string> bound;
  for (const auto &parameter : syntax.lifetimeParameters())
    bound.push_back(parameter.name.lexeme);
  if (function.ownerClass != 0)
    if (const auto *owner = classInfo(function.ownerClass).declaration) {
      for (const auto &parameter : owner->lifetimeParameters())
        bound.push_back(parameter.name.lexeme);
      for (const auto &pattern : owner->genericArgumentPatterns())
        collectRegionNames(pattern, bound);
    }
  // Thread storage ends with its thread: it does not live for `static`
  // (Rust likewise refuses a 'static borrow of a thread_local).
  if (function.returnBorrowOrigin == BorrowOriginKind::Global &&
      function.returnBorrowPlace &&
      requestSession.threadLocalDeclarations.contains(
          function.returnBorrowPlace->root) &&
      explicitLifetimeResult(syntax, function.parameterTypes,
                             function.ownerClass)
              .kind == ExplicitLifetimeResult::Kind::Static)
    report(syntax.name(),
           "A 'static' result cannot borrow thread-local storage; it ends "
           "with its thread.",
           "GTI-S2127");
  // A result region the function binds must come from a parameter that
  // carries it, or one that carries a region declared to outlive it.
  if (std::any_of(syntax.parameters().begin(), syntax.parameters().end(),
                  [](const Parameter &parameter) { return parameter.pack; }))
    return;
  const auto lifetime =
      explicitLifetimeResult(syntax, function.parameterTypes,
                             function.staticMember ? 0 : function.ownerClass);
  if (lifetime.kind != ExplicitLifetimeResult::Kind::Region ||
      lifetime.classBinder || !lifetime.parameters.empty() ||
      !contains(bound, lifetime.region))
    return;
  if (const auto region = resultRegion(syntax.returnType()))
    report(*region,
           "No parameter supplies the result's region '" + lifetime.region +
               "': none carries it or a region declared to outlive it.",
           "GTI-S2127");
}

auto SemanticVisitor::Impl::validateReturnedFieldRegion(
    const FunctionDecl &syntax, ClassId owner, const ExprPtr &value) -> void {
  if (!value || owner == 0)
    return;
  const auto lifetime = explicitLifetimeResult(syntax, {}, owner);
  if (!lifetime.classBinder)
    return;
  const Expr *returned = value.get();
  while (const auto *group = exprAs<Grouping>(returned))
    returned = group->expression().get();
  // A receiver field: `this.f` or the implicit `f`.
  std::optional<Token> fieldName;
  if (const auto *get = exprAs<Get>(returned);
      get != nullptr && exprAs<This>(get->object().get()) != nullptr)
    fieldName = get->name();
  else if (const auto *variable = exprAs<Variable>(returned))
    fieldName = variable->name();
  if (!fieldName)
    return;
  const auto *declaration = classInfo(owner).declaration;
  if (declaration == nullptr)
    return;
  for (const auto &member : declaration->members()) {
    const auto *field = stmtAs<VariableDecl>(member.get());
    if (field == nullptr || field->name().lexeme != fieldName->lexeme)
      continue;
    // A local of the same name shadows the field.
    if (exprAs<Variable>(returned) != nullptr &&
        resolve(*fieldName) != nullptr &&
        resolve(*fieldName)->bindingKind != SemanticBindingKind::Field)
      return;
    std::vector<std::string> names;
    collectRegionNames(field->type(), names);
    if (!names.empty() && !contains(names, lifetime.region))
      report(*fieldName,
             "Field '" + fieldName->lexeme + "' holds region '" +
                 names.front() + "', but the result declares region '" +
                 lifetime.region + "'.",
             "GTI-S2127");
    return;
  }
}

auto SemanticVisitor::Impl::validateReturnedReceiverRegion(
    const FunctionDecl &syntax, ClassId owner, const ExprPtr &value) -> void {
  if (!value || owner == 0)
    return;
  const auto lifetime = explicitLifetimeResult(syntax, {}, owner);
  if (!lifetime.classBinder || !lifetime.classStoresRegion)
    return;
  const ExpressionInfo *info = semanticModel.findExpression(*value);
  if (info == nullptr)
    return;
  const auto fieldRecord = [&](SymbolId id) -> const SymbolRecord * {
    const SymbolRecord *field = semanticModel.database().findSymbol(id);
    if (field == nullptr && instanceBaseModel != nullptr)
      field = instanceBaseModel->database().findSymbol(id);
    return field;
  };
  // Only the receiver's references stored in the result's region supply it.
  // A place borrows what the first stored reference it crosses keeps alive,
  // in that reference's region as the receiver sees it: read through each
  // carrier field's lifetime arguments and each base class's, so a
  // `Pair<a, b>` field or a base's field supplies the region it binds there.
  // A region this walk cannot name (an elided slot, `_`, or a binder it does
  // not see) is unknown: the general place proof stands for it.
  using Regions =
      std::vector<std::pair<std::string, std::optional<std::string>>>;
  const auto mappedRegion =
      [](const Regions &map,
         const std::string &name) -> std::optional<std::string> {
    for (const auto &[from, to] : map)
      if (from == name)
        return to;
    return std::nullopt;
  };
  const auto bindRegions = [&](const ClassDecl &declaration,
                               const std::vector<TypeRef> &arguments,
                               const Regions &outer) {
    Regions bound;
    const auto binders = declaration.lifetimeParameters();
    for (std::size_t index = 0; index < binders.size(); ++index) {
      std::optional<std::string> region;
      if (index < arguments.size() &&
          arguments[index].name.segments.size() == 1 &&
          arguments[index].name.last().lexeme != "_")
        region = mappedRegion(outer, arguments[index].name.last().lexeme);
      bound.emplace_back(binders[index].name.lexeme, std::move(region));
    }
    return bound;
  };
  const auto knownClass = [&](ClassId id) {
    return id != 0 && id <= classes.size() &&
           classInfo(id).declaration != nullptr;
  };
  // The declaration of a field of a class or of one of its bases, with
  // `map` rebound to the class that declares it.
  std::function<const VariableDecl *(ClassId, const std::string &, Regions &)>
      declaredField;
  declaredField = [&](ClassId id, const std::string &name,
                      Regions &map) -> const VariableDecl * {
    if (!knownClass(id))
      return nullptr;
    const ClassInfo &info = classInfo(id);
    for (const auto &member : info.declaration->members())
      if (const auto *field = stmtAs<VariableDecl>(member.get());
          field != nullptr && field->name().lexeme == name)
        return field;
    for (const auto &base : info.bases) {
      if (base.syntax == nullptr || base.type.kind != SemanticType::Class ||
          !knownClass(base.type.classId))
        continue;
      Regions baseMap = bindRegions(*classInfo(base.type.classId).declaration,
                                    base.syntax->type.lifetimeArguments, map);
      if (const auto *field = declaredField(base.type.classId, name, baseMap)) {
        map = std::move(baseMap);
        return field;
      }
    }
    return nullptr;
  };
  struct Crossing {
    std::string field;
    std::optional<std::string> region;
    Token declared;
  };
  // Walks a receiver place to the first stored reference it crosses, or,
  // when it crosses none, to the class of the object it names with that
  // class's regions as the receiver binds them.
  struct Walked {
    bool resolved = false;
    std::optional<Crossing> crossing;
    ClassId object = 0;
    Regions regions;
  };
  const auto walk = [&](const SemanticLoanPlace &place) -> Walked {
    if (!place.receiver || place.root != 0 || !knownClass(owner))
      return {};
    ClassId current = owner;
    Regions map;
    for (const auto &binder :
         classInfo(owner).declaration->lifetimeParameters())
      map.emplace_back(binder.name.lexeme, binder.name.lexeme);
    // Regions a callable pattern binds name themselves too.
    std::vector<std::string> patternRegions;
    for (const auto &pattern :
         classInfo(owner).declaration->genericArgumentPatterns())
      collectRegionNames(pattern, patternRegions);
    for (const auto &region : patternRegions)
      map.emplace_back(region, region);
    for (const auto &projection : place.projections) {
      if (projection.kind == PlaceProjectionKind::ConstantIndex ||
          projection.kind == PlaceProjectionKind::DynamicIndex)
        continue;
      if (projection.kind != PlaceProjectionKind::Field)
        return {};
      const SymbolRecord *record = fieldRecord(projection.field);
      if (record == nullptr)
        return {};
      const VariableDecl *field = declaredField(current, record->name, map);
      if (field == nullptr)
        return {};
      const TypeRef &type = field->type();
      if (type.reference) {
        std::optional<std::string> region;
        if (type.referenceLifetime &&
            type.referenceLifetime->name.kind == TokenKind::IDENTIFIER)
          region = mappedRegion(map, type.referenceLifetime->name.lexeme);
        return {.resolved = true,
                .crossing =
                    Crossing{record->name, std::move(region), field->name()}};
      }
      if (record->type.kind != SemanticType::Class ||
          !knownClass(record->type.classId))
        return {};
      map = bindRegions(*classInfo(record->type.classId).declaration,
                        type.lifetimeArguments, map);
      current = record->type.classId;
    }
    return {.resolved = true, .object = current, .regions = std::move(map)};
  };
  // What an owned carrier of the receiver stores in one of its own regions,
  // relayed by a call: the region that carrier's field binds there.
  std::vector<Crossing> relayed;
  // The region `binder` of the object a receiver place names, when every
  // place is such an owned object of class `object`.
  const auto storedRegionOf = [&](const std::vector<SemanticLoanPlace> &objects,
                                  ClassId object, const std::string &binder,
                                  const Token &site) -> bool {
    if (objects.empty() || object == 0)
      return false;
    std::vector<Crossing> found;
    for (const auto &place : objects) {
      Walked walked = walk(place);
      if (!walked.resolved || walked.crossing || walked.object != object ||
          place.projections.empty())
        return false;
      const auto region = mappedRegion(walked.regions, binder);
      if (!region)
        return false;
      const SymbolRecord *field = fieldRecord(place.projections.front().field);
      found.push_back(
          {field == nullptr ? std::string("this") : field->name, region, site});
    }
    relayed.insert(relayed.end(), found.begin(), found.end());
    return true;
  };
  // The places a returned reference can borrow, followed through the shapes
  // that only relay a supplier: a field of a reference call result names a
  // part of that call's suppliers, a method's receiver supplies its result,
  // and the arguments bound to reference parameters supply a result written
  // in their region. Nullopt leaves a shape to the general place query.
  std::function<std::optional<std::vector<SemanticLoanPlace>>(const ExprPtr &)>
      suppliers;
  suppliers = [&](const ExprPtr &expression)
      -> std::optional<std::vector<SemanticLoanPlace>> {
    const ExprPtr *current = &expression;
    while (*current)
      if (const auto *group = exprAs<Grouping>(current->get()))
        current = &group->expression();
      else
        break;
    const Expr *node = current->get();
    if (node == nullptr)
      return std::nullopt;
    if (semanticPlace(node).root != nullptr)
      return loanPlaces(*current);
    if (const auto *member = exprAs<Get>(node)) {
      const MemberInfo *field =
          findMember(memberAccessObjectType(*member), member->name());
      if (field == nullptr || field->symbol.type == SemanticType::Function ||
          field->symbol.variableDeclaration == nullptr)
        return std::nullopt;
      auto places = suppliers(member->object());
      if (!places)
        return std::nullopt;
      for (auto &place : *places) {
        if (member->access().kind == TokenKind::ARROW)
          place.projections.push_back(
              {.kind = PlaceProjectionKind::Dereference});
        place.projections.push_back({.kind = PlaceProjectionKind::Field,
                                     .field = toolingSymbolFor(field->symbol)});
      }
      return places;
    }
    const auto *call = exprAs<Call>(node);
    const ResolvedCallInfo *resolved =
        call == nullptr ? nullptr : semanticModel.findCall(*call);
    if (resolved == nullptr ||
        resolved->returnType.kind != SemanticType::Reference)
      return std::nullopt;
    if (resolved->borrowOrigin == BorrowOriginKind::Receiver) {
      const FunctionInfo *callee =
          resolved->function == 0
              ? nullptr
              : semanticModel.findFunction(resolved->function);
      // Argument suppliers beside the receiver stay with the general query.
      if (callee == nullptr || callee->ownerClass == 0 ||
          callee->staticMember || callee->declaration == nullptr ||
          !resolved->borrowArguments.empty())
        return std::nullopt;
      // A result in the callee's own stored region is supplied by references
      // that receiver stores, so a call on this receiver in the same region
      // returns no storage the receiver owns.
      const auto *member = exprAs<Get>(call->callee().get());
      const bool thisReceiver =
          member == nullptr || exprAs<This>(member->object().get()) != nullptr;
      const auto calleeLifetime =
          explicitLifetimeResult(*callee->declaration, {}, callee->ownerClass);
      if (thisReceiver && callee->ownerClass == owner &&
          calleeLifetime.classBinder && calleeLifetime.classStoresRegion &&
          calleeLifetime.region == lifetime.region)
        return std::vector<SemanticLoanPlace>{};
      if (member == nullptr)
        return std::vector<SemanticLoanPlace>{{.receiver = true}};
      auto objects = suppliers(member->object());
      // A result in the callee class's stored region is what the receiver
      // object stores there: for an owned carrier of this receiver, the
      // region its field binds for that class region.
      if (objects && calleeLifetime.classBinder &&
          calleeLifetime.classStoresRegion &&
          storedRegionOf(*objects, callee->ownerClass, calleeLifetime.region,
                         expressionToken(*current)))
        return std::vector<SemanticLoanPlace>{};
      return objects;
    }
    if (resolved->borrowOrigin == BorrowOriginKind::Argument) {
      const std::size_t count = resolvedCallArgumentCount(*call, resolved);
      std::vector<std::size_t> positions = resolved->borrowArguments;
      if (positions.empty())
        positions.push_back(resolved->borrowArgument);
      std::vector<SemanticLoanPlace> places;
      for (const std::size_t position : positions) {
        if (position >= count || resolved->parameterTypes.size() != count)
          return std::nullopt;
        const ExprPtr &argument =
            *resolvedCallArgument(*call, resolved, position);
        // A reference parameter borrows the argument's place itself.
        if (resolved->parameterTypes[position].kind ==
            SemanticType::Reference) {
          auto borrowed = suppliers(argument);
          if (!borrowed)
            return std::nullopt;
          for (auto &place : *borrowed)
            appendUniquePlace(places, std::move(place));
          continue;
        }
        // A by-value carrier supplies what it stores in the region its
        // parameter type binds to the result's: for an owned carrier of
        // this receiver, the region its field binds there; otherwise what
        // the carrier's stored dependencies borrow.
        const SemanticType &carrier = resolved->parameterTypes[position];
        const FunctionDecl *declaration = resolved->declaration;
        const auto result = declaration
                                ? resultRegion(declaration->returnType())
                                : std::nullopt;
        if (carrier.kind != SemanticType::Class || !result ||
            declaration->parameters().size() != count ||
            std::any_of(
                declaration->parameters().begin(),
                declaration->parameters().end(),
                [](const Parameter &parameter) { return parameter.pack; }) ||
            !knownClass(carrier.classId))
          return std::nullopt;
        const TypeRef &written = declaration->parameters()[position].type;
        const auto binders =
            classInfo(carrier.classId).declaration->lifetimeParameters();
        std::optional<std::string> binder;
        for (std::size_t index = 0;
             index < written.lifetimeArguments.size() && index < binders.size();
             ++index)
          if (written.lifetimeArguments[index].name.segments.size() == 1 &&
              written.lifetimeArguments[index].name.last().lexeme ==
                  result->lexeme)
            binder = binders[index].name.lexeme;
        if (!binder)
          return std::nullopt;
        auto objects = suppliers(argument);
        if (objects && storedRegionOf(*objects, carrier.classId, *binder,
                                      expressionToken(argument)))
          continue;
        const auto dependencies = storedBorrowDependencies(argument);
        if (dependencies.empty())
          return std::nullopt;
        for (const auto &dependency : dependencies)
          appendUniquePlace(places, dependency.place);
      }
      return places;
    }
    return std::nullopt;
  };
  std::vector<SemanticLoanPlace> places;
  if (currentReturnType.kind == SemanticType::Reference) {
    if (auto resolved = suppliers(value))
      places = std::move(*resolved);
    else
      places = loanPlaces(value);
  } else
    for (const auto &dependency : storedBorrowDependencies(value))
      places.push_back(dependency.place);
  // A receiver place crosses a stored reference when it dereferences one or
  // projects a reference-typed field: it names that reference's referent.
  const auto crossesStoredReference = [&](const SemanticLoanPlace &place) {
    for (const auto &projection : place.projections) {
      if (projection.kind == PlaceProjectionKind::Dereference)
        return true;
      if (projection.kind != PlaceProjectionKind::Field)
        continue;
      const SymbolRecord *field = fieldRecord(projection.field);
      if (field == nullptr)
        return true; // Unknown structure: leave the proof to MIR.
      if (field->type.kind == SemanticType::Reference)
        return true;
    }
    return false;
  };
  if (std::any_of(places.begin(), places.end(),
                  [&](const SemanticLoanPlace &place) {
                    return place.receiver && place.root == 0 &&
                           !crossesStoredReference(place);
                  })) {
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2127", DiagnosticPhase::Semantics, expressionToken(value),
        "The result declares region '" + lifetime.region +
            "', which the receiver supplies only through the references it "
            "stores, but this return borrows storage the receiver owns.");
    diagnostic.hints.emplace_back(
        "Return a reference stored in region '" + lifetime.region +
        "', or declare a result borrowed from 'this'.");
    diagnostics.emplace_back(std::move(diagnostic));
    return;
  }
  const auto report = [&](const Crossing &crossed) {
    const std::string held = "region '" + *crossed.region + "'";
    Diagnostic diagnostic = makeDiagnostic(
        "GTI-S2127", DiagnosticPhase::Semantics, expressionToken(value),
        "The result declares region '" + lifetime.region +
            "', but this return borrows through field '" + crossed.field +
            "', which holds " + held + ".");
    diagnostic.related.push_back(
        {tokenSpan(crossed.declared),
         "Field '" + crossed.field + "' holds " + held + " here."});
    diagnostic.hints.emplace_back(
        "Return a reference reached through a field stored in region '" +
        lifetime.region + "', or declare the result in the region it borrows.");
    diagnostics.emplace_back(std::move(diagnostic));
  };
  for (const auto &crossed : relayed)
    if (*crossed.region != lifetime.region) {
      report(crossed);
      return;
    }
  for (const auto &place : places) {
    const auto crossed = walk(place).crossing;
    if (!crossed || !crossed->region || *crossed->region == lifetime.region)
      continue;
    report(*crossed);
    return;
  }
}

auto SemanticVisitor::Impl::declaredOutlives(const FunctionDecl &syntax) const
    -> std::vector<std::pair<std::string, std::string>> {
  return declaredOutlives(syntax.requiresClause());
}

auto SemanticVisitor::Impl::declaredOutlives(
    const std::optional<RequiresClause> &clause) const
    -> std::vector<std::pair<std::string, std::string>> {
  std::vector<std::pair<std::string, std::string>> relations;
  const auto add = [&](const ConceptApplication &requirement,
                       const auto &rename) {
    if (requirement.arguments.size() != 2)
      return;
    const auto longer = argumentRegion(requirement.arguments[0]);
    const auto shorter = argumentRegion(requirement.arguments[1]);
    if (longer && shorter)
      relations.emplace_back(rename(*longer), rename(*shorter));
  };
  const auto identity = [](const std::string &region) { return region; };
  if (!clause)
    return relations;
  for (const auto &requirement : clause->expression.lifetimeRequirements)
    add(requirement, identity);
  const auto named = namedOutlives(*clause);
  relations.insert(relations.end(), named.begin(), named.end());
  return relations;
}

auto SemanticVisitor::Impl::namedOutlives(const RequiresClause &clause) const
    -> std::vector<std::pair<std::string, std::string>> {
  std::vector<std::pair<std::string, std::string>> relations;
  const auto add = [&](const ConceptApplication &requirement,
                       const auto &rename) {
    if (requirement.arguments.size() != 2)
      return;
    const auto longer = argumentRegion(requirement.arguments[0]);
    const auto shorter = argumentRegion(requirement.arguments[1]);
    if (longer && shorter)
      relations.emplace_back(rename(*longer), rename(*shorter));
  };
  for (const auto &application : clause.expression.applications) {
    auto id = resolveConceptPath(application.name, currentNamespace);
    if (!id)
      id = resolveConceptPathGlobally(application.name, currentNamespace);
    const ConceptDecl *named =
        id && *id <= concepts.size() ? concepts[*id - 1].declaration : nullptr;
    if (named == nullptr)
      continue;
    const auto parameters = named->lifetimeParameters();
    std::vector<std::string> arguments;
    for (const auto &argument : application.arguments)
      if (const auto region = argumentRegion(argument))
        arguments.push_back(*region);
    const auto rename = [&](const std::string &region) -> std::string {
      for (std::size_t index = 0;
           index < parameters.size() && index < arguments.size(); ++index)
        if (parameters[index].name.lexeme == region)
          return arguments[index];
      return region;
    };
    for (const auto &requirement :
         named->constraintExpression().lifetimeRequirements)
      add(requirement, rename);
  }
  return relations;
}

auto SemanticVisitor::Impl::declaredOutlivesAlternatives(
    const std::optional<RequiresClause> &clause) const
    -> std::vector<std::vector<std::pair<std::string, std::string>>> {
  using Relations = std::vector<std::pair<std::string, std::string>>;
  std::vector<Relations> alternatives;
  if (!clause)
    return {Relations{}};
  const auto relation = [](const ConceptApplication &requirement,
                           Relations &relations) {
    if (requirement.arguments.size() != 2)
      return;
    const auto longer = argumentRegion(requirement.arguments[0]);
    const auto shorter = argumentRegion(requirement.arguments[1]);
    if (longer && shorter)
      relations.emplace_back(*longer, *shorter);
  };
  const auto &expression = clause->expression;
  if (expression.lifetimeAlternatives.empty()) {
    auto &relations = alternatives.emplace_back();
    for (const auto &requirement : expression.lifetimeRequirements)
      relation(requirement, relations);
  } else {
    for (const auto &alternative : expression.lifetimeAlternatives) {
      auto &relations = alternatives.emplace_back();
      for (const auto &requirement : alternative)
        relation(requirement, relations);
    }
  }
  // Named lifetime concepts are conjoined with every alternative, as
  // declaredOutlives reads them.
  const auto named = namedOutlives(*clause);
  for (auto &relations : alternatives)
    relations.insert(relations.end(), named.begin(), named.end());
  return alternatives;
}

auto SemanticVisitor::Impl::validateCallLifetimeRequirements(
    const FunctionDecl &callee, std::span<const ExprPtr> arguments,
    const Token &site) -> void {
  std::vector<const ExprPtr *> inputs;
  for (const auto &argument : arguments)
    inputs.push_back(&argument);
  validateCallLifetimeRequirements(declaredOutlives(callee),
                                   callee.parameters(), inputs, site);
}

auto SemanticVisitor::Impl::validateCallLifetimeRequirements(
    std::vector<std::pair<std::string, std::string>> required,
    std::span<const Parameter> parameters,
    const std::vector<const ExprPtr *> &arguments, const Token &site,
    const std::vector<std::pair<std::string, std::string>> *substitution)
    -> void {
  // A parameter written in `static` requires a static argument (checked by
  // the unsubstituted call; a substituted check adds only its own regions).
  for (const auto &parameter : parameters)
    if (substitution == nullptr && parameter.type.referenceLifetime &&
        parameter.type.referenceLifetime->name.lexeme == "static")
      required.emplace_back("<static parameter " + parameter.name.lexeme + ">",
                            "static");
  // A region the use site writes for a callee binder: each argument naming
  // that binder must outlive the written region.
  const auto substituted =
      [&](const std::string &region) -> std::optional<std::string> {
    if (substitution != nullptr)
      for (const auto &[from, to] : *substitution)
        if (from == region && to != "_")
          return to;
    return std::nullopt;
  };
  if (substitution != nullptr)
    for (std::size_t index = 0;
         index < parameters.size() && index < arguments.size(); ++index) {
      std::vector<std::string> names;
      collectRegionNames(parameters[index].type, names);
      for (const auto &name : names)
        if (const auto written = substituted(name))
          required.emplace_back("<argument " + std::to_string(index) + ">",
                                "<written " + *written + ">");
    }
  if (required.empty() || currentFunctionDeclaration == nullptr)
    return;
  const FunctionDecl &caller = *currentFunctionDeclaration;
  // The caller-side region of an argument: a parameter's written region (an
  // elided one is its own anonymous region), `static` for a global, or a
  // local, which outlives no named region.
  const auto callerRegion = [&](const ExprPtr &argument) {
    return callerRegionOf(caller, argument);
  };
  std::vector<std::pair<std::string, std::string>> mapping;
  for (std::size_t index = 0;
       index < parameters.size() && index < arguments.size(); ++index) {
    if (parameters[index].pack)
      return;
    std::vector<std::string> names;
    collectRegionNames(parameters[index].type, names);
    // A by-value argument that carries no borrowed state borrows nothing:
    // its regions are unconstrained (a phantom region may be `static`).
    const auto *info = *arguments[index]
                           ? semanticModel.findExpression(**arguments[index])
                           : nullptr;
    const bool free = !parameters[index].type.reference && info != nullptr &&
                      !containsBorrowedState(info->type);
    for (const auto &name : names)
      if (name != "static")
        mapping.emplace_back(name, free ? std::string("<free>")
                                        : callerRegion(*arguments[index]));
    mapping.emplace_back("<static parameter " + parameters[index].name.lexeme +
                             ">",
                         callerRegion(*arguments[index]));
    mapping.emplace_back("<argument " + std::to_string(index) + ">",
                         free ? std::string("<free>")
                              : callerRegion(*arguments[index]));
  }
  const auto mapped =
      [&](const std::string &region) -> std::optional<std::string> {
    if (region == "static")
      return region;
    if (region.starts_with("<written "))
      return region.substr(9, region.size() - 10);
    for (const auto &[from, to] : mapping)
      if (from == region)
        return to;
    return std::nullopt;
  };
  const auto relations = declaredOutlives(caller);
  const auto holds = [&](const std::string &longer,
                         const std::string &shorter) {
    if (longer == shorter || longer == "static")
      return true;
    if (shorter == "<local>")
      return longer != "<local>";
    std::vector<std::string> reached{longer};
    for (bool grew = true; grew;) {
      grew = false;
      for (const auto &[from, to] : relations)
        if (contains(reached, from) && !contains(reached, to)) {
          reached.push_back(to);
          grew = true;
        }
    }
    return contains(reached, shorter);
  };
  for (const auto &[longer, shorter] : required) {
    const auto from = mapped(longer);
    const auto to = mapped(shorter);
    if (!from || !to || *from == "<free>" || *to == "<free>" ||
        holds(*from, *to))
      continue;
    const auto spell = [](const std::string &region) {
      return region.front() == '<' ? std::string("the argument's region")
                                   : "'" + region + "'";
    };
    report(site,
           "This call requires " + spell(*from) + " to outlive " + spell(*to) +
               ", which the caller does not establish.",
           "GTI-S2127");
    return;
  }
}

auto SemanticVisitor::Impl::validateWrittenPatternRegions(const TypeRef &use,
                                                          const Token &site)
    -> void {
  for (const auto &argument : use.arguments)
    validateWrittenPatternRegions(argument, site);
  if (use.lifetimeArguments.empty() || use.arguments.empty())
    return;
  auto id = resolveClassPath(use.name, currentNamespace);
  if (!id)
    id = resolveClassPathGlobally(use.name, currentNamespace);
  if (!id || *id > classes.size() || classes[*id - 1].declaration == nullptr)
    return;
  const ClassDecl &owner = *classes[*id - 1].declaration;
  const auto &patterns = owner.genericArgumentPatterns();
  if (patterns.size() != use.arguments.size())
    return;
  const auto binders = owner.lifetimeParameters();
  std::vector<std::string> typeBinders;
  for (const auto &parameter : owner.genericParameters())
    if (!parameter.lifetimeKeyword)
      typeBinders.push_back(parameter.name.lexeme);
  // The region the use supplies for a pattern region: a class binder takes
  // its written lifetime argument; `static` is itself.
  const auto expected =
      [&](const std::string &region) -> std::optional<std::string> {
    if (region == "static")
      return region;
    for (std::size_t index = 0;
         index < binders.size() && index < use.lifetimeArguments.size();
         ++index)
      if (binders[index].name.lexeme == region) {
        const auto &written = use.lifetimeArguments[index];
        if (written.name.segments.size() != 1 ||
            written.name.last().lexeme == "_")
          return std::nullopt;
        return written.name.last().lexeme;
      }
    return std::nullopt;
  };
  bool reported = false;
  const auto match = [&](const auto &self, const TypeRef &pattern,
                         const TypeRef &actual, bool inSignature) -> void {
    if (reported || pattern.packExpansion)
      return;
    if (pattern.referenceLifetime && actual.reference) {
      const auto want = expected(pattern.referenceLifetime->name.lexeme);
      // An elided reference inside a function type binds per invocation; it
      // cannot be the fixed region the pattern requires.
      const std::optional<std::string> have =
          actual.referenceLifetime
              ? std::optional<std::string>(
                    actual.referenceLifetime->name.lexeme)
              : (inSignature ? std::optional<std::string>("<invocation>")
                             : std::nullopt);
      if (want && have && *have != "_" && *have != *want) {
        report(site,
               "Type argument region " +
                   (*have == "<invocation>"
                        ? std::string("bound per invocation")
                        : "'" + *have + "'") +
                   " does not match the region '" + *want +
                   "' fixed by the patterned primary '" + owner.name().lexeme +
                   "'.",
               "GTI-S2127");
        reported = true;
        return;
      }
    }
    if (pattern.name.segments.size() == 1 && pattern.arguments.empty() &&
        contains(typeBinders, pattern.name.last().lexeme))
      return;
    const bool signature = pattern.isFunctionSignature();
    if (signature != actual.isFunctionSignature())
      return;
    const auto &left = pattern.arguments;
    const auto &right = actual.arguments;
    if (signature) {
      if (!left.empty() && !right.empty())
        self(self, left.back(), right.back(), true);
      const bool pack =
          std::any_of(left.begin(), left.end(), [](const auto &p) {
            return p.packExpansion.has_value();
          });
      if (pack || left.size() != right.size())
        return;
      for (std::size_t index = 0; index + 1 < left.size(); ++index)
        self(self, left[index], right[index], true);
      return;
    }
    if (left.size() != right.size())
      return;
    for (std::size_t index = 0; index < left.size(); ++index)
      self(self, left[index], right[index], inSignature);
  };
  for (std::size_t index = 0; index < patterns.size(); ++index)
    match(match, patterns[index], use.arguments[index], false);
}

auto SemanticVisitor::Impl::validateWrittenConstructionRegions(
    const VariableDecl &declaration) -> void {
  validateWrittenPatternRegions(declaration.type(), declaration.name());
  // An alias keeps the regions its target writes; only `static` means the
  // same thing at the use, so a bound named in the alias's scope is skipped.
  const TypeRef *written = &declaration.type();
  std::optional<TypeRef> aliased;
  if (written->lifetimeArguments.empty())
    if (const auto alias = resolveTypeAliasPath(*written, currentNamespace);
        alias && alias->declaration != nullptr) {
      aliased = alias->declaration->target();
      for (auto &argument : aliased->lifetimeArguments)
        if (argument.name.segments.size() != 1 ||
            argument.name.last().lexeme != "static")
          argument.name.segments.back().lexeme = "_";
      written = &*aliased;
    }
  const TypeRef &type = *written;
  const auto &initializer = declaration.initializer();
  if (!initializer ||
      (type.lifetimeArguments.empty() && type.arguments.empty()))
    return;
  const auto *direct = exprAs<DirectInitializer>(initializer.get());
  if (direct == nullptr || !direct->designators().empty())
    return;
  const auto *construction = semanticModel.findConstruction(*initializer);
  if (construction == nullptr || construction->declaration == nullptr)
    return;
  auto id = resolveClassPath(type.name, currentNamespace);
  if (!id)
    id = resolveClassPathGlobally(type.name, currentNamespace);
  if (!id || *id > classes.size() || classes[*id - 1].declaration == nullptr)
    return;
  const ClassDecl &owner = *classes[*id - 1].declaration;
  const auto binders = owner.lifetimeParameters();
  std::vector<std::pair<std::string, std::string>> substitution;
  for (std::size_t index = 0;
       index < binders.size() && index < type.lifetimeArguments.size(); ++index)
    if (type.lifetimeArguments[index].name.segments.size() == 1)
      substitution.emplace_back(
          binders[index].name.lexeme,
          type.lifetimeArguments[index].name.last().lexeme);
  // A patterned primary binds a region where its pattern writes one:
  // `Default<int&<source>>` used as `Default<int&<static>>` fixes source.
  const auto bind = [&](const auto &self, const TypeRef &pattern,
                        const TypeRef &actual) -> void {
    if (pattern.referenceLifetime && actual.referenceLifetime &&
        pattern.referenceLifetime->name.lexeme != "static")
      substitution.emplace_back(pattern.referenceLifetime->name.lexeme,
                                actual.referenceLifetime->name.lexeme);
    if (pattern.arguments.size() == actual.arguments.size() &&
        pattern.isFunctionSignature() == actual.isFunctionSignature())
      for (std::size_t index = 0; index < pattern.arguments.size(); ++index)
        if (!pattern.arguments[index].packExpansion)
          self(self, pattern.arguments[index], actual.arguments[index]);
  };
  const auto &patterns = owner.genericArgumentPatterns();
  if (patterns.size() == type.arguments.size())
    for (std::size_t index = 0; index < patterns.size(); ++index)
      bind(bind, patterns[index], type.arguments[index]);
  if (substitution.empty())
    return;
  std::vector<const ExprPtr *> inputs;
  for (const auto &argument : direct->arguments())
    inputs.push_back(&argument);
  validateCallLifetimeRequirements({}, construction->declaration->parameters(),
                                   inputs, direct->brace(), &substitution);
}

auto SemanticVisitor::Impl::validateReceiverCallRegions(
    const Expr &receiver, const FunctionDecl &callee,
    std::span<const ExprPtr> arguments, const Token &site) -> void {
  if (currentFunctionDeclaration == nullptr)
    return;
  const Expr *expression = &receiver;
  while (const auto *group = exprAs<Grouping>(expression))
    expression = group->expression().get();
  const auto *variable = exprAs<Variable>(expression);
  const Symbol *symbol = variable ? resolve(variable->name()) : nullptr;
  if (symbol == nullptr)
    return;
  const TypeRef *written = nullptr;
  if (symbol->bindingKind == SemanticBindingKind::Parameter) {
    for (const auto &parameter : currentFunctionDeclaration->parameters())
      if (parameter.name.lexeme == variable->name().lexeme)
        written = &parameter.type;
  } else if (symbol->variableDeclaration != nullptr) {
    written = &symbol->variableDeclaration->type();
  }
  if (written == nullptr || written->lifetimeArguments.empty())
    return;
  auto id = resolveClassPath(written->name, currentNamespace);
  if (!id)
    id = resolveClassPathGlobally(written->name, currentNamespace);
  if (!id || *id > classes.size() || classes[*id - 1].declaration == nullptr)
    return;
  const auto binders = classes[*id - 1].declaration->lifetimeParameters();
  std::vector<std::pair<std::string, std::string>> substitution;
  for (std::size_t index = 0;
       index < binders.size() && index < written->lifetimeArguments.size();
       ++index)
    if (written->lifetimeArguments[index].name.segments.size() == 1)
      substitution.emplace_back(
          binders[index].name.lexeme,
          written->lifetimeArguments[index].name.last().lexeme);
  std::vector<const ExprPtr *> inputs;
  for (const auto &argument : arguments)
    inputs.push_back(&argument);
  validateCallLifetimeRequirements({}, callee.parameters(), inputs, site,
                                   &substitution);
}

auto SemanticVisitor::Impl::validateConstructorFieldRegions(
    const ConstructorDecl &constructor, const ClassDecl &owner) -> void {
  std::vector<std::string> binders;
  for (const auto &parameter : owner.lifetimeParameters())
    binders.push_back(parameter.name.lexeme);
  if (binders.empty())
    return; // The implicit region is fed by every borrow input.
  for (const auto &initializer : constructor.initializers()) {
    if (initializer.target.name.segments.size() != 1 ||
        initializer.arguments.size() != 1)
      continue;
    const VariableDecl *field = nullptr;
    for (const auto &member : owner.members())
      if (const auto *candidate = stmtAs<VariableDecl>(member.get());
          candidate != nullptr &&
          candidate->name().lexeme == initializer.target.name.last().lexeme)
        field = candidate;
    if (field == nullptr || !field->type().referenceLifetime)
      continue;
    const std::string &region = field->type().referenceLifetime->name.lexeme;
    if (!contains(binders, region))
      continue;
    const Expr *argument = initializer.arguments.front().get();
    while (const auto *group = exprAs<Grouping>(argument))
      argument = group->expression().get();
    const auto *variable = exprAs<Variable>(argument);
    if (variable == nullptr)
      continue;
    for (const auto &parameter : constructor.parameters()) {
      if (parameter.name.lexeme != variable->name().lexeme ||
          !parameter.type.reference)
        continue;
      const auto written = parameter.type.referenceLifetime
                               ? parameter.type.referenceLifetime->name.lexeme
                               : std::string();
      if (written == region || written == "static")
        break;
      // A constructor region declared to outlive the field's region supplies
      // it too (`requires outlives<input, a>`).
      bool declaredLonger = false;
      if (const auto &clause = constructor.requiresClause())
        for (const auto &requirement : clause->expression.lifetimeRequirements)
          if (requirement.arguments.size() == 2) {
            const auto longer = argumentRegion(requirement.arguments[0]);
            const auto shorter = argumentRegion(requirement.arguments[1]);
            declaredLonger |=
                longer && shorter && *longer == written && *shorter == region;
          }
      if (declaredLonger)
        break;
      report(variable->name(),
             "Field '" + field->name().lexeme + "' stores region '" + region +
                 "', but parameter '" + parameter.name.lexeme + "' " +
                 (written.empty() ? std::string("elides its region")
                                  : "is written in region '" + written + "'") +
                 "; write `" + parameter.name.lexeme + "` as `&<" + region +
                 ">`.",
             "GTI-S2127");
      break;
    }
  }
}

// Region checking can revisit a local reference's initializer after entering
// a nested scope. Use its resolved binding, not a same-spelled shadowing local.
auto SemanticVisitor::Impl::regionExpressionSymbol(const Variable &variable)
    -> const Symbol * {
  const SymbolId id = semanticModel.findResolvedSymbol(variable);
  const Symbol *current = resolve(variable.name());
  if (id == 0 || (current != nullptr && toolingSymbolFor(*current) == id))
    return current;
  for (const auto &scope : scopes)
    if (const auto found = scope.find(variable.name().lexeme);
        found != scope.end() && toolingSymbolFor(found->second) == id)
      return &found->second;
  return nullptr;
}

auto SemanticVisitor::Impl::callerRegionOf(const FunctionDecl &caller,
                                           const ExprPtr &argument)
    -> std::string {
  return callerRegionOf(std::span<const Parameter>(caller.parameters()),
                        argument);
}

auto SemanticVisitor::Impl::callerRegionOf(std::span<const Parameter> caller,
                                           const ExprPtr &argument)
    -> std::string {
  // A moved value keeps the regions it carries.
  if (const ExprPtr *moved = explicitMoveSource(argument);
      moved != nullptr && *moved)
    return callerRegionOf(caller, *moved);
  const Expr *expression = argument.get();
  while (const auto *group = exprAs<Grouping>(expression))
    expression = group->expression().get();
  // Every lane of a forwarded pack carries its parameter's written region.
  if (const auto *pack = exprAs<PackExpansion>(expression)) {
    for (const auto &parameter : caller)
      if (parameter.pack && parameter.name.lexeme == pack->name().lexeme) {
        if (const auto region = argumentRegion(parameter.type);
            region && *region != "_" &&
            parameter.type.name.last().lexeme != *region)
          return *region;
        return "<param " + parameter.name.lexeme + ">";
      }
    return "<local>";
  }
  const auto *variable = exprAs<Variable>(expression);
  if (variable == nullptr)
    return "<local>";
  const Symbol *symbol = regionExpressionSymbol(*variable);
  if (symbol == nullptr)
    return "<local>";
  if (symbol->bindingKind == SemanticBindingKind::GlobalVariable &&
      (symbol->variableDeclaration == nullptr ||
       !symbol->variableDeclaration->isThreadLocal()))
    return "static";
  if (symbol->bindingKind == SemanticBindingKind::Parameter)
    for (const auto &parameter : caller)
      if (parameter.name.lexeme == variable->name().lexeme) {
        if (const auto region = argumentRegion(parameter.type);
            region && *region != "_" &&
            parameter.type.name.last().lexeme != *region)
          return *region;
        return "<param " + parameter.name.lexeme + ">";
      }
  return "<local>";
}

auto SemanticVisitor::Impl::regionFlowSources(const Expr *expression) const
    -> std::vector<const Expr *> {
  std::vector<const Expr *> sources;
  std::vector<const Expr *> pending{expression};
  while (!pending.empty()) {
    const Expr *current = pending.back();
    pending.pop_back();
    if (current == nullptr)
      continue;
    if (const auto *group = exprAs<Grouping>(current)) {
      pending.push_back(group->expression().get());
    } else if (const ExprPtr *moved = explicitMoveSource(current);
               moved != nullptr && *moved) {
      pending.push_back(moved->get());
    } else if (const auto *binary = exprAs<Binary>(current);
               binary != nullptr && binary->oper().kind == TokenKind::COMMA) {
      pending.push_back(binary->right().get());
    } else if (const auto *conditional = exprAs<ConditionalExpr>(current)) {
      // A conditional that is not a place is a temporary, which a reference
      // return, binding or argument already rejects (GTI-S2017, GTI-S2012),
      // and one holding borrowed state is GTI-S2051. Its arms then never
      // meet the region, so they are not reported a second time. A string
      // view may join two suppliers.
      const ExpressionInfo *info = semanticModel.findExpression(*current);
      if (info == nullptr || info->category == ValueCategory::Place ||
          info->type.kind == SemanticType::StringView) {
        pending.push_back(conditional->elseExpression().get());
        pending.push_back(conditional->thenExpression().get());
      }
    } else {
      sources.push_back(current);
    }
  }
  return sources;
}

template <class Declaration>
auto SemanticVisitor::Impl::bodyRegionNames(const Declaration &syntax) const
    -> std::vector<std::string> {
  std::vector<std::string> named;
  for (const auto &parameter : syntax.lifetimeParameters())
    named.push_back(parameter.name.lexeme);
  if (currentClass && *currentClass != 0 && *currentClass <= classes.size() &&
      classes[*currentClass - 1].declaration != nullptr)
    for (const auto &parameter :
         classes[*currentClass - 1].declaration->lifetimeParameters())
      named.push_back(parameter.name.lexeme);
  return named;
}

auto SemanticVisitor::Impl::lambdaRegionScope() const
    -> std::optional<LambdaRegionScope> {
  if (lambdaDepth == 0 || !currentLambdaReturn ||
      currentLambdaReturn->declaration == nullptr ||
      currentFunctionDeclaration == nullptr ||
      currentLambdaReturn->declaration->infersReturnType())
    return std::nullopt;
  const LambdaRegionScope scope{*currentLambdaReturn->declaration,
                                *currentFunctionDeclaration};
  const auto region = resultRegion(scope.returnType());
  if (!region || region->kind != TokenKind::IDENTIFIER ||
      !contains(bodyRegionNames(scope), region->lexeme))
    return std::nullopt;
  return scope;
}

auto SemanticVisitor::Impl::calledLambda(const Call &call) -> const Lambda * {
  const Expr *callee = call.callee().get();
  while (const auto *group = exprAs<Grouping>(callee))
    callee = group->expression().get();
  // An immediately invoked lambda is its own callee.
  if (const auto *lambda = exprAs<Lambda>(callee))
    return lambda;
  const auto *variable = exprAs<Variable>(callee);
  const Symbol *symbol = variable ? regionExpressionSymbol(*variable) : nullptr;
  if (symbol == nullptr ||
      symbol->bindingKind != SemanticBindingKind::LocalVariable ||
      symbol->variableDeclaration == nullptr ||
      symbol->variableDeclaration->isMutable() ||
      !symbol->variableDeclaration->initializer())
    return nullptr;
  const Expr *initializer = symbol->variableDeclaration->initializer().get();
  while (const auto *group = exprAs<Grouping>(initializer))
    initializer = group->expression().get();
  return exprAs<Lambda>(initializer);
}

template <class Declaration>
auto SemanticVisitor::Impl::validateRegionFlow(
    const Declaration &syntax, const Expr *value,
    std::vector<const Expr *> visited, const RegionDemand *demand) -> bool {
  if (!value)
    return true;
  // Error recovery can leave a self-referential initializer in the AST.
  // Its earlier binding error is authoritative; never recurse through it.
  if (std::find(visited.begin(), visited.end(), value) != visited.end())
    return false;
  // Every source the value is taken from must satisfy the demand.
  if (const auto sources = regionFlowSources(value);
      sources.size() != 1 || sources.front() != value) {
    bool valid = true;
    for (const Expr *source : sources)
      valid = validateRegionFlow(syntax, source, visited, demand) && valid;
    return valid;
  }
  // A constructor only ever checks a demand: the region a field stores.
  std::optional<Token> declared;
  if constexpr (std::is_same_v<Declaration, FunctionDecl> ||
                std::is_same_v<Declaration, LambdaRegionScope>)
    declared = resultRegion(syntax.returnType());
  std::string target;
  // Only a function's own region needs every supplier traced: a carrier's,
  // a stored field's or a method's class region checks the suppliers the
  // body can trace, and the receiver and MIR checks cover the rest.
  bool tracedSuppliersOnly = demand != nullptr;
  if (demand != nullptr) {
    target = demand->region;
  } else {
    if (!declared || declared->kind != TokenKind::IDENTIFIER)
      return true;
    target = declared->lexeme;
    bool functionBound = false;
    for (const auto &parameter : syntax.lifetimeParameters())
      functionBound |= parameter.name.lexeme == target;
    // A method result in one of its class's regions: what the receiver
    // stores there is validateReturnedReceiverRegion's to check, and a
    // parameter supplies it exactly as it supplies a method's own region.
    if (!functionBound && currentClass && *currentClass != 0 &&
        *currentClass <= classes.size() &&
        classes[*currentClass - 1].declaration != nullptr)
      for (const auto &parameter :
           classes[*currentClass - 1].declaration->lifetimeParameters())
        tracedSuppliersOnly |= parameter.name.lexeme == target;
    if (!functionBound && !tracedSuppliersOnly)
      return true;
  }
  const bool stored = demand != nullptr && demand->stored;
  const bool bound = demand != nullptr && demand->bound;
  const std::string what = stored ? "stored" : bound ? "bound" : "returned";
  const std::string targetRegion =
      stored  ? "the region '" + target + "' the receiver stores it in"
      : bound ? "the region '" + target + "' written for it"
              : "the result's region '" + target + "'";
  const std::string bodyOwned =
      (demand == nullptr ? std::string("The returned reference depends")
                         : "A reference the " + what + " value holds depends") +
      " on storage owned by this function, which is destroyed when the "
      "function returns.";
  const auto describeSupplier = [](const std::string &supplier) {
    if (supplier.starts_with("<param ") && supplier.size() > 8)
      return "the elided region of parameter '" +
             supplier.substr(7, supplier.size() - 8) + "'";
    if (supplier == "<untraced>")
      return std::string("a region this check cannot trace");
    if (supplier == "<receiver>")
      return std::string("the receiver's own storage");
    if (supplier.front() == '<')
      return std::string("an argument's region");
    return "region '" + supplier + "'";
  };
  const Expr *returned = value;
  while (const auto *group = exprAs<Grouping>(returned))
    returned = group->expression().get();
  // A reference parameter is well formed only when every region its
  // referent's type carries outlives the reference's own (Rust's implied
  // bounds): `Pair<a>&<b>` implies that `a` outlives `b`.
  const auto relations = [&] {
    auto relations = declaredOutlives(syntax.requiresClause());
    for (const auto &parameter : syntax.parameters()) {
      if (parameter.pack || !parameter.type.reference ||
          !parameter.type.referenceLifetime ||
          parameter.type.referenceLifetime->name.kind != TokenKind::IDENTIFIER)
        continue;
      TypeRef referent = parameter.type;
      referent.reference.reset();
      referent.referenceLifetime.reset();
      std::vector<std::string> carried;
      collectRegionNames(referent, carried);
      for (const auto &region : carried)
        if (region != "_")
          relations.emplace_back(region,
                                 parameter.type.referenceLifetime->name.lexeme);
    }
    return relations;
  }();
  // A disjunctive requires clause proves the relation only when every
  // alternative does (each one, plus the conjunctive relations).
  const auto alternatives =
      declaredOutlivesAlternatives(syntax.requiresClause());
  const auto outlivesTarget = [&](const std::string &longer) {
    if (longer == target || longer == "static")
      return true;
    const auto reaches = [&](const auto &extra) {
      std::vector<std::string> reached{longer};
      for (bool grew = true; grew;) {
        grew = false;
        for (const auto *set : {&relations, &extra})
          for (const auto &[from, to] : *set)
            if (contains(reached, from) && !contains(reached, to)) {
              reached.push_back(to);
              grew = true;
            }
      }
      return contains(reached, target);
    };
    if (alternatives.empty())
      return reaches(decltype(relations){});
    return std::all_of(alternatives.begin(), alternatives.end(), reaches);
  };
  // A returned reference parameter supplies its own written region.
  if (const auto *variable = exprAs<Variable>(returned)) {
    const Symbol *returnedSymbol = regionExpressionSymbol(*variable);
    for (const auto &parameter : syntax.parameters())
      if (returnedSymbol != nullptr &&
          returnedSymbol->parameterDeclaration == &parameter &&
          parameter.type.reference && parameter.type.referenceLifetime) {
        const std::string supplier =
            parameter.type.referenceLifetime->name.lexeme;
        if (supplier != "_" && !outlivesTarget(supplier)) {
          Diagnostic diagnostic = makeDiagnostic(
              "GTI-S2127", DiagnosticPhase::Semantics, variable->name(),
              "The " + what + " parameter's region '" + supplier +
                  "' is not declared to outlive " + targetRegion + ".");
          diagnostic.related.push_back(
              {tokenSpan(parameter.type.referenceLifetime->name),
               "Parameter '" + parameter.name.lexeme +
                   "' supplies a reference valid for region '" + supplier +
                   "'."});
          if (demand == nullptr)
            diagnostic.related.push_back(
                {tokenSpan(*declared),
                 "The result requires a reference valid for region '" + target +
                     "'."});
          diagnostic.hints.emplace_back(
              "Return a value satisfying the result's lifetime, or change the "
              "signature to express the intended relationship. A requires "
              "outlives<" +
              supplier + ", " + target +
              "> constraint makes callers prove that the input lives long "
              "enough; it does not extend the input's lifetime.");
          diagnostics.emplace_back(std::move(diagnostic));
          return false;
        }
      }
    // Immutable local references retain their initializer's complete supplier
    // set. Following only the primary retained place loses secondary owners.
    if (const Symbol *symbol = regionExpressionSymbol(*variable);
        symbol != nullptr &&
        symbol->bindingKind == SemanticBindingKind::LocalVariable &&
        symbol->type.kind == SemanticType::Reference &&
        symbol->variableDeclaration != nullptr &&
        symbol->variableDeclaration->initializer()) {
      // A local written `int&<r> v` holds what its initializer supplies for
      // `r`, which validateBoundRegions checked: `r` itself must outlive
      // the target.
      if (const auto &written =
              symbol->variableDeclaration->type().referenceLifetime;
          written && written->name.kind == TokenKind::IDENTIFIER &&
          written->name.lexeme != "_" &&
          contains(bodyRegionNames(syntax), written->name.lexeme)) {
        if (outlivesTarget(written->name.lexeme))
          return true;
        report(variable->name(),
               "The " + what + " local's region '" + written->name.lexeme +
                   "' is not declared to outlive " + targetRegion + ".",
               "GTI-S2127");
        return false;
      }
      visited.push_back(value);
      return validateReturnedCallRegion(
          syntax, symbol->variableDeclaration->initializer(),
          std::move(visited), demand);
    }
    return true;
  }
  // A carrier parameter's storage and what it stores live in different
  // regions. A reference field (or a method result) written in one of the
  // class's regions lives in the region the parameter's type supplies for
  // that binder. Anything else read from the carrier itself, a value field or
  // a `this`-region method result, lives in the carrier's own storage: for a
  // reference parameter that is the reference's region; a by-value
  // parameter's storage ends with the call, which MIR reports.
  const auto carrierClass =
      [&](const Parameter &parameter) -> const ClassDecl * {
    const SemanticType type = typeOf(parameter);
    const SemanticType carrier =
        type.kind == SemanticType::Reference && !type.arguments.empty()
            ? type.arguments.front()
            : type;
    if (carrier.kind != SemanticType::Class || carrier.classId == 0 ||
        carrier.classId > classes.size())
      return nullptr;
    return classInfo(carrier.classId).declaration;
  };
  const auto checkCarrierRegion =
      [&](const Parameter &parameter, const ClassDecl &declaration,
          std::optional<std::string> written, const Token &at,
          const std::string &what, bool implicitRegion = false) -> bool {
    const auto binders = declaration.lifetimeParameters();
    std::optional<std::size_t> index;
    if (written)
      for (std::size_t position = 0; position < binders.size(); ++position)
        if (binders[position].name.lexeme == *written)
          index = position;
    if (implicitRegion)
      index = 0; // the class's one implicit region
    std::optional<std::string> supplier;
    std::string description;
    if (index) {
      const auto &arguments = parameter.type.lifetimeArguments;
      supplier = *index < arguments.size() ? writtenRegion(arguments[*index])
                                           : std::nullopt;
      description = supplier ? "region '" + *supplier + "'"
                             : std::string("the parameter's elided region");
    } else if (parameter.type.reference) {
      if (parameter.type.referenceLifetime)
        supplier = parameter.type.referenceLifetime->name.lexeme;
      description = supplier ? "region '" + *supplier + "'"
                             : std::string("the parameter reference's "
                                           "elided region");
    } else if (!stored && !bound) {
      return true; // by-value storage: MIR rejects its escape
    } else {
      // A store into the receiver outlives the call; MIR checks only a
      // returned escape of by-value storage.
      report(at,
             what + " of parameter '" + parameter.name.lexeme +
                 "' borrows storage owned by this function, which is "
                 "destroyed when the function returns.",
             "GTI-S2017");
      return false;
    }
    if (supplier && (*supplier == "_" || outlivesTarget(*supplier)))
      return true;
    report(at,
           what + " of parameter '" + parameter.name.lexeme + "' borrows " +
               description + ", which is not declared to outlive " +
               targetRegion + ".",
           "GTI-S2127");
    return false;
  };
  const auto fieldRecord = [&](SymbolId id) -> const SymbolRecord * {
    const SymbolRecord *field = semanticModel.database().findSymbol(id);
    if (field == nullptr && instanceBaseModel != nullptr)
      field = instanceBaseModel->database().findSymbol(id);
    return field;
  };
  const auto knownClass = [&](ClassId id) {
    return id != 0 && id <= classes.size() &&
           classInfo(id).declaration != nullptr;
  };
  // Regions of a class as the caller names them; nullopt where unknown.
  using Regions =
      std::vector<std::pair<std::string, std::optional<std::string>>>;
  const auto mappedRegion =
      [](const Regions &map,
         const std::string &name) -> std::optional<std::string> {
    for (const auto &[from, to] : map)
      if (from == name)
        return to;
    return std::nullopt;
  };
  const auto bindRegions = [&](const ClassDecl &declaration,
                               const std::vector<TypeRef> &arguments,
                               const Regions &outer) {
    Regions bound;
    const auto binders = declaration.lifetimeParameters();
    for (std::size_t index = 0; index < binders.size(); ++index) {
      std::optional<std::string> region;
      if (index < arguments.size() &&
          arguments[index].name.segments.size() == 1 &&
          arguments[index].name.last().lexeme != "_")
        region = mappedRegion(outer, arguments[index].name.last().lexeme);
      bound.emplace_back(binders[index].name.lexeme, std::move(region));
    }
    return bound;
  };
  // A local reference aliases the place it was bound to, and a reference
  // binding is never rebound. It supplies the region of what it designates:
  // a reference parameter's referent lives for that reference's region, and
  // a referent reached through one stored reference of it lives for the
  // region that reference holds as the parameter's type binds it.
  const auto aliasedRegion =
      [&](const ExprPtr &argument) -> std::optional<std::string> {
    const Expr *expression = argument.get();
    while (const auto *group = exprAs<Grouping>(expression))
      expression = group->expression().get();
    const auto *variable = exprAs<Variable>(expression);
    const Symbol *symbol =
        variable == nullptr ? nullptr : regionExpressionSymbol(*variable);
    if (symbol == nullptr ||
        symbol->bindingKind != SemanticBindingKind::LocalVariable ||
        symbol->type.kind != SemanticType::Reference ||
        symbol->retainedDependency == nullptr)
      return std::nullopt;
    const SemanticLoanPlace &place = symbol->retainedDependency->place;
    if (place.receiver || place.root == 0)
      return std::nullopt;
    for (const auto &parameter : syntax.parameters()) {
      if (!parameter.type.reference || parameter.pack)
        continue;
      const Symbol *formal = resolve(parameter.name);
      if (formal == nullptr ||
          formal->bindingKind != SemanticBindingKind::Parameter ||
          toolingSymbolFor(*formal) != place.root)
        continue;
      // The referent lives for the reference's own region, not for a
      // region its type carries.
      std::optional<std::string> region;
      if (parameter.type.referenceLifetime &&
          parameter.type.referenceLifetime->name.kind ==
              TokenKind::IDENTIFIER &&
          parameter.type.referenceLifetime->name.lexeme != "_")
        region = parameter.type.referenceLifetime->name.lexeme;
      // Walk the referent's fields; its regions are the ones the
      // parameter's type writes.
      ClassId current =
          formal->type.kind == SemanticType::Reference &&
                  !formal->type.arguments.empty() &&
                  formal->type.arguments.front().kind == SemanticType::Class
              ? formal->type.arguments.front().classId
              : 0;
      Regions map;
      for (const auto &binder : syntax.lifetimeParameters())
        map.emplace_back(binder.name.lexeme, binder.name.lexeme);
      if (knownClass(current))
        map = bindRegions(*classInfo(current).declaration,
                          parameter.type.lifetimeArguments, map);
      // The field path from the parameter's referent: the place's own
      // projections, or, when the alias designates what a stored reference
      // of it holds (a stored dependency), the member chain it was bound to.
      struct Step {
        std::string name;
        SemanticType type;
      };
      std::vector<Step> path;
      if (symbol->retainedDependency->storedDependency == nullptr) {
        for (const auto &projection : place.projections) {
          if (projection.kind == PlaceProjectionKind::ConstantIndex ||
              projection.kind == PlaceProjectionKind::DynamicIndex)
            continue;
          if (projection.kind != PlaceProjectionKind::Field)
            return std::nullopt;
          const SymbolRecord *record = fieldRecord(projection.field);
          if (record == nullptr)
            return std::nullopt;
          path.push_back({record->name, record->type});
        }
      } else {
        if (!place.projections.empty())
          return std::nullopt;
        // The initializer the alias was bound to, rooted at this parameter.
        std::vector<const Get *> members;
        const Expr *chain =
            symbol->variableDeclaration != nullptr
                ? symbol->variableDeclaration->initializer().get()
                : nullptr;
        while (chain != nullptr) {
          if (const auto *group = exprAs<Grouping>(chain)) {
            chain = group->expression().get();
          } else if (const auto *get = exprAs<Get>(chain)) {
            if (get->access().kind == TokenKind::ARROW)
              return std::nullopt;
            members.insert(members.begin(), get);
            chain = get->object().get();
          } else {
            break;
          }
        }
        const auto *root = exprAs<Variable>(chain);
        if (root == nullptr || root->name().lexeme != parameter.name.lexeme)
          return std::nullopt;
        for (const Get *get : members) {
          const MemberInfo *member =
              findMember(memberAccessObjectType(*get), get->name());
          if (member == nullptr ||
              member->symbol.type == SemanticType::Function)
            return std::nullopt;
          path.push_back({get->name().lexeme, member->symbol.type});
        }
      }
      bool crossed = false;
      for (std::size_t step = 0; step < path.size(); ++step) {
        const std::string &name = path[step].name;
        const SemanticType &type = path[step].type;
        if (crossed || !knownClass(current))
          return std::nullopt;
        const VariableDecl *field = nullptr;
        for (const auto &member : classInfo(current).declaration->members())
          if (const auto *candidate = stmtAs<VariableDecl>(member.get());
              candidate != nullptr && candidate->name().lexeme == name)
            field = candidate;
        if (field == nullptr)
          return std::nullopt;
        if (field->type().reference) {
          // A referent reached through one stored reference lives for the
          // region that reference holds; a second crossing is not followed.
          if (!field->type().referenceLifetime)
            return std::nullopt;
          region =
              mappedRegion(map, field->type().referenceLifetime->name.lexeme);
          if (!region)
            return std::nullopt;
          crossed = true;
          continue;
        }
        if (type.kind != SemanticType::Class) {
          // A scalar or array part of the referent keeps its region.
          if (step + 1 != path.size())
            return std::nullopt;
          continue;
        }
        if (!knownClass(type.classId))
          return std::nullopt;
        map = bindRegions(*classInfo(type.classId).declaration,
                          field->type().lifetimeArguments, map);
        current = type.classId;
      }
      if (region)
        return *region;
      return "<param " + parameter.name.lexeme + ">";
    }
    return std::nullopt;
  };
  // The first supplier of a returned call's region that does not outlive the
  // result's. An argument that is itself such a call supplies through its
  // own suppliers, so a nested relay checks each of them.
  std::function<std::optional<std::string>(const Call &, const FunctionDecl &,
                                           const Token &)>
      failingSupplier;
  // Nonzero while the suppliers of a by-value carrier argument are walked.
  std::size_t carrierSuppliers = 0;
  // The first supplier of the storage a borrowed place designates that is
  // not declared to outlive the target: a written region, "<param name>"
  // for a reference parameter's elided region, or "<body-owned>" for storage
  // this function owns. A value field lives in its object's storage, an
  // elided or `this`-region method result in its receiver's, and an elided
  // function result, or one in the region of a reference parameter, in its
  // argument's. Nothing when every supplier outlives the target, or when the
  // place reaches through a stored reference or cannot be traced.
  std::function<std::optional<std::string>(const Expr *)> failingPlace;
  // The type an argument's declaration writes for it, without its
  // reference, its regions named as this body names them: a parameter's or
  // local's written type, or a value field of one, the field's regions
  // bound as its owner's written type binds them.
  std::function<std::optional<TypeRef>(const Expr *)> writtenCarrier;
  writtenCarrier = [&](const Expr *argument) -> std::optional<TypeRef> {
    while (const auto *group = exprAs<Grouping>(argument))
      argument = group->expression().get();
    if (const auto *variable = exprAs<Variable>(argument)) {
      const Symbol *symbol = regionExpressionSymbol(*variable);
      if (symbol == nullptr)
        return std::nullopt;
      std::optional<TypeRef> written;
      if (symbol->bindingKind == SemanticBindingKind::Parameter) {
        for (const auto &parameter : syntax.parameters())
          if (!parameter.pack &&
              parameter.name.lexeme == variable->name().lexeme)
            written = parameter.type;
      } else if (symbol->bindingKind == SemanticBindingKind::LocalVariable &&
                 symbol->variableDeclaration != nullptr) {
        written = symbol->variableDeclaration->type();
      }
      if (written) {
        written->reference.reset();
        written->referenceLifetime.reset();
      }
      return written;
    }
    const auto *get = exprAs<Get>(argument);
    if (get == nullptr || get->access().kind == TokenKind::ARROW)
      return std::nullopt;
    const auto owner = writtenCarrier(get->object().get());
    if (!owner)
      return std::nullopt;
    auto id = resolveClassPath(owner->name, currentNamespace);
    if (!id)
      id = resolveClassPathGlobally(owner->name, currentNamespace);
    if (!id || *id == 0 || *id > classes.size() ||
        classes[*id - 1].declaration == nullptr)
      return std::nullopt;
    const ClassDecl &declaration = *classes[*id - 1].declaration;
    const auto binders = declaration.lifetimeParameters();
    for (const auto &member : declaration.members()) {
      const auto *field = stmtAs<VariableDecl>(member.get());
      if (field == nullptr || field->name().lexeme != get->name().lexeme)
        continue;
      if (field->type().reference)
        return std::nullopt;
      TypeRef type = field->type();
      for (auto &argument : type.lifetimeArguments) {
        if (argument.name.segments.size() != 1 ||
            argument.name.last().lexeme == "static")
          continue;
        std::string bound = "_";
        for (std::size_t index = 0; index < binders.size(); ++index)
          if (binders[index].name.lexeme == argument.name.last().lexeme &&
              index < owner->lifetimeArguments.size() &&
              owner->lifetimeArguments[index].name.segments.size() == 1)
            bound = owner->lifetimeArguments[index].name.last().lexeme;
        argument.name.segments.back().lexeme = bound;
      }
      return type;
    }
    return std::nullopt;
  };
  const auto typeBoundRegion =
      [&](const Expr *argument, const TypeRef &formal,
          const std::string &region) -> std::optional<std::string> {
    std::optional<std::size_t> position;
    for (std::size_t index = 0; index < formal.lifetimeArguments.size();
         ++index)
      if (formal.lifetimeArguments[index].name.segments.size() == 1 &&
          formal.lifetimeArguments[index].name.last().lexeme == region)
        position = index;
    if (!position || (formal.referenceLifetime &&
                      formal.referenceLifetime->name.lexeme == region))
      return std::nullopt;
    const auto written = writtenCarrier(argument);
    if (!written || written->name.segments.empty() ||
        formal.name.segments.empty() ||
        written->name.last().lexeme != formal.name.last().lexeme ||
        *position >= written->lifetimeArguments.size() ||
        written->lifetimeArguments[*position].name.segments.size() != 1)
      return std::nullopt;
    const std::string &bound =
        written->lifetimeArguments[*position].name.last().lexeme;
    if (bound == "_")
      return std::nullopt;
    return bound;
  };
  const auto failingArguments =
      [&](std::span<const Parameter> parameters, const ExprList &arguments,
          const Token &region,
          bool constructorSuppliers = false) -> std::optional<std::string> {
    // A final forwarded pack supplies every remaining fixed parameter.
    const bool forwardedPack =
        !arguments.empty() &&
        exprAs<PackExpansion>(arguments.back().get()) != nullptr;
    for (std::size_t index = 0; index < parameters.size() &&
                                (index < arguments.size() || forwardedPack);
         ++index) {
      if (parameters[index].pack)
        return std::nullopt;
      std::vector<std::string> names;
      collectRegionNames(parameters[index].type, names);
      if (!contains(names, region.lexeme))
        continue;
      const ExprPtr &argument =
          arguments[std::min(index, arguments.size() - 1)];
      const TypeRef &formal = parameters[index].type;
      // A result in the region of the reference a parameter takes borrows
      // the argument's own storage, not what the argument's type stores.
      if (formal.reference && formal.referenceLifetime &&
          formal.referenceLifetime->name.lexeme == region.lexeme)
        if (auto failed = failingPlace(argument.get()))
          return failed;
      // A region the parameter's type binds is the region the argument's
      // written type binds in the same position, never its reference's.
      const auto typed = typeBoundRegion(argument.get(), formal, region.lexeme);
      std::string supplier =
          typed ? *typed : callerRegionOf(syntax.parameters(), argument);
      if (supplier == "<local>")
        if (auto aliased = aliasedRegion(argument))
          supplier = std::move(*aliased);
      if (supplier == "<local>" && parameters[index].type.reference) {
        const Expr *nested = argument.get();
        while (const auto *group = exprAs<Grouping>(nested))
          nested = group->expression().get();
        const auto *inner = exprAs<Call>(nested);
        const auto *innerResolved =
            inner ? semanticModel.findCall(*inner) : nullptr;
        const FunctionDecl *innerCallee =
            innerResolved ? innerResolved->declaration : nullptr;
        const auto innerRegion = innerCallee
                                     ? resultRegion(innerCallee->returnType())
                                     : std::nullopt;
        bool innerBound = false;
        if (innerRegion && innerRegion->kind == TokenKind::IDENTIFIER &&
            innerResolved->borrowOrigin == BorrowOriginKind::Argument)
          for (const auto &parameter : innerCallee->lifetimeParameters())
            innerBound |= parameter.name.lexeme == innerRegion->lexeme;
        if (innerRegion && innerRegion->kind == TokenKind::IDENTIFIER &&
            innerResolved->borrowOrigin == BorrowOriginKind::Receiver)
          if (const auto *member = exprAs<Get>(inner->callee().get()))
            innerBound =
                semanticModel.findConstruction(*member->object()) != nullptr;
        if (innerBound) {
          if (auto failed = failingSupplier(*inner, *innerCallee, *innerRegion))
            return failed;
          continue;
        }
      }
      // A by-value carrier a call makes in one of its own regions carries
      // what that call's suppliers supply: one that fails the target, such
      // as the receiver's own storage, fails it here too. A supplier the
      // walk cannot place stays the later checks'.
      if (supplier == "<local>" && !parameters[index].type.reference) {
        const Expr *nested = argument.get();
        while (const auto *group = exprAs<Grouping>(nested))
          nested = group->expression().get();
        const auto *inner = exprAs<Call>(nested);
        const auto *innerResolved =
            inner ? semanticModel.findCall(*inner) : nullptr;
        const FunctionDecl *innerCallee =
            innerResolved ? innerResolved->declaration : nullptr;
        const auto innerRegion =
            innerCallee && !innerCallee->returnType().reference
                ? resultRegion(innerCallee->returnType())
                : std::nullopt;
        bool innerBound = false;
        if (innerRegion && innerRegion->kind == TokenKind::IDENTIFIER)
          for (const auto &parameter : innerCallee->lifetimeParameters())
            innerBound |= parameter.name.lexeme == innerRegion->lexeme;
        if (innerBound) {
          ++carrierSuppliers;
          auto failed = failingSupplier(*inner, *innerCallee, *innerRegion);
          --carrierSuppliers;
          if (failed && *failed != "<local>")
            return failed;
        }
      }
      if (!outlivesTarget(supplier)) {
        const Expr *source = argument.get();
        while (const auto *group = exprAs<Grouping>(source))
          source = group->expression().get();
        if (const auto *variable = exprAs<Variable>(source))
          if (const Symbol *symbol = regionExpressionSymbol(*variable);
              constructorSuppliers && symbol != nullptr &&
              (symbol->bindingKind == SemanticBindingKind::LocalVariable ||
               symbol->bindingKind == SemanticBindingKind::Parameter) &&
              symbol->type.kind != SemanticType::Reference &&
              parameters[index].type.reference)
            return "<body-owned>";
        return supplier;
      }
    }
    return std::nullopt;
  };
  failingSupplier = [&](const Call &relay, const FunctionDecl &relayed,
                        const Token &region) -> std::optional<std::string> {
    // A temporary receiver has no written local type to check. Its
    // constructor's parameters supply its stored regions just as the
    // parameters of an ordinary returning call supply that call's region.
    if (const auto *member = exprAs<Get>(relay.callee().get())) {
      const Expr *receiver = member->object().get();
      while (const auto *group = exprAs<Grouping>(receiver))
        receiver = group->expression().get();
      const auto *construction = semanticModel.findConstruction(*receiver);
      const auto *arguments = exprAs<Call>(receiver);
      // A construction writing the target for this region had its suppliers
      // checked against it where it is (validateCallRegionCoercions).
      const auto checkedWhereWritten = [&] {
        const ClassId id = construction->constructedType.classId;
        if (!explicitRegionCalls.contains(arguments) || id == 0 ||
            id > classes.size() || classes[id - 1].declaration == nullptr)
          return false;
        const auto binders = classes[id - 1].declaration->lifetimeParameters();
        for (std::size_t index = 0;
             index < binders.size() &&
             index < arguments->lifetimeArguments().size();
             ++index)
          if (binders[index].name.lexeme == region.lexeme)
            return arguments->lifetimeArguments()[index].name.segments.size() ==
                       1 &&
                   arguments->lifetimeArguments()[index].name.last().lexeme ==
                       target;
        return false;
      };
      if (construction != nullptr && construction->declaration != nullptr &&
          arguments != nullptr && !checkedWhereWritten())
        if (auto failed =
                failingArguments(construction->declaration->parameters(),
                                 arguments->arguments(), region, true))
          return failed;
    }
    return failingArguments(relayed.parameters(), relay.arguments(), region);
  };
  // A place whose storage the check cannot trace fails: callers trust the
  // region a signature writes, so nothing unproved may meet it. A value is
  // not a place: a reference or carrier bound to it holds a temporary,
  // which the temporary checks reject.
  const auto untraced = [&](const Expr *place) -> std::optional<std::string> {
    const ExpressionInfo *info = semanticModel.findExpression(*place);
    if (info != nullptr && info->category != ValueCategory::Place)
      return std::nullopt;
    return std::string("<untraced>");
  };
  // What an overloaded operator* or operator-> designates. An elided or
  // `this`-region result lives in the operand's own storage, as a
  // unique_ptr's, shared_ptr's or optional's object does; a result in a
  // region the operand's class binds lives as long as the reference stored
  // there. A raw pointer's pointee has no region: like Rust's raw
  // dereference, the unsafe code that reaches it vouches for it. On an
  // operand of a type parameter the operator is a requirement's, which
  // the instance's own operator meets; it is checked as one designating
  // the operand's storage.
  const auto operatorTarget =
      [&](const Expr *place, const ResolvedOperatorInfo *selected,
          const Expr *operand) -> std::optional<std::string> {
    if (selected == nullptr || selected->declaration == nullptr) {
      const SemanticType *type =
          operand == nullptr ? nullptr : semanticModel.findType(*operand);
      if (type != nullptr && type->kind == SemanticType::RawPointer)
        return std::nullopt;
      if (type != nullptr && containsOpenTypeParameter(*type))
        return failingPlace(operand);
      return untraced(place);
    }
    const TypeRef &result = selected->declaration->returnType();
    if (!result.reference)
      return std::nullopt;
    if (result.referenceLifetime &&
        result.referenceLifetime->name.kind != TokenKind::THIS)
      return std::nullopt;
    if (selected->borrowOrigin != BorrowOriginKind::Receiver)
      return untraced(place);
    return failingPlace(operand);
  };
  const auto arrowTarget = [&](const Get &member) {
    const ResolvedOperatorInfo *arrow =
        semanticModel.findProjectionOperator(member);
    if (arrow == nullptr || arrow->kind != OverloadedOperator::Arrow)
      arrow = semanticModel.findOperator(member);
    return operatorTarget(&member, arrow, member.object().get());
  };
  // The receiver's own storage lives for the method's `this` region, which
  // no class region is declared to outlive: the class's regions outlive it.
  // A carrier, element or reference made from it fails any other target.
  // A method's returned reference is validateReturnedReceiverRegion's to
  // check against the receiver's own storage where the reference is a place
  // it reaches; not where a carrier passed by value supplies it.
  bool receiverChecksResult = false;
  if constexpr (std::is_same_v<Declaration, FunctionDecl>)
    receiverChecksResult = demand == nullptr && currentClass &&
                           *currentClass != 0 &&
                           syntax.returnType().reference.has_value();
  const auto ownReceiverStorage = [&]() -> std::optional<std::string> {
    if ((receiverChecksResult && carrierSuppliers == 0) ||
        outlivesTarget("this"))
      return std::nullopt;
    return std::string("<receiver>");
  };
  failingPlace = [&](const Expr *place) -> std::optional<std::string> {
    if (const auto sources = regionFlowSources(place);
        sources.size() != 1 || sources.front() != place) {
      for (const Expr *source : sources)
        if (auto failed = failingPlace(source))
          return failed;
      return std::nullopt;
    }
    if (place == nullptr ||
        std::find(visited.begin(), visited.end(), place) != visited.end())
      return std::nullopt;
    // An element an owning container's subscript returns with an elided
    // region lives in the container's own storage, and an array's element
    // in the array's.
    if (const auto *index = exprAs<Index>(place)) {
      const auto *subscript = semanticModel.findOperator(*place);
      if (subscript == nullptr)
        if (const SemanticType *type = semanticModel.findType(*index->object());
            type != nullptr && type->kind == SemanticType::Array)
          return failingPlace(index->object().get());
      return operatorTarget(place, subscript, index->object().get());
    }
    if (const auto *variable = exprAs<Variable>(place)) {
      const Symbol *symbol = regionExpressionSymbol(*variable);
      if (symbol == nullptr)
        return untraced(place);
      if (symbol->bindingKind == SemanticBindingKind::Parameter) {
        if (symbol->type.kind != SemanticType::Reference)
          return "<body-owned>";
        for (const auto &parameter : syntax.parameters()) {
          if (parameter.pack ||
              parameter.name.lexeme != variable->name().lexeme)
            continue;
          if (!parameter.type.reference)
            return std::nullopt;
          if (!parameter.type.referenceLifetime)
            return "<param " + parameter.name.lexeme + ">";
          const std::string written =
              parameter.type.referenceLifetime->name.lexeme;
          if (written == "_" || outlivesTarget(written))
            return std::nullopt;
          return written;
        }
        return untraced(place);
      }
      if (symbol->bindingKind != SemanticBindingKind::LocalVariable ||
          symbol->variableDeclaration == nullptr ||
          symbol->variableDeclaration->isStatic() ||
          symbol->variableDeclaration->isThreadLocal())
        return std::nullopt;
      if (symbol->type.kind != SemanticType::Reference)
        return "<body-owned>";
      // A reference binding is never rebound: it designates what its
      // initializer designates.
      if (!symbol->variableDeclaration->initializer())
        return std::nullopt;
      visited.push_back(place);
      auto failed =
          failingPlace(symbol->variableDeclaration->initializer().get());
      visited.pop_back();
      return failed;
    }
    if (const auto *get = exprAs<Get>(place)) {
      const SemanticType objectType = memberAccessObjectType(*get);
      const MemberInfo *member = findMember(objectType, get->name());
      // A requirement's member of a type parameter lives in the object.
      if (member == nullptr && get->access().kind != TokenKind::ARROW &&
          containsOpenTypeParameter(objectType))
        return failingPlace(get->object().get());
      if (member == nullptr || member->symbol.type == SemanticType::Function)
        return untraced(place);
      // A static member lives for the program; a reference member's
      // referent lives for the region the reference holds.
      if (member->symbol.staticMember ||
          member->symbol.type.kind == SemanticType::Reference)
        return std::nullopt;
      if (get->access().kind == TokenKind::ARROW)
        return arrowTarget(*get);
      return failingPlace(get->object().get());
    }
    if (const auto *unary = exprAs<Unary>(place);
        unary != nullptr && unary->oper().kind == TokenKind::STAR)
      return operatorTarget(place, semanticModel.findOperator(*place),
                            unary->right().get());
    if (exprAs<This>(place) != nullptr)
      return ownReceiverStorage();
    const auto *call = exprAs<Call>(place);
    const auto *resolved = call ? semanticModel.findCall(*call) : nullptr;
    // A lambda's elided reference result borrows the argument its result
    // contract names, as a function's does; one written with a region
    // supplies that region. Any other callable's type writes the region
    // its result lives for, as a signature does.
    if (call != nullptr &&
        (resolved == nullptr || resolved->declaration == nullptr)) {
      const Lambda *lambda = calledLambda(*call);
      const auto *invoked = semanticModel.findLambdaCall(*call);
      if (invoked == nullptr ||
          (lambda != nullptr && (!lambda->returnType().reference ||
                                 lambda->returnType().referenceLifetime)))
        return std::nullopt;
      // A lambda's elided result borrows exactly one reference parameter;
      // any other origin is rejected where the lambda is written.
      if (invoked->borrowOrigin != BorrowOriginKind::Argument)
        return std::nullopt;
      std::vector<std::size_t> positions = invoked->borrowArguments;
      if (positions.empty())
        positions.push_back(invoked->borrowArgument);
      for (const std::size_t position : positions)
        if (position < call->arguments().size() &&
            position < invoked->parameterTypes.size() &&
            invoked->parameterTypes[position].kind == SemanticType::Reference)
          if (auto failed = failingPlace(call->arguments()[position].get()))
            return failed;
      return std::nullopt;
    }
    if (call == nullptr)
      return untraced(place);
    if (!resolved->declaration->returnType().reference)
      return std::nullopt;
    const FunctionDecl &callee = *resolved->declaration;
    const auto &written = callee.returnType().referenceLifetime;
    const auto *member = exprAs<Get>(call->callee().get());
    if (resolved->borrowOrigin == BorrowOriginKind::Receiver &&
        (!written || written->name.lexeme == "this")) {
      // A method called without a receiver expression borrows `this`.
      if (member == nullptr)
        return ownReceiverStorage();
      if (member->access().kind == TokenKind::ARROW)
        return arrowTarget(*member);
      return failingPlace(member->object().get());
    }
    if (!written && resolved->borrowOrigin == BorrowOriginKind::Argument) {
      std::vector<std::size_t> positions = resolved->borrowArguments;
      if (positions.empty())
        positions.push_back(resolved->borrowArgument);
      const std::size_t count = resolvedCallArgumentCount(*call, resolved);
      for (const std::size_t position : positions) {
        if (position >= count || position >= resolved->parameterTypes.size() ||
            resolved->parameterTypes[position].kind != SemanticType::Reference)
          continue;
        const ExprPtr *argument =
            resolvedCallArgument(*call, resolved, position);
        if (argument == nullptr || !*argument)
          continue;
        if (auto failed = failingPlace(argument->get()))
          return failed;
      }
      return std::nullopt;
    }
    if (written && written->name.kind == TokenKind::IDENTIFIER)
      for (const auto &parameter : callee.lifetimeParameters())
        if (parameter.name.lexeme == written->name.lexeme) {
          // A supplier the caller cannot trace stays the checks' it was.
          auto failed = failingSupplier(*call, callee, written->name);
          if (failed && *failed == "<local>")
            return std::nullopt;
          return failed;
        }
    // A region the callee's class binds lives as long as the reference the
    // receiver stores there, and a static one for the program.
    if (written)
      return std::nullopt;
    return untraced(place);
  };
  if (const auto *get = exprAs<Get>(returned)) {
    const auto *object = get->access().kind == TokenKind::ARROW
                             ? nullptr
                             : exprAs<Variable>(get->object().get());
    for (const auto &parameter : syntax.parameters()) {
      if (object == nullptr || parameter.pack ||
          parameter.name.lexeme != object->name().lexeme)
        continue;
      const ClassDecl *declaration = carrierClass(parameter);
      if (declaration == nullptr)
        break;
      const auto binders = declaration->lifetimeParameters();
      for (const auto &member : declaration->members()) {
        const auto *field = stmtAs<VariableDecl>(member.get());
        if (field == nullptr || field->name().lexeme != get->name().lexeme)
          continue;
        std::optional<std::string> written;
        bool implicitRegion = false;
        if (field->type().reference) {
          if (field->type().referenceLifetime)
            written = field->type().referenceLifetime->name.lexeme;
          else if (binders.size() == 1)
            written = binders.front().name.lexeme;
          else if (binders.empty())
            implicitRegion = true; // the class's one implicit region
          else
            return true; // an anonymous slot: constructor binding decides
        }
        return checkCarrierRegion(parameter, *declaration, written, get->name(),
                                  "Field '" + get->name().lexeme + "'",
                                  implicitRegion);
      }
      break;
    }
    // A value field of a nested field, of a base, or of a local reference,
    // lives in the storage of the object it is reached through. Storage this
    // function owns is the ordinary escape check's to report.
    if (const auto failed = failingPlace(get);
        failed && *failed != "<body-owned>") {
      report(get->name(),
             "Field '" + get->name().lexeme + "' lives in storage valid for " +
                 describeSupplier(*failed) +
                 ", which is not declared to outlive " + targetRegion + ".",
             "GTI-S2127");
      return false;
    }
    return true;
  }
  // Storage an owning container's subscript returns lives in the container,
  // and a dereferenced owner's object in the owner. Any other place lives
  // where failingPlace traces it.
  if (exprAs<Call>(returned) == nullptr) {
    if (const auto failed = failingPlace(returned)) {
      if (*failed == "<body-owned>") {
        if (!stored && !bound)
          return true; // MIR reports the escape of local storage
        report(expressionToken(*returned), bodyOwned, "GTI-S2017");
      } else {
        report(expressionToken(*returned),
               "The " + what +
                   (exprAs<Index>(returned) != nullptr ? " element"
                                                       : " reference") +
                   " lives in storage valid for " + describeSupplier(*failed) +
                   ", which is not declared to outlive " + targetRegion + ".",
               "GTI-S2127");
      }
      return false;
    }
    return true;
  }
  const auto *call = exprAs<Call>(returned);
  const auto *resolved = call ? semanticModel.findCall(*call) : nullptr;
  if (call != nullptr &&
      (resolved == nullptr || resolved->declaration == nullptr)) {
    // A local lambda's elided result borrows the argument it names.
    if (const auto failed = failingPlace(call)) {
      if (*failed == "<body-owned>")
        report(call->paren(), bodyOwned, "GTI-S2017");
      else
        report(call->paren(),
               "The " + what + " call borrows storage valid for " +
                   describeSupplier(*failed) +
                   ", which is not declared to outlive " + targetRegion + ".",
               "GTI-S2127");
      return false;
    }
    return true;
  }
  if (resolved == nullptr || resolved->declaration == nullptr)
    return true;
  const FunctionDecl &callee = *resolved->declaration;
  // A reference result whose own region is elided borrows the receiver or
  // the argument the elision selects, whatever regions its referent's type
  // carries.
  const bool elidedResult =
      callee.returnType().reference && !callee.returnType().referenceLifetime;
  const auto calleeRegion = demand != nullptr && demand->calleeRegion
                                ? demand->calleeRegion
                            : elidedResult ? std::optional<Token>{}
                                           : resultRegion(callee.returnType());
  const bool receiverStorage =
      (calleeRegion && calleeRegion->lexeme == "this") ||
      (elidedResult && resolved->borrowOrigin == BorrowOriginKind::Receiver);
  // A method result follows the same rule as a field read from the carrier;
  // a `this`-region or elided result borrows the carrier's own storage.
  if (const auto *member = exprAs<Get>(call->callee().get());
      member != nullptr &&
      ((calleeRegion && calleeRegion->kind == TokenKind::IDENTIFIER) ||
       receiverStorage)) {
    const auto *object = exprAs<Variable>(member->object().get());
    for (const auto &parameter : syntax.parameters()) {
      if (object == nullptr || parameter.pack ||
          parameter.name.lexeme != object->name().lexeme)
        continue;
      const ClassDecl *declaration = carrierClass(parameter);
      if (declaration == nullptr)
        return true;
      return checkCarrierRegion(
          parameter, *declaration,
          receiverStorage ? std::string("this") : calleeRegion->lexeme,
          member->name(), "Method '" + member->name().lexeme + "'");
    }
  }
  // Any other receiver's storage, or the storage of the argument an elided
  // result borrows, lives as long as that place.
  if (receiverStorage ||
      (elidedResult && resolved->borrowOrigin == BorrowOriginKind::Argument)) {
    if (const auto failed = failingPlace(call)) {
      if (*failed == "<body-owned>")
        report(call->paren(), bodyOwned, "GTI-S2017");
      else
        report(call->paren(),
               "The " + what + " call borrows storage valid for " +
                   describeSupplier(*failed) +
                   ", which is not declared to outlive " + targetRegion + ".",
               "GTI-S2127");
      return false;
    }
    return true;
  }
  if (!calleeRegion || calleeRegion->kind != TokenKind::IDENTIFIER)
    return true;
  // An explicit region argument the call writes for this region was checked
  // against its suppliers where the call is (validateCallRegionCoercions).
  if (explicitRegionCalls.contains(call)) {
    const auto binders = callee.lifetimeParameters();
    for (std::size_t index = 0;
         index < binders.size() && index < call->lifetimeArguments().size();
         ++index)
      if (binders[index].name.lexeme == calleeRegion->lexeme &&
          call->lifetimeArguments()[index].name.segments.size() == 1 &&
          call->lifetimeArguments()[index].name.last().lexeme == target)
        return true;
  }
  if (const auto supplier = failingSupplier(*call, callee, *calleeRegion)) {
    // MIR keeps checking what a local supplies.
    if (tracedSuppliersOnly && *supplier == "<local>")
      return true;
    if (*supplier == "<body-owned>") {
      report(call->paren(), bodyOwned, "GTI-S2017");
      return false;
    }
    report(call->paren(),
           "The " + what + " call's region is supplied by " +
               (supplier->front() == '<' ? describeSupplier(*supplier)
                                         : "'" + *supplier + "'") +
               ", which is not declared to outlive " + targetRegion + ".",
           "GTI-S2127");
    return false;
  }
  return true;
}

template <class Declaration>
auto SemanticVisitor::Impl::validateConstructedFlow(
    const Declaration &syntax, const Expr *value, const TypeRef &written,
    bool stored, std::vector<const Expr *> visited, bool bound) -> void {
  if (!value || written.reference || written.lifetimeArguments.empty())
    return;
  // Every source the value is taken from must satisfy the written type.
  if (const auto sources = regionFlowSources(value);
      sources.size() != 1 || sources.front() != value) {
    for (const Expr *source : sources)
      validateConstructedFlow(syntax, source, written, stored, visited, bound);
    return;
  }
  const Expr *expression = value;
  if (std::find(visited.begin(), visited.end(), expression) != visited.end())
    return;
  visited.push_back(expression);
  const auto sameRegions = [&](const std::vector<TypeRef> &regions) {
    if (regions.size() != written.lifetimeArguments.size())
      return false;
    for (std::size_t index = 0; index < regions.size(); ++index)
      if (regions[index].name.segments.size() != 1 ||
          written.lifetimeArguments[index].name.segments.size() != 1 ||
          regions[index].name.last().lexeme !=
              written.lifetimeArguments[index].name.last().lexeme ||
          regions[index].name.last().lexeme == "_")
        return false;
    return true;
  };
  // A local carrier holds what its initializer constructed, and a mutable
  // one also what was assigned to it before: one type holds them all. One
  // written with these regions had each checked against them.
  if (const auto *variable = exprAs<Variable>(expression)) {
    const Symbol *symbol = regionExpressionSymbol(*variable);
    if (symbol == nullptr ||
        symbol->bindingKind != SemanticBindingKind::LocalVariable ||
        symbol->type.kind != SemanticType::Class ||
        symbol->variableDeclaration == nullptr ||
        sameRegions(symbol->variableDeclaration->type().lifetimeArguments))
      return;
    const VariableDecl &local = *symbol->variableDeclaration;
    if (local.initializer())
      validateConstructedFlow(syntax, local.initializer().get(), written,
                              stored, visited, bound);
    if (const auto assigned = localCarrierAssignments.find(&local);
        local.isMutable() && assigned != localCarrierAssignments.end())
      for (const Expr *value : assigned->second)
        validateConstructedFlow(syntax, value, written, stored, visited, bound);
    return;
  }
  const auto *construction = semanticModel.findConstruction(*expression);
  // A call returning the carrier: each region of its result the written type
  // names must be outlived by what the call's arguments supply for it.
  if (construction == nullptr) {
    const auto *call = exprAs<Call>(expression);
    const auto *resolved = call ? semanticModel.findCall(*call) : nullptr;
    if (resolved == nullptr || resolved->declaration == nullptr)
      return;
    const TypeRef &result = resolved->declaration->returnType();
    // A result of the callee's own type parameter `T`, or a reference to
    // one, holds what the callee receives as `T` or `T&`: `gid(View(x))`
    // carries the regions `View(x)` does.
    if (const auto parameter =
            typeParameterPosition(*resolved->declaration, result)) {
      const auto &explicitTypes = call->typeArguments();
      if (explicitRegionCalls.contains(call) &&
          *parameter < explicitTypes.size() &&
          sameRegions(explicitTypes[*parameter].lifetimeArguments))
        return; // checked against the same regions where it is written
      const auto &parameters = resolved->declaration->parameters();
      for (std::size_t index = 0;
           index < parameters.size() && index < call->arguments().size();
           ++index) {
        if (parameters[index].pack)
          break;
        if (typeParameterPosition(*resolved->declaration,
                                  parameters[index].type) == parameter)
          validateConstructedFlow(syntax, call->arguments()[index].get(),
                                  written, stored, visited, bound);
      }
      return;
    }
    if (result.reference || result.name.segments.empty() ||
        written.name.segments.empty() ||
        result.name.last().lexeme != written.name.last().lexeme)
      return;
    const auto named = bodyRegionNames(syntax);
    for (std::size_t index = 0; index < result.lifetimeArguments.size() &&
                                index < written.lifetimeArguments.size();
         ++index) {
      const NamePath &from = result.lifetimeArguments[index].name;
      const NamePath &to = written.lifetimeArguments[index].name;
      if (from.segments.size() != 1 || to.segments.size() != 1 ||
          from.last().kind != TokenKind::IDENTIFIER ||
          from.last().lexeme == "_" || from.last().lexeme == "static" ||
          !contains(named, to.last().lexeme))
        continue;
      const RegionDemand demand{.region = to.last().lexeme,
                                .stored = stored,
                                .bound = bound,
                                .calleeRegion = from.last()};
      if (!validateRegionFlow(syntax, expression, {}, &demand))
        return;
    }
    return;
  }
  if (construction->declaration == nullptr ||
      construction->constructedType.kind != SemanticType::Class)
    return;
  // A construction writing these regions was checked where it is.
  if (const auto *call = exprAs<Call>(expression);
      call != nullptr && explicitRegionCalls.contains(call) &&
      sameRegions(call->lifetimeArguments()))
    return;
  const ExprList *arguments = nullptr;
  if (const auto *call = exprAs<Call>(expression))
    arguments = &call->arguments();
  else if (const auto *direct = exprAs<DirectInitializer>(expression);
           direct != nullptr && direct->designators().empty())
    arguments = &direct->arguments();
  auto id = resolveClassPath(written.name, currentNamespace);
  if (!id)
    id = resolveClassPathGlobally(written.name, currentNamespace);
  const ClassId constructed = construction->constructedType.classId;
  if (arguments == nullptr || !id || *id == 0 || *id > classes.size() ||
      classes[*id - 1].declaration == nullptr || constructed == 0 ||
      constructed > classes.size() ||
      classes[constructed - 1].declaration != classes[*id - 1].declaration)
    return;
  const auto named = bodyRegionNames(syntax);
  const auto binders = classes[*id - 1].declaration->lifetimeParameters();
  const auto mapped =
      [&](const std::string &binder) -> std::optional<std::string> {
    for (std::size_t index = 0;
         index < binders.size() && index < written.lifetimeArguments.size();
         ++index)
      if (binders[index].name.lexeme == binder) {
        const auto &argument = written.lifetimeArguments[index].name;
        if (argument.segments.size() == 1 &&
            contains(named, argument.last().lexeme))
          return argument.last().lexeme;
        return std::nullopt;
      }
    return std::nullopt;
  };
  const auto &parameters = construction->declaration->parameters();
  if (std::any_of(parameters.begin(), parameters.end(),
                  [](const Parameter &parameter) { return parameter.pack; }))
    return;
  for (std::size_t index = 0;
       index < parameters.size() && index < arguments->size(); ++index) {
    const TypeRef &type = parameters[index].type;
    if (type.reference) {
      if (!type.referenceLifetime)
        continue;
      const auto region = mapped(type.referenceLifetime->name.lexeme);
      if (!region)
        continue;
      const RegionDemand demand{
          .region = *region, .stored = stored, .bound = bound};
      if (!validateReturnedCallRegion(syntax, (*arguments)[index], {}, &demand))
        return;
      continue;
    }
    if (type.lifetimeArguments.empty())
      continue;
    // A carrier argument holds the regions its own type binds.
    TypeRef nested = type;
    for (auto &argument : nested.lifetimeArguments)
      if (argument.name.segments.size() == 1) {
        const auto region = mapped(argument.name.last().lexeme);
        argument.name.segments.back().lexeme = region ? *region : "_";
      }
    validateConstructedFlow(syntax, (*arguments)[index].get(), nested, stored,
                            visited, bound);
  }
}

template bool
SemanticVisitor::Impl::validateRegionFlow(const FunctionDecl &, const Expr *,
                                          std::vector<const Expr *>,
                                          const RegionDemand *);
template bool
SemanticVisitor::Impl::validateRegionFlow(const ConstructorDecl &, const Expr *,
                                          std::vector<const Expr *>,
                                          const RegionDemand *);
template void SemanticVisitor::Impl::validateConstructedFlow(
    const FunctionDecl &, const Expr *, const TypeRef &, bool,
    std::vector<const Expr *>, bool);
template void SemanticVisitor::Impl::validateConstructedFlow(
    const ConstructorDecl &, const Expr *, const TypeRef &, bool,
    std::vector<const Expr *>, bool);
template bool SemanticVisitor::Impl::validateRegionFlow(
    const LambdaRegionScope &, const Expr *, std::vector<const Expr *>,
    const RegionDemand *);
template void SemanticVisitor::Impl::validateConstructedFlow(
    const LambdaRegionScope &, const Expr *, const TypeRef &, bool,
    std::vector<const Expr *>, bool);

auto SemanticVisitor::Impl::validateBoundRegions(
    const VariableDecl &declaration) -> void {
  if (lambdaDepth != 0 || !declaration.initializer() ||
      declaration.isRangeBinding())
    return;
  const auto check = [&](const auto &syntax) {
    const TypeRef &written = declaration.type();
    if (written.reference) {
      if (!written.referenceLifetime ||
          written.referenceLifetime->name.kind != TokenKind::IDENTIFIER ||
          !contains(bodyRegionNames(syntax),
                    written.referenceLifetime->name.lexeme))
        return;
      const RegionDemand demand{
          .region = written.referenceLifetime->name.lexeme, .bound = true};
      (void)validateRegionFlow(syntax, declaration.initializer().get(), {},
                               &demand);
      return;
    }
    validateConstructedFlow(syntax, declaration.initializer().get(), written,
                            false, {}, true);
  };
  if (currentFunctionDeclaration != nullptr)
    check(*currentFunctionDeclaration);
  else if (currentConstructorDeclaration != nullptr)
    check(*currentConstructorDeclaration);
}

auto SemanticVisitor::Impl::validateAssignedRegions(const Assign &assign,
                                                    const Symbol *target)
    -> void {
  if (lambdaDepth != 0 || target == nullptr || !assign.value())
    return;
  if (target->bindingKind == SemanticBindingKind::LocalVariable &&
      target->variableDeclaration != nullptr &&
      target->type.kind == SemanticType::Class)
    localCarrierAssignments[target->variableDeclaration].push_back(
        assign.value().get());
  std::optional<TypeRef> written;
  if (target->bindingKind == SemanticBindingKind::Parameter &&
      target->parameterDeclaration != nullptr &&
      !target->parameterDeclaration->pack)
    written = target->parameterDeclaration->type;
  else if (target->bindingKind == SemanticBindingKind::LocalVariable &&
           target->variableDeclaration != nullptr &&
           !target->variableDeclaration->type().reference)
    written = target->variableDeclaration->type();
  if (!written)
    return;
  // A reference parameter's referent outlives the call: what is assigned
  // through it must live for the regions its written type gives it.
  written->reference.reset();
  written->referenceLifetime.reset();
  if (currentFunctionDeclaration != nullptr)
    validateConstructedFlow(*currentFunctionDeclaration, assign.value().get(),
                            *written, false, {}, true);
  else if (currentConstructorDeclaration != nullptr)
    validateConstructedFlow(*currentConstructorDeclaration,
                            assign.value().get(), *written, false, {}, true);
}

auto SemanticVisitor::Impl::validateCallRegionCoercions(const Call &call)
    -> void {
  if (lambdaDepth != 0)
    return;
  const auto run = [&](const auto &syntax) {
    const auto named = bodyRegionNames(syntax);
    const auto namedRegion =
        [&](const TypeRef &argument) -> std::optional<std::string> {
      if (argument.name.segments.size() != 1 ||
          !contains(named, argument.name.last().lexeme))
        return std::nullopt;
      return argument.name.last().lexeme;
    };
    // A construction or call writing explicit regions (`View<a>(x)`,
    // `id<a>(x)`): each argument the constructor or callee takes in one of
    // those regions must outlive the region written for it.
    if (!call.lifetimeArguments().empty() &&
        std::all_of(call.lifetimeArguments().begin(),
                    call.lifetimeArguments().end(),
                    [&](const TypeRef &argument) {
                      return namedRegion(argument).has_value();
                    })) {
      if (const auto *construction = semanticModel.findConstruction(call)) {
        const ClassId id = construction->constructedType.classId;
        if (construction->declaration != nullptr &&
            construction->constructedType.kind == SemanticType::Class &&
            id != 0 && id <= classes.size() &&
            classes[id - 1].declaration != nullptr) {
          TypeRef written(classes[id - 1].declaration->name(), {});
          written.lifetimeArguments = call.lifetimeArguments();
          validateConstructedFlow(syntax, &call, written, false, {}, true);
          explicitRegionCalls.insert(&call);
        }
      } else if (const auto *resolved = semanticModel.findCall(call);
                 resolved != nullptr && resolved->declaration != nullptr &&
                 exprAs<Get>(call.callee().get()) == nullptr) {
        const FunctionDecl &callee = *resolved->declaration;
        const auto binders = callee.lifetimeParameters();
        const auto mapped =
            [&](const std::string &binder) -> std::optional<std::string> {
          for (std::size_t index = 0; index < binders.size() &&
                                      index < call.lifetimeArguments().size();
               ++index)
            if (binders[index].name.lexeme == binder)
              return namedRegion(call.lifetimeArguments()[index]);
          return std::nullopt;
        };
        const auto &parameters = callee.parameters();
        if (std::none_of(
                parameters.begin(), parameters.end(),
                [](const Parameter &parameter) { return parameter.pack; })) {
          for (std::size_t index = 0;
               index < parameters.size() && index < call.arguments().size();
               ++index) {
            const TypeRef &type = parameters[index].type;
            if (type.reference) {
              if (!type.referenceLifetime)
                continue;
              if (const auto region =
                      mapped(type.referenceLifetime->name.lexeme)) {
                const RegionDemand demand{.region = *region, .bound = true};
                (void)validateRegionFlow(syntax, call.arguments()[index].get(),
                                         {}, &demand);
              }
              continue;
            }
            if (type.lifetimeArguments.empty())
              continue;
            TypeRef nested = type;
            for (auto &argument : nested.lifetimeArguments)
              if (argument.name.segments.size() == 1) {
                const auto region = mapped(argument.name.last().lexeme);
                argument.name.segments.back().lexeme = region ? *region : "_";
              }
            validateConstructedFlow(syntax, call.arguments()[index].get(),
                                    nested, false, {}, true);
          }
          explicitRegionCalls.insert(&call);
        }
      }
    }
    // An explicit type argument naming regions (`gid<View<a>>(x)`): what
    // the callee takes as that type parameter, by value or by reference,
    // must hold what the written type gives it.
    if (!call.typeArguments().empty() &&
        exprAs<Get>(call.callee().get()) == nullptr &&
        semanticModel.findConstruction(call) == nullptr)
      if (const auto *resolved = semanticModel.findCall(call);
          resolved != nullptr && resolved->declaration != nullptr) {
        const FunctionDecl &callee = *resolved->declaration;
        const auto &parameters = callee.parameters();
        for (std::size_t index = 0;
             index < parameters.size() && index < call.arguments().size();
             ++index) {
          if (parameters[index].pack)
            break;
          const auto position =
              typeParameterPosition(callee, parameters[index].type);
          if (!position || *position >= call.typeArguments().size())
            continue;
          const TypeRef &type = call.typeArguments()[*position];
          if (type.reference || type.lifetimeArguments.empty() ||
              !std::all_of(type.lifetimeArguments.begin(),
                           type.lifetimeArguments.end(),
                           [&](const TypeRef &argument) {
                             return namedRegion(argument).has_value();
                           }))
            continue;
          validateConstructedFlow(syntax, call.arguments()[index].get(), type,
                                  false, {}, true);
          explicitRegionCalls.insert(&call);
        }
      }
    // An argument a method takes as one of its class's type parameters is
    // stored as the element type the receiver's written type binds there:
    // `out.push_back(v)` for `std::vector<View<a>>& out`.
    const auto *member = exprAs<Get>(call.callee().get());
    const auto *resolved = semanticModel.findCall(call);
    if (member == nullptr || member->access().kind != TokenKind::DOT ||
        resolved == nullptr || resolved->declaration == nullptr)
      return;
    const Expr *receiver = member->object().get();
    while (const auto *group = exprAs<Grouping>(receiver))
      receiver = group->expression().get();
    std::optional<TypeRef> written;
    if (const auto *variable = exprAs<Variable>(receiver)) {
      const Symbol *symbol = regionExpressionSymbol(*variable);
      if (symbol != nullptr &&
          symbol->bindingKind == SemanticBindingKind::Parameter &&
          symbol->parameterDeclaration != nullptr &&
          !symbol->parameterDeclaration->pack)
        written = symbol->parameterDeclaration->type;
      else if (symbol != nullptr &&
               symbol->bindingKind == SemanticBindingKind::LocalVariable &&
               symbol->variableDeclaration != nullptr)
        written = symbol->variableDeclaration->type();
    } else if (const auto *field = exprAs<Get>(receiver);
               field != nullptr && field->access().kind == TokenKind::DOT &&
               exprAs<This>(field->object().get()) != nullptr && currentClass &&
               *currentClass != 0 && *currentClass <= classes.size() &&
               classes[*currentClass - 1].declaration != nullptr) {
      for (const auto &item : classes[*currentClass - 1].declaration->members())
        if (const auto *declaration = stmtAs<VariableDecl>(item.get());
            declaration != nullptr &&
            declaration->name().lexeme == field->name().lexeme)
          written = declaration->type();
    }
    if (!written || written->arguments.empty())
      return;
    auto id = resolveClassPath(written->name, currentNamespace);
    if (!id)
      id = resolveClassPathGlobally(written->name, currentNamespace);
    if (!id || *id == 0 || *id > classes.size() ||
        classes[*id - 1].declaration == nullptr)
      return;
    std::vector<std::string> typeParameters;
    for (const auto &parameter :
         classes[*id - 1].declaration->genericParameters())
      if (!parameter.lifetimeKeyword && !parameter.valueType)
        typeParameters.push_back(parameter.name.lexeme);
    const auto &parameters = resolved->declaration->parameters();
    for (std::size_t index = 0;
         index < parameters.size() && index < call.arguments().size();
         ++index) {
      const TypeRef &type = parameters[index].type;
      if (parameters[index].pack || type.name.segments.size() != 1 ||
          !type.arguments.empty() || !type.lifetimeArguments.empty() ||
          !type.pointers.empty())
        continue;
      for (std::size_t position = 0; position < typeParameters.size() &&
                                     position < written->arguments.size();
           ++position)
        if (typeParameters[position] == type.name.last().lexeme &&
            !written->arguments[position].reference &&
            !written->arguments[position].lifetimeArguments.empty())
          validateConstructedFlow(syntax, call.arguments()[index].get(),
                                  written->arguments[position], false, {},
                                  true);
    }
  };
  if (currentFunctionDeclaration != nullptr)
    run(*currentFunctionDeclaration);
  else if (currentConstructorDeclaration != nullptr)
    run(*currentConstructorDeclaration);
}

auto SemanticVisitor::Impl::validateCallTypeOutlives(const Call &call,
                                                     const FunctionDecl &callee)
    -> void {
  if (currentFunctionDeclaration == nullptr)
    return;
  const FunctionDecl &caller = *currentFunctionDeclaration;
  std::vector<std::string> calleeTypes;
  for (const auto &parameter : callee.genericParameters())
    if (!parameter.lifetimeKeyword)
      calleeTypes.push_back(parameter.name.lexeme);
  std::vector<std::string> callerTypes;
  for (const auto &parameter : caller.genericParameters())
    if (!parameter.lifetimeKeyword)
      callerTypes.push_back(parameter.name.lexeme);
  // What the call binds to a callee type parameter: an explicit type
  // argument, or the written type of an argument whose parameter is T.
  const auto binding = [&](const std::string &name) -> std::optional<TypeRef> {
    for (std::size_t index = 0;
         index < calleeTypes.size() && index < call.typeArguments().size();
         ++index)
      if (calleeTypes[index] == name)
        return call.typeArguments()[index];
    const auto &parameters = callee.parameters();
    for (std::size_t index = 0;
         index < parameters.size() && index < call.arguments().size();
         ++index) {
      if (parameters[index].pack ||
          parameters[index].type.name.segments.size() != 1 ||
          parameters[index].type.name.last().lexeme != name)
        continue;
      const Expr *argument = call.arguments()[index].get();
      while (const auto *group = exprAs<Grouping>(argument))
        argument = group->expression().get();
      const auto *variable = exprAs<Variable>(argument);
      if (variable == nullptr)
        continue;
      for (const auto &own : caller.parameters())
        if (own.name.lexeme == variable->name().lexeme &&
            own.type.name.segments.size() == 1 &&
            contains(callerTypes, own.type.name.last().lexeme)) {
          TypeRef bound = own.type;
          bound.reference.reset();
          return bound;
        }
    }
    return std::nullopt;
  };
  // Declared relations, plus implied bounds: a parameter written `X&<r>`
  // implies that every caller type parameter X stores outlives r. Storage is
  // structural: fields, bases and enum payloads after substitution. A raw
  // pointee and a phantom argument are not stored, so they gain nothing.
  auto relations = declaredOutlives(caller);
  const auto stored = [&](const auto &self, const TypeRef &type,
                          std::vector<std::string> &out,
                          std::size_t depth) -> void {
    if (depth > 8 || !type.pointers.empty())
      return;
    if (type.name.segments.size() == 1 && type.arguments.empty() &&
        contains(callerTypes, type.name.last().lexeme)) {
      if (!contains(out, type.name.last().lexeme))
        out.push_back(type.name.last().lexeme);
      return;
    }
    if (type.arguments.empty())
      return;
    std::vector<std::string> formals;
    std::vector<const TypeRef *> members;
    std::vector<TypeRef> payloads;
    const auto formalsOf = [&](const std::vector<GenericParameter> &params) {
      for (const auto &parameter : params)
        if (!parameter.lifetimeKeyword)
          formals.push_back(parameter.name.lexeme);
    };
    auto classId = resolveClassPath(type.name, currentNamespace);
    if (!classId)
      classId = resolveClassPathGlobally(type.name, currentNamespace);
    auto enumId =
        classId ? std::nullopt : resolveEnumPath(type.name, currentNamespace);
    if (!classId && !enumId)
      enumId = resolveEnumPathGlobally(type.name, currentNamespace);
    if (classId && *classId <= classes.size() &&
        classes[*classId - 1].declaration != nullptr) {
      const ClassDecl &decl = *classes[*classId - 1].declaration;
      formalsOf(decl.genericParameters());
      for (const auto &base : decl.bases())
        members.push_back(&base.type);
      for (const auto &member : decl.members())
        if (const auto *field = stmtAs<VariableDecl>(member.get());
            field != nullptr && !field->isStatic())
          members.push_back(&field->type());
    } else if (enumId && *enumId <= enums.size() &&
               enums[*enumId - 1].declaration != nullptr) {
      const EnumDecl &decl = *enums[*enumId - 1].declaration;
      formalsOf(decl.genericParameters());
      for (const auto &enumerator : decl.enumerators())
        for (const auto &field : enumerator.payload)
          members.push_back(&field.type);
    } else {
      // An unresolved container: conservatively, every argument is stored.
      for (const auto &argument : type.arguments)
        self(self, argument, out, depth + 1);
      return;
    }
    // Substitute the container's formals by this use's arguments.
    const auto substitute = [&](const auto &again,
                                const TypeRef &member) -> TypeRef {
      if (member.name.segments.size() == 1 && member.arguments.empty())
        for (std::size_t index = 0;
             index < formals.size() && index < type.arguments.size(); ++index)
          if (formals[index] == member.name.last().lexeme) {
            TypeRef actual = type.arguments[index];
            actual.pointers.insert(actual.pointers.end(),
                                   member.pointers.begin(),
                                   member.pointers.end());
            if (member.reference)
              actual.reference = member.reference;
            return actual;
          }
      TypeRef copy = member;
      for (auto &argument : copy.arguments)
        argument = again(again, argument);
      return copy;
    };
    for (const TypeRef *member : members)
      self(self, substitute(substitute, *member), out, depth + 1);
  };
  for (const auto &parameter : caller.parameters())
    if (parameter.type.referenceLifetime) {
      TypeRef referent = parameter.type;
      referent.reference.reset();
      referent.referenceLifetime.reset();
      std::vector<std::string> reached;
      stored(stored, referent, reached, 0);
      for (const auto &name : reached)
        relations.emplace_back(name,
                               parameter.type.referenceLifetime->name.lexeme);
    }
  const auto holds = [&](const std::string &longer,
                         const std::string &shorter) {
    if (longer == shorter)
      return true;
    std::vector<std::string> reached{longer};
    for (bool grew = true; grew;) {
      grew = false;
      for (const auto &[from, to] : relations)
        if (contains(reached, from) &&
            (!contains(reached, to) || to == "static")) {
          if (to == shorter || to == "static")
            return true;
          reached.push_back(to);
          grew = true;
        }
    }
    return false;
  };
  for (const auto &[longer, shorter] : declaredOutlives(callee)) {
    if (!contains(calleeTypes, longer) || shorter != "static")
      continue;
    const auto bound = binding(longer);
    if (!bound || bound->name.segments.size() != 1 || bound->reference)
      continue;
    const std::string &name = bound->name.last().lexeme;
    if (!contains(callerTypes, name))
      continue; // A concrete type: its own regions decide (not checked here).
    if (holds(name, shorter))
      continue;
    report(call.paren(),
           "This call requires type '" + name + "' to outlive '" + shorter +
               "', which the caller does not establish.",
           "GTI-S2127");
    return;
  }
}

auto SemanticVisitor::Impl::hasExplicitBorrowContract(
    const FunctionDecl &syntax) -> bool {
  // Draft RFC 0015: an async declaration's task contract is synthesized from
  // its parameters (genericReturnBorrowContract); the body never refines it.
  if (syntax.isAsync())
    return true;
  // `static` keeps the inferred static-storage origin; the declared region is
  // checked against it, not substituted for it.
  // Only `this` and a region the function itself binds state a contract:
  // class-bound (stored) regions are what the existing inference derives
  // from the receiver's fields.
  const auto region = resultRegion(syntax.returnType());
  if (!region)
    return false;
  // `this` states the receiver contract.
  if (region->kind == TokenKind::THIS || region->lexeme == "this")
    return true;
  const auto parameters = syntax.lifetimeParameters();
  if (std::any_of(parameters.begin(), parameters.end(),
                  [&](const GenericParameter &parameter) {
                    return parameter.name.lexeme == region->lexeme;
                  }))
    return true;
  // A class-bound region that a parameter is also written in names that
  // parameter as a supplier: the signature states the relationship.
  if (region->kind == TokenKind::STATIC || region->lexeme == "static" ||
      region->lexeme == "_")
    return false;
  return std::any_of(syntax.parameters().begin(), syntax.parameters().end(),
                     [&](const Parameter &parameter) {
                       std::vector<std::string> names;
                       collectRegionNames(parameter.type, names);
                       return contains(names, region->lexeme);
                     });
}

// The one parameter a declaration's explicit result contract names: the
// parameter its result region binds. Empty for an inferred, receiver or
// multi-supplier one.
auto SemanticVisitor::Impl::declaredContractParameter(
    const FunctionDecl &syntax, const SemanticType &returnType,
    std::span<const SemanticType> parameterTypes) const
    -> std::optional<std::size_t> {
  if (!hasExplicitBorrowContract(syntax))
    return std::nullopt;
  (void)returnType;
  const auto lifetime = explicitLifetimeResult(syntax, parameterTypes, 0);
  if (lifetime.kind != ExplicitLifetimeResult::Kind::Region ||
      lifetime.parameters.size() != 1)
    return std::nullopt;
  return lifetime.parameters.front();
}

// RFC 0004 elision, as Rust: a free function result written as a bare type
// parameter (`fn f<I>(i: I, v: &T) -> I`) carries exactly the regions of that
// parameter's argument, so only inputs whose written types mention it supply
// the result.
auto SemanticVisitor::Impl::typeParameterResultSuppliers(
    const FunctionInfo &function) -> std::optional<std::vector<bool>> {
  if (function.explicitReturnBorrowOrigin ||
      (function.ownerClass != 0 && !function.staticMember))
    return std::nullopt;
  const FunctionDecl *syntax = function.bodyDeclaration();
  if (syntax == nullptr ||
      syntax->parameters().size() != function.parameterTypes.size() ||
      std::any_of(syntax->parameters().begin(), syntax->parameters().end(),
                  [](const Parameter &candidate) { return candidate.pack; }))
    return std::nullopt;
  const TypeRef &written = syntax->returnType();
  if (written.reference || !written.pointers.empty() ||
      !written.arguments.empty() || !written.lifetimeArguments.empty() ||
      written.qualifiedOwner || written.name.segments.size() != 1)
    return std::nullopt;
  const std::string &name = written.name.last().lexeme;
  if (std::none_of(syntax->genericParameters().begin(),
                   syntax->genericParameters().end(),
                   [&](const GenericParameter &parameter) {
                     return !parameter.pack && !parameter.valueType &&
                            parameter.name.lexeme == name;
                   }))
    return std::nullopt;
  const std::function<bool(const TypeRef &)> mentions =
      [&](const TypeRef &type) -> bool {
    if (type.name.segments.size() == 1 && type.name.last().lexeme == name)
      return true;
    if (type.qualifiedOwner && mentions(*type.qualifiedOwner))
      return true;
    return std::any_of(type.arguments.begin(), type.arguments.end(), mentions);
  };
  std::vector<bool> suppliers;
  for (const Parameter &parameter : syntax->parameters())
    suppliers.push_back(mentions(parameter.type));
  return suppliers;
}

auto SemanticVisitor::Impl::narrowToTypeParameterSuppliers(
    FunctionInfo &function) -> void {
  if (function.returnBorrowOrigin != BorrowOriginKind::Argument)
    return;
  const auto suppliers = typeParameterResultSuppliers(function);
  if (!suppliers)
    return;
  std::vector<std::size_t> kept;
  const auto candidates =
      function.returnBorrowParameters.empty()
          ? std::vector<std::size_t>{function.returnBorrowParameter}
          : function.returnBorrowParameters;
  for (const std::size_t index : candidates)
    if (index < suppliers->size() && (*suppliers)[index])
      kept.push_back(index);
  function.returnBorrowParameters.clear();
  if (kept.empty()) {
    function.returnBorrowOrigin = BorrowOriginKind::None;
    function.returnBorrowParameter = 0;
    return;
  }
  function.returnBorrowParameter = kept.front();
  if (kept.size() > 1)
    function.returnBorrowParameters = std::move(kept);
}

// RFC 0004: a free or static function whose carrier result no input can
// supply (no reference parameter and no parameter holding a borrow) has an
// implicitly `static` result. It names no exact place; MIR proves that every
// stored dependency of every returned value is rooted in immutable static
// storage. A mutable stored path is never static.
auto SemanticVisitor::Impl::implicitStaticCarrierResult(
    const SemanticType &returnType,
    const std::vector<SemanticType> &parameterTypes, ClassId ownerClass,
    bool staticMember, IntrinsicKind intrinsic) const -> bool {
  if (intrinsic != IntrinsicKind::None || (ownerClass != 0 && !staticMember) ||
      (returnType.kind != SemanticType::Class &&
       returnType.kind != SemanticType::Enum) ||
      containsOpenTypeParameter(returnType) ||
      !containsBorrowedState(returnType))
    return false;
  std::vector<SemanticType> expanded;
  for (const SemanticType &type : parameterTypes)
    SemanticType::appendExpandedArgument(expanded, type);
  for (const SemanticType &parameter : expanded)
    if (parameter.kind == SemanticType::Reference ||
        parameter.kind == SemanticType::Unknown ||
        containsOpenTypeParameter(parameter) ||
        containsBorrowedState(parameter))
      return false;
  const auto inventory = storedReferenceInventory(returnType);
  return inventory && !inventory->empty() &&
         std::all_of(inventory->begin(), inventory->end(),
                     [](const StoredReferencePath &path) {
                       return path.reference.kind == SemanticType::Reference &&
                              path.reference.referenceAccess ==
                                  AccessMode::ReadOnly;
                     });
}

// RFC 0004 elision as a complete declaration contract, from types alone. Every
// reference-bearing result path may be supplied by every eligible input: a
// free function's reference and borrowed-state parameters, or a method's
// receiver (its own storage unless consumed, and the regions it stores). A
// mutable result path accepts only mutable sources. The body is checked
// against this upper bound in MIR; nothing is inferred from it.
auto SemanticVisitor::Impl::signatureCompleteReturnBorrow(
    const FunctionInfo &function, ReceiverMutability receiverMutability,
    const SemanticType &concreteReceiver)
    -> std::optional<FunctionBorrowDependencySummary> {
  const SemanticType &result = function.returnType;
  const bool directReference =
      result.kind == SemanticType::Reference && result.arguments.size() == 1;
  std::optional<std::vector<StoredReferencePath>> inventory;
  if (directReference)
    inventory = std::vector<StoredReferencePath>{{.reference = result}};
  else
    inventory = storedReferenceInventory(result);
  if (!inventory || inventory->empty())
    return std::nullopt;
  const auto alternatives =
      directReference ? std::optional{std::vector<BorrowAlternativePath>{}}
                      : storedBorrowAlternativeInventory(result);
  if (!alternatives)
    return std::nullopt;
  // Complete contracts cannot describe an escaping mutable dependency graph:
  // an unconditional carrier result with a mutable stored path keeps its base
  // origin. A conditional one (a payload enum alternative) needs its complete
  // set for a selection; each of its mutable paths must then have exactly
  // one supplier, a single exclusive edge (Rust's sole-input elision).
  if (!directReference && alternatives->empty() &&
      std::any_of(inventory->begin(), inventory->end(), [](const auto &path) {
        return path.reference.referenceAccess == AccessMode::Mutable;
      }))
    return std::nullopt;

  struct Source {
    BorrowOriginKind origin;
    std::size_t parameter;
    std::vector<SymbolId> fields;
    std::vector<BorrowDependencyCondition> conditions;
    AccessMode access;
    // The stored reference this source reaches; Unknown for caller storage,
    // which may hold a referent of any type.
    SemanticType reference = SemanticType::Unknown;
    SymbolId globalRoot = 0;
  };
  std::vector<Source> sources;
  // A value's stored regions, each reached through its own field path.
  // The class region a stored-region result names (`int&<a> get()`).
  std::string storedRegion;
  const auto addStored = [&](BorrowOriginKind origin, std::size_t parameter,
                             const SemanticType &type) -> bool {
    const auto paths = storedReferenceInventory(type);
    if (!paths)
      return false;
    for (const auto &path : *paths) {
      // A result in one class region is supplied only by fields written in
      // that region; a field that writes no region holds the implicit one.
      if (origin == BorrowOriginKind::Receiver && !storedRegion.empty() &&
          !path.fields.empty() && path.fields.front().declaration != nullptr) {
        std::vector<std::string> names;
        collectRegionNames(path.fields.front().declaration->type(), names);
        if (!names.empty() && !contains(names, storedRegion))
          continue;
      }
      auto fields = storedFieldSymbols(type, path.fields);
      auto conditions = storedConditionSymbols(type, path.conditions);
      if (fields.size() != path.fields.size() || !conditions)
        return false;
      sources.push_back({origin, parameter, std::move(fields),
                         std::move(*conditions), path.reference.referenceAccess,
                         path.reference});
    }
    return true;
  };
  // An explicit contract names its suppliers: the receiver or the listed
  // parameters. Otherwise a method elides to its receiver and a free
  // function to every borrow-carrying input.
  const bool method = function.ownerClass != 0 && !function.staticMember;
  std::vector<std::size_t> namedParameters;
  bool receiverSupplies = method;
  bool parametersSupply = !method;
  bool storedOnly = false;
  if (function.explicitReturnBorrowOrigin) {
    switch (function.returnBorrowOrigin) {
    case BorrowOriginKind::Receiver:
      if (!method)
        return std::nullopt;
      receiverSupplies = true;
      // A stored class region is also supplied by the parameter lanes
      // written in it (RFC 0004): the contract is their union.
      parametersSupply = !function.returnBorrowParameters.empty();
      namedParameters = function.returnBorrowParameters;
      break;
    case BorrowOriginKind::Argument:
      receiverSupplies = false;
      parametersSupply = true;
      namedParameters = function.returnBorrowParameters.empty()
                            ? std::vector{function.returnBorrowParameter}
                            : function.returnBorrowParameters;
      break;
    default:
      return std::nullopt;
    }
  } else if (!method &&
             function.returnBorrowOrigin == BorrowOriginKind::Argument) {
    // The elided base origin already names the suppliers, such as the one
    // parameter an iterator result moves from; the complete contract maps
    // fields of those suppliers only.
    namedParameters = function.returnBorrowParameters.empty()
                          ? std::vector{function.returnBorrowParameter}
                          : function.returnBorrowParameters;
  }
  // A result written with a region the class binds names the receiver's
  // stored regions, not the receiver itself (`int&<data> get()` in
  // `S<lifetime data>`), whether or not that counts as an explicit contract.
  if (method)
    if (const FunctionDecl *syntax = function.bodyDeclaration()) {
      const auto lifetime = explicitLifetimeResult(
          *syntax, function.parameterTypes, function.ownerClass);
      storedOnly = lifetime.classBinder;
      if (lifetime.classBinder)
        storedRegion = lifetime.region;
    }
  const auto named = [&](std::size_t index) {
    return namedParameters.empty() ||
           std::find(namedParameters.begin(), namedParameters.end(), index) !=
               namedParameters.end();
  };
  if (receiverSupplies) {
    const SemanticType receiver = concreteReceiver.kind == SemanticType::Class
                                      ? concreteReceiver
                                      : openClassType(function.ownerClass);
    if (receiverMutability != ReceiverMutability::Consuming && !storedOnly)
      sources.push_back({BorrowOriginKind::Receiver,
                         0,
                         {},
                         {},
                         receiverAllowsMutation(receiverMutability)
                             ? AccessMode::Mutable
                             : AccessMode::ReadOnly});
    if (!addStored(BorrowOriginKind::Receiver, 0, receiver))
      return std::nullopt;
  }
  // A free function's result written as a bare type parameter carries
  // exactly that parameter's regions; a reference to one supplies what its
  // referent stores, not itself.
  std::optional<std::vector<bool>> typeParameterSuppliers;
  if (parametersSupply && !function.explicitReturnBorrowOrigin)
    typeParameterSuppliers = typeParameterResultSuppliers(function);
  if (parametersSupply) {
    // Named positions are expanded: a concrete pack supplies per lane.
    std::vector<SemanticType> expanded;
    for (const SemanticType &type : function.parameterTypes)
      SemanticType::appendExpandedArgument(expanded, type);
    if (typeParameterSuppliers &&
        typeParameterSuppliers->size() != expanded.size())
      typeParameterSuppliers.reset();
    for (std::size_t index = 0; index < expanded.size(); ++index) {
      if (!named(index))
        continue;
      const SemanticType &parameter = expanded[index];
      if (typeParameterSuppliers) {
        if (!(*typeParameterSuppliers)[index])
          continue;
        const SemanticType &stored =
            parameter.kind == SemanticType::Reference &&
                    parameter.arguments.size() == 1
                ? parameter.arguments.front()
                : parameter;
        if (containsBorrowedState(stored) &&
            !addStored(BorrowOriginKind::Argument, index, stored))
          return std::nullopt;
        continue;
      }
      if (parameter.kind == SemanticType::Reference &&
          parameter.arguments.size() == 1) {
        sources.push_back({BorrowOriginKind::Argument,
                           index,
                           {},
                           {},
                           parameter.referenceAccess});
        if (containsBorrowedState(parameter.arguments.front()) &&
            !addStored(BorrowOriginKind::Argument, index,
                       parameter.arguments.front()))
          return std::nullopt;
      } else if (containsBorrowedState(parameter) &&
                 !addStored(BorrowOriginKind::Argument, index, parameter)) {
        return std::nullopt;
      }
    }
  }

  // A result with no borrow-carrying input is `static`; an exact static
  // place the body refines it to supplies every stored path. MIR proves each
  // returned loan against it.
  if (sources.empty() && !method &&
      function.returnBorrowOrigin == BorrowOriginKind::Global &&
      function.returnBorrowPlace && function.returnBorrowPlace->valid()) {
    Source global{.origin = BorrowOriginKind::Global,
                  .parameter = 0,
                  .access = AccessMode::ReadOnly,
                  .globalRoot = function.returnBorrowPlace->root};
    for (const PlaceProjection &projection :
         function.returnBorrowPlace->projections) {
      if (projection.kind != PlaceProjectionKind::Field)
        return std::nullopt;
      global.fields.push_back(projection.field);
    }
    sources.push_back(std::move(global));
  }
  FunctionBorrowDependencySummary summary{.possibleAlternatives =
                                              *alternatives};
  for (const auto &path : *inventory) {
    auto fields = storedFieldSymbols(result, path.fields);
    auto conditions = storedConditionSymbols(result, path.conditions);
    if (fields.size() != path.fields.size() || !conditions)
      return std::nullopt;
    const AccessMode access = path.reference.referenceAccess;
    bool supplied = false;
    std::size_t suppliers = 0;
    // Rust elision: a borrowed receiver supplies the result whole; what it
    // stores is reached through it. Its stored regions supply a path only
    // when the receiver itself cannot (a mutable path from a read-only one).
    const bool wholeReceiver =
        std::any_of(sources.begin(), sources.end(), [&](const Source &source) {
          return source.origin == BorrowOriginKind::Receiver &&
                 source.fields.empty() && source.conditions.empty() &&
                 source.reference.kind != SemanticType::Reference &&
                 (access != AccessMode::Mutable ||
                  source.access == AccessMode::Mutable);
        });
    for (const Source &source : sources) {
      if (access == AccessMode::Mutable && source.access != AccessMode::Mutable)
        continue;
      if (wholeReceiver && source.origin == BorrowOriginKind::Receiver &&
          source.reference.kind == SemanticType::Reference)
        continue;
      // A stored reference supplies only a referent of its own type, except
      // that a result in its class region may also borrow storage inside
      // that referent (Rust: `&'r R` supplies `&'r i32` to a field of R).
      if (source.reference.kind == SemanticType::Reference &&
          !(storedOnly && source.origin == BorrowOriginKind::Receiver) &&
          (source.reference.arguments.size() != 1 ||
           path.reference.arguments.size() != 1 ||
           source.reference.arguments.front() !=
               path.reference.arguments.front()))
        continue;
      supplied = true;
      ++suppliers;
      BorrowedFieldOrigin dependency{.resultFields = fields,
                                     .origin = source.origin,
                                     .parameter = source.parameter,
                                     .globalRoot = source.globalRoot,
                                     .sourceFields = source.fields,
                                     .access = access,
                                     .resultConditions = *conditions,
                                     .sourceConditions = source.conditions};
      if (std::find(summary.dependencies.begin(), summary.dependencies.end(),
                    dependency) == summary.dependencies.end())
        summary.dependencies.push_back(std::move(dependency));
    }
    if (!supplied ||
        (!directReference && access == AccessMode::Mutable && suppliers > 1))
      return std::nullopt;
  }
  // One unconditional result path can use the compact whole-owner origin.
  // With multiple paths, a consumer can reborrow each stored field even
  // when the same whole owner supplies all of them. Retain their identities.
  const auto &first = summary.dependencies.front();
  if (summary.possibleAlternatives.empty() &&
      summary.dependencies.size() == 1 && first.sourceFields.empty() &&
      first.sourceConditions.empty() && first.resultConditions.empty())
    return std::nullopt;
  return summary;
}

auto SemanticVisitor::Impl::conformanceOperationLifetimeFailure(
    const ConformanceDecl &block, const ConceptDecl &conceptDecl,
    const FunctionDecl &declared, const FunctionDecl &written) const
    -> std::optional<std::string> {
  // The head's lifetime arguments substitute the concept's lifetime
  // parameters. A parameter the head does not bind keeps a name no block
  // region can spell.
  const auto conceptLifetimes = conceptDecl.lifetimeParameters();
  const auto &headLifetimes = block.target().lifetimeArguments;
  const auto rename = [&](const std::string &region) -> std::string {
    for (std::size_t index = 0; index < conceptLifetimes.size(); ++index)
      if (conceptLifetimes[index].name.lexeme == region)
        return index < headLifetimes.size()
                   ? writtenRegion(headLifetimes[index])
                         .value_or("<elided " + region + ">")
                   : "<concept " + region + ">";
    return region;
  };
  const auto spell = [](const std::string &region) {
    return region.front() == '<' ? std::string("an elided region")
                                 : "'" + region + "'";
  };

  // Parameter regions. An elided expected region accepts an elided or
  // inferred one; a written region requires the substituted name exactly.
  const auto &conceptTypes = conceptDecl.typeParameters();
  std::optional<std::string> failure;
  const auto compare = [&](const std::optional<std::string> &expected,
                           const std::optional<std::string> &actual) {
    if (failure || !actual)
      return;
    if (!expected) {
      if (*actual == "static")
        failure = "writes region 'static' where the concept's signature "
                  "leaves the region to the caller";
      return;
    }
    if (*expected != *actual)
      failure = "writes region '" + *actual +
                "' where the concept's "
                "signature requires " +
                spell(*expected);
  };
  const auto match = [&](const auto &self, const TypeRef &expected,
                         const TypeRef &actual, bool head) -> void {
    const auto expectedReference =
        writtenReferenceRegion(expected.referenceLifetime);
    compare(expectedReference && !head
                ? std::optional<std::string>(rename(*expectedReference))
                : expectedReference,
            writtenReferenceRegion(actual.referenceLifetime));
    const TypeRef *source = &expected;
    if (!head && expected.name.segments.size() == 1 &&
        expected.arguments.empty() && expected.lifetimeArguments.empty())
      for (std::size_t index = 0; index < conceptTypes.size(); ++index)
        if (conceptTypes[index].lexeme == expected.name.last().lexeme &&
            index < block.target().arguments.size()) {
          source = &block.target().arguments[index];
          head = true;
        }
    for (std::size_t index = 0; index < actual.lifetimeArguments.size();
         ++index) {
      std::optional<std::string> region;
      if (index < source->lifetimeArguments.size())
        region = writtenRegion(source->lifetimeArguments[index]);
      if (region && !head)
        region = rename(*region);
      compare(region, writtenRegion(actual.lifetimeArguments[index]));
    }
    if (source->arguments.size() == actual.arguments.size())
      for (std::size_t index = 0; index < actual.arguments.size(); ++index)
        self(self, source->arguments[index], actual.arguments[index], head);
  };
  const auto &expectedParameters = declared.parameters();
  const auto &actualParameters = written.parameters();
  for (std::size_t index = 0; index < expectedParameters.size() &&
                              index < actualParameters.size() && !failure;
       ++index) {
    match(match, expectedParameters[index].type, actualParameters[index].type,
          false);
    if (failure)
      return "parameter '" + actualParameters[index].name.lexeme + "' " +
             *failure;
  }

  // Requirements: in every alternative the concept operation and the block
  // establish, some alternative of the written clause must hold.
  auto assumed = declaredOutlivesAlternatives(declared.requiresClause());
  for (auto &relations : assumed)
    for (auto &[longer, shorter] : relations) {
      longer = rename(longer);
      shorter = rename(shorter);
    }
  const auto blockRelations =
      declaredOutlivesAlternatives(block.requiresClause());
  std::vector<Relations> combined;
  for (const auto &first : assumed)
    for (const auto &second : blockRelations) {
      auto both = first;
      both.insert(both.end(), second.begin(), second.end());
      combined.push_back(std::move(both));
    }
  const auto required = declaredOutlivesAlternatives(written.requiresClause());
  for (const auto &assumption : combined) {
    const auto satisfied = [&](const Relations &relations) {
      return std::all_of(
          relations.begin(), relations.end(), [&](const auto &relation) {
            return outlivesUnder(assumption, relation.first, relation.second);
          });
    };
    if (std::any_of(required.begin(), required.end(), satisfied))
      continue;
    for (const auto &[longer, shorter] : required.front())
      if (!outlivesUnder(assumption, longer, shorter))
        return "requires '" + longer + "' to outlive '" + shorter +
               "', which the concept's operation does not declare";
  }
  return std::nullopt;
}

auto SemanticVisitor::Impl::validateConformanceAssociatedRegions(
    const ConformanceTypeCheck &check) -> void {
  const ConformanceDecl &block = *check.declaration;
  std::vector<std::string> blockTypes;
  for (const auto &parameter : check.genericParameters)
    blockTypes.push_back(parameter.name.lexeme);
  std::vector<std::string> blockRegions{"static"};
  for (const auto &parameter : block.lifetimeParameters())
    blockRegions.push_back(parameter.name.lexeme);
  // The (type argument, region argument) pairs a nominal application's
  // fields require, where both name block parameters.
  const auto applicationBounds = [&](const auto &self, const TypeRef &type,
                                     Relations &bounds) -> void {
    const SemanticType resolved = typeOf(type, check.namespaceScope);
    if (resolved.kind == SemanticType::Class && resolved.classId != 0 &&
        resolved.classId <= classes.size())
      if (const auto *declaration = classInfo(resolved.classId).declaration)
        for (const auto &[typeIndex, lifetimeIndex] :
             classOutlivesBounds(*declaration)) {
          if (typeIndex >= type.arguments.size() ||
              lifetimeIndex >= type.lifetimeArguments.size())
            continue;
          const TypeRef &argument = type.arguments[typeIndex];
          const auto region =
              writtenRegion(type.lifetimeArguments[lifetimeIndex]);
          if (!region || argument.reference ||
              argument.name.segments.size() != 1 ||
              !argument.arguments.empty() ||
              !contains(blockTypes, argument.name.last().lexeme) ||
              !contains(blockRegions, *region))
            continue;
          bounds.emplace_back(argument.name.last().lexeme, *region);
        }
    for (const auto &argument : type.arguments)
      self(self, argument, bounds);
  };
  // What the head establishes: its patterns' implied bounds, in every
  // alternative of the block's own declared relations.
  Relations implied;
  for (const TypeRef *pattern : check.types)
    applicationBounds(applicationBounds, *pattern, implied);
  auto alternatives = declaredOutlivesAlternatives(block.requiresClause());
  for (auto &relations : alternatives)
    relations.insert(relations.end(), implied.begin(), implied.end());
  for (const auto &associated : check.associatedTypes) {
    Relations required;
    applicationBounds(applicationBounds, associated.declaration->target(),
                      required);
    for (const auto &[longer, shorter] : required) {
      const bool holds =
          std::all_of(alternatives.begin(), alternatives.end(),
                      [&](const Relations &relations) {
                        return outlivesUnder(relations, longer, shorter);
                      });
      if (holds)
        continue;
      report(associated.declaration->name(),
             "Associated type '" + associated.declaration->name().lexeme +
                 "' requires type '" + longer + "' to outlive '" + shorter +
                 "', which the conformance block's head does not establish.",
             "GTI-S2127");
      break;
    }
  }
}

} // namespace lang
