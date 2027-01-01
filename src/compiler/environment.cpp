#include "environment_projection.h"

#include "diagnostic_registry.h"

#include "semantic_spelling.h"

#include <algorithm>
#include <iterator>
#include <unordered_map>

namespace lang {
namespace {

std::vector<std::string> rolesOf(const EnvironmentAttribute &attribute) {
  std::vector<std::string> roles;
  for (const Token &token : attribute.roles)
    roles.push_back(std::get<std::string>(token.literal));
  std::ranges::sort(roles);
  return roles;
}

Diagnostic restrictionError(const Token &at, std::string message) {
  return makeDiagnostic(DiagnosticId::InvalidEnvironmentRestriction, at,
                        {std::move(message)});
}

std::string scopeName(std::string_view scope, std::string_view name) {
  return scope.empty() ? std::string(name)
                       : std::string(scope) + "::" + std::string(name);
}

std::string genericShape(std::span<const GenericParameter> parameters) {
  std::string result;
  for (const auto &parameter : parameters) {
    result += parameter.valueType ? parameter.valueType->lexeme : "type";
    if (parameter.pack)
      result += "...";
    result += ',';
  }
  return result;
}

struct Restriction {
  std::vector<std::string> roles;
  const Token *origin = nullptr;
  bool valid = true;

  bool allows(const EnvironmentSelection &selection) const {
    return valid && (!origin || (std::ranges::find(roles, selection.selected) !=
                                 roles.end()));
  }
};

} // namespace

std::string environmentRoleList(std::span<const std::string> names) {
  std::string result;
  for (const auto &name : names) {
    if (!result.empty())
      result += ", ";
    result += "'" + name + "'";
  }
  return result;
}

class EnvironmentProjector {
public:
  EnvironmentProjector(const EnvironmentSelection &selection,
                       const TargetInfo &target, bool ownedByRoot)
      : selection(selection), target(target), ownedByRoot(ownedByRoot) {}

  EnvironmentProjection run(StmtList &statements,
                            const EnvironmentAttribute *module) {
    auto restriction = module ? narrow({}, *module) : Restriction{};
    collectAliases(statements, "", restriction);
    visit(statements, restriction, "", false);
    return std::move(projection);
  }

private:
  struct Alias {
    std::shared_ptr<const TypeAliasDecl> declaration;
    std::string scope;
    std::vector<std::string> roles;
  };
  using TypeBindings = std::unordered_map<std::string, TypeRef>;

  void collectAliases(const StmtList &statements, std::string_view scope,
                      const Restriction &base) {
    for (const auto &statement : statements) {
      Restriction restriction = base;
      if (const auto *attribute = statement->environmentAttribute()) {
        auto roles = rolesOf(*attribute);
        if (base.origin) {
          restriction.roles.clear();
          std::ranges::set_intersection(roles, base.roles,
                                        std::back_inserter(restriction.roles));
        } else {
          restriction.roles = std::move(roles);
        }
        restriction.origin = &attribute->name;
        restriction.valid = base.valid && !restriction.roles.empty();
      }
      if (!restriction.valid)
        continue;

      if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
        collectAliases(space->declarations(),
                       scopeName(scope, space->name().lexeme), restriction);
      } else if (const auto *type = stmtAs<ClassDecl>(statement.get())) {
        collectAliases(type->members(), scopeName(scope, type->name().lexeme),
                       restriction);
      } else if (const auto *conditional =
                     stmtAs<ConditionalStmt>(statement.get())) {
        if (const auto *branch = conditional->activeBranch(target))
          collectAliases(*branch, scope, restriction);
      } else if (stmtAs<TypeAliasDecl>(statement.get())) {
        auto alias = std::static_pointer_cast<const TypeAliasDecl>(statement);
        aliases[scopeName(scope, alias->name().lexeme)].push_back(
            {std::move(alias), std::string(scope), restriction.roles});
      }
    }
  }

  const Alias *findAliasInRole(std::string_view scope, const TypeRef &type,
                               std::string_view name,
                               std::string_view role) const {
    for (;;) {
      const auto it = aliases.find(scopeName(scope, name));
      if (it != aliases.end()) {
        for (const auto &alias : it->second)
          if ((alias.roles.empty() ||
               std::ranges::find(alias.roles, role) != alias.roles.end()) &&
              alias.declaration->genericParameters().size() ==
                  type.arguments.size())
            return &alias;
      }
      if (scope.empty())
        return nullptr;
      const auto separator = scope.rfind("::");
      scope =
          scope.substr(0, separator == std::string_view::npos ? 0 : separator);
    }
  }

  const Alias *findAlias(std::string_view scope, const TypeRef &type,
                         std::span<const std::string> roles) const {
    if (roles.empty())
      roles = selection.vocabulary;
    if (roles.empty())
      return nullptr;
    const auto name = semantic_spelling::pathSpelling(type.name);
    const auto *selected = findAliasInRole(scope, type, name, roles.front());
    if (!selected)
      return nullptr;
    for (const auto &role : roles.subspan(1))
      if (findAliasInRole(scope, type, name, role) != selected)
        return nullptr;
    return selected;
  }

  static TypeRef applyTypeLayers(TypeRef base, const TypeRef &use) {
    base.pointers.insert(base.pointers.end(), use.pointers.begin(),
                         use.pointers.end());
    base.arrayExtents.insert(base.arrayExtents.end(), use.arrayExtents.begin(),
                             use.arrayExtents.end());
    if (use.reference)
      base.reference = use.reference;
    if (use.referenceMutability)
      base.referenceMutability = use.referenceMutability;
    return base;
  }

  TypeRef canonicalType(TypeRef type, std::string_view scope,
                        const TypeBindings &bindings,
                        std::span<const std::string> roles, std::size_t &budget,
                        unsigned depth = 0) {
    // Ordinary semantics validates alias errors. A cycle here may occur in
    // an inactive declaration, so this metadata pass must still terminate.
    if (depth == 32 || budget == 0)
      return type;
    --budget;
    if (!type.qualifiedOwner && type.name.segments.size() == 1) {
      const auto bound = bindings.find(type.name.last().lexeme);
      if (bound != bindings.end())
        return applyTypeLayers(bound->second, type);
    }
    for (auto &argument : type.arguments)
      argument = canonicalType(std::move(argument), scope, bindings, roles,
                               budget, depth + 1);
    if (type.qualifiedOwner)
      type.qualifiedOwner = std::make_shared<const TypeRef>(canonicalType(
          *type.qualifiedOwner, scope, bindings, roles, budget, depth + 1));
    if (!type.genericValueExpression && !type.isFunctionSignature() &&
        !type.isNativeFunction() && !type.qualifiedOwner) {
      if (const auto *alias = findAlias(scope, type, roles)) {
        TypeBindings arguments;
        for (std::size_t i = 0; i < type.arguments.size(); ++i)
          arguments.emplace(
              alias->declaration->genericParameters()[i].name.lexeme,
              type.arguments[i]);
        return applyTypeLayers(canonicalType(alias->declaration->target(),
                                             alias->scope, arguments, roles,
                                             budget, depth + 1),
                               type);
      }
    }
    return type;
  }

  // Lookup still resolves real overloads. This comparison catches conflicting
  // role restrictions before an inactive declaration enters that lookup.
  std::string writtenFunctionSignature(const FunctionDecl &function,
                                       std::string_view scope,
                                       std::span<const std::string> roles) {
    TypeBindings bindings;
    std::size_t index = 0;
    for (const auto &parameter : function.genericParameters()) {
      auto slot = parameter.name;
      slot.lexeme = "$" + std::to_string(index++);
      bindings.emplace(parameter.name.lexeme, TypeRef(std::move(slot)));
    }
    const auto signatureType = [&](const TypeRef &type) {
      std::size_t budget = 4096;
      return semantic_spelling::typeRefSpelling(
          canonicalType(type, scope, bindings, roles, budget));
    };
    std::string result = "(" + genericShape(function.genericParameters()) + ";";
    for (const auto &parameter : function.parameters()) {
      if (parameter.mutability == Mutability::Mutable)
        result += "mut ";
      result += signatureType(parameter.type);
      if (parameter.pack)
        result += "...";
      result += ',';
    }
    result += ')' + std::to_string(
                        static_cast<unsigned>(function.receiverMutability()));
    return result;
  }

  Restriction narrow(const Restriction &base,
                     const EnvironmentAttribute &attribute) {
    auto roles = rolesOf(attribute);
    Restriction result{roles, &attribute.name, base.valid};
    if (!ownedByRoot) {
      projection.diagnostics.push_back(restrictionError(
          attribute.name, "Environment annotations require source owned by "
                          "the root project."));
      result.valid = false;
    } else if (selection.selected.empty()) {
      auto diagnostic = restrictionError(
          attribute.name, "'[[environment]]' requires a selected environment.");
      diagnostic.hints.emplace_back(
          "Choose a project target that declares an environment.");
      projection.diagnostics.push_back(std::move(diagnostic));
      result.valid = false;
    }
    if (std::ranges::adjacent_find(roles) != roles.end()) {
      projection.diagnostics.push_back(restrictionError(
          attribute.name,
          "Environment names cannot repeat in one annotation."));
      result.valid = false;
    }
    for (const auto &role : attribute.roles) {
      const auto &name = std::get<std::string>(role.literal);
      if (name.empty()) {
        projection.diagnostics.push_back(
            restrictionError(role, "An environment name cannot be empty."));
        result.valid = false;
      } else if (!selection.selected.empty() && ownedByRoot &&
                 std::ranges::find(selection.vocabulary, name) ==
                     selection.vocabulary.end()) {
        projection.diagnostics.push_back(
            restrictionError(role, "Unknown environment '" + name + "'."));
        result.valid = false;
      }
    }
    if (base.origin && base.valid && result.valid) {
      result.roles.clear();
      std::ranges::set_intersection(roles, base.roles,
                                    std::back_inserter(result.roles));
      if (result.roles.empty()) {
        auto diagnostic = restrictionError(
            attribute.name, "This declaration has no environment in common "
                            "with its enclosing scope.");
        diagnostic.related.push_back(
            {tokenSpan(*base.origin), "The enclosing restriction is here."});
        projection.diagnostics.push_back(std::move(diagnostic));
        result.valid = false;
      }
    }
    return result;
  }

  void
  record(std::string name, std::string signature, const Token &declaration,
         const Restriction &restriction, bool exported,
         std::shared_ptr<const EnvironmentFunctionSignature> function = {}) {
    if (declaration.generated || !ownedByRoot || !restriction.valid ||
        (!restriction.origin && selection.selected.empty()))
      return;
    projection.declarations.push_back(
        {std::move(name), std::move(signature), tokenSpan(declaration),
         restriction.origin ? tokenSpan(*restriction.origin) : SourceSpan{},
         restriction.roles, restriction.allows(selection), exported,
         std::move(function)});
  }

  void visit(StmtList &statements, const Restriction &base,
             std::string_view scope, bool exported, bool member = false) {
    auto last = std::remove_if(
        statements.begin(), statements.end(), [&](const StmtPtr &statement) {
          const auto *attribute = statement->environmentAttribute();
          const auto restriction = attribute ? narrow(base, *attribute) : base;
          const bool available = restriction.allows(selection);
          const bool isExported =
              exported || statement->exportKeyword().has_value();
          collect(*statement, restriction, scope, isExported, member);
          if (!available && statement->extent())
            projection.inactiveSpans.push_back(*statement->extent());
          return !available;
        });
    statements.erase(last, statements.end());
  }

  void collect(Stmt &statement, const Restriction &restriction,
               std::string_view scope, bool exported, bool member) {
    if (auto *space = dynamic_cast<NamespaceDecl *>(&statement)) {
      auto name = scopeName(scope, space->name().lexeme);
      record(name, "", space->name(), restriction, exported);
      visit(space->declarations_, restriction, name, exported);
    } else if (auto *conditional =
                   dynamic_cast<ConditionalStmt *>(&statement)) {
      // Only written source in the selected ordinary conditional branch is
      // part of the role projection.
      const StmtList *active = conditional->activeBranch(target);
      for (auto &branch : conditional->branches_)
        if (&branch.statements == active)
          visit(branch.statements, restriction, scope, exported, member);
    } else if (auto *linkage = dynamic_cast<ExternCDecl *>(&statement)) {
      visit(linkage->declarations_, restriction, scope, exported);
    } else if (auto *type = dynamic_cast<ClassDecl *>(&statement)) {
      auto name = scopeName(scope, type->name().lexeme);
      std::string signature =
          "class<" + genericShape(type->genericParameters());
      if (type->exactSpecialization())
        signature +=
            semantic_spelling::typeRefSpelling(*type->exactSpecialization());
      for (const auto &pattern : type->genericArgumentPatterns())
        signature += semantic_spelling::typeRefSpelling(pattern) + ',';
      record(name, signature + '>', type->name(), restriction, exported);
      visit(type->members_, restriction, name, exported, true);
    } else if (auto *function = stmtAs<FunctionDecl>(&statement)) {
      const auto owner =
          function->definitionOwner()
              ? scopeName(scope, semantic_spelling::typeRefSpelling(
                                     *function->definitionOwner()))
              : std::string(scope);
      auto signature = std::make_shared<EnvironmentFunctionSignature>();
      signature->generics = function->genericParameters();
      signature->receiver = function->receiverMutability();
      signature->sourceLocal =
          !member && !function->definitionOwner() && function->isStatic();
      for (const auto &parameter : function->parameters())
        signature->parameters.push_back({parameter.type, parameter.mutability});
      signature->parameterPack = !function->parameters().empty() &&
                                 function->parameters().back().pack.has_value();
      if (function->operatorName() &&
          function->operatorName()->kind == OverloadedOperator::Conversion)
        signature->conversionTarget = function->returnType();
      for (std::string_view remaining = owner; !remaining.empty();) {
        const auto separator = remaining.find("::");
        signature->scope.emplace_back(remaining.substr(0, separator));
        if (separator == std::string_view::npos)
          break;
        remaining.remove_prefix(separator + 2);
      }
      std::string written =
          writtenFunctionSignature(*function, owner, restriction.roles);
      if (signature->conversionTarget)
        written +=
            semantic_spelling::typeRefSpelling(*signature->conversionTarget);
      record(scopeName(owner, function->name().lexeme), std::move(written),
             function->name(), restriction, exported, std::move(signature));
    } else if (auto *enumeration = stmtAs<EnumDecl>(&statement)) {
      record(scopeName(scope, enumeration->name().lexeme), "enum",
             enumeration->name(), restriction, exported);
    } else if (auto *alias = stmtAs<TypeAliasDecl>(&statement)) {
      record(scopeName(scope, alias->name().lexeme), "alias", alias->name(),
             restriction, exported);
    }
  }

  const EnvironmentSelection &selection;
  const TargetInfo &target;
  bool ownedByRoot;
  EnvironmentProjection projection;
  std::unordered_map<std::string, std::vector<Alias>> aliases;
};

EnvironmentProjection projectEnvironment(StmtList &statements,
                                         EnvironmentModuleRestriction module,
                                         const EnvironmentSelection &selection,
                                         const TargetInfo &target) {
  return EnvironmentProjector(selection, target, module.ownedByRoot)
      .run(statements, module.attribute);
}

std::unordered_map<SourceUnitId, EnvironmentModuleRestriction>
environmentModuleRestrictions(const SourceGraph &graph,
                              const EnvironmentSelection &selection,
                              std::vector<Diagnostic> &diagnostics) {
  std::unordered_map<SourceUnitId, EnvironmentModuleRestriction> result;
  const auto *entry = graph.findUnit(graph.entryUnit());
  for (const auto &unit : graph.sourceUnits()) {
    if (unit.moduleEnvironment) {
      result.emplace(unit.id, EnvironmentModuleRestriction{
                                  &*unit.moduleEnvironment,
                                  entry && unit.packageIdentity ==
                                               entry->packageIdentity});
    }
  }
  for (const auto &pair : graph.moduleImplementations()) {
    const auto interface = result.find(pair.interfaceUnit);
    const auto implementation = result.find(pair.implementationUnit);
    if (interface == result.end() && implementation == result.end())
      continue;
    if (implementation == result.end()) {
      result.emplace(pair.implementationUnit, interface->second);
      continue;
    }
    if (interface == result.end() ||
        rolesOf(*interface->second.attribute) !=
            rolesOf(*implementation->second.attribute)) {
      auto diagnostic = restrictionError(
          implementation->second.attribute->name,
          "A module implementation must match the interface's environments.");
      const auto *unit = graph.findUnit(pair.interfaceUnit);
      if (unit && unit->moduleDeclarationSpan)
        diagnostic.related.push_back(
            {*unit->moduleDeclarationSpan, "The module interface is here."});
      diagnostics.push_back(std::move(diagnostic));
    }
  }
  if (selection.selected.empty())
    return result;
  for (const auto &edge : graph.dependencyEdges()) {
    const auto found = result.find(edge.target);
    if (found == result.end() || !edge.directive ||
        edge.kind == SourceDependencyKind::Prelude)
      continue;
    const auto *requester = graph.findUnit(edge.source);
    const auto *imported = graph.findUnit(edge.target);
    if (!imported || (requester && requester->moduleId != 0 &&
                      requester->moduleId == imported->moduleId))
      continue;
    const auto &attribute = *found->second.attribute;
    auto roles = rolesOf(attribute);
    if (!found->second.ownedByRoot ||
        (std::ranges::find(roles, selection.selected) != roles.end()))
      continue;
    auto diagnostic = makeDiagnostic(
        DiagnosticId::UnavailableEnvironmentDeclaration, *edge.directive,
        {"Module '" + edge.includeSpelling +
         "' is unavailable in environment '" + selection.selected + "'."});
    diagnostic.related.push_back(
        {tokenSpan(attribute.name),
         "Requires " + environmentRoleList(roles) + "."});
    diagnostics.push_back(std::move(diagnostic));
  }
  return result;
}

void checkEnvironmentRedeclarations(const SourceGraph &graph,
                                    std::vector<Diagnostic> &diagnostics) {
  std::unordered_map<std::string, const EnvironmentDeclaration *> first;
  for (const auto &unit : graph.sourceUnits()) {
    const std::string owner = unit.moduleId == 0
                                  ? "unit:" + std::to_string(unit.id)
                                  : "module:" + std::to_string(unit.moduleId);
    for (const auto &declaration : unit.environmentDeclarations) {
      if (declaration.signature.empty())
        continue;
      const auto &declOwner =
          declaration.function && declaration.function->sourceLocal
              ? "unit:" + std::to_string(unit.id)
              : owner;
      const auto [found, inserted] = first.try_emplace(
          declOwner + "/" + declaration.name + declaration.signature,
          &declaration);
      if (inserted || found->second->roles == declaration.roles)
        continue;
      auto diagnostic = makeDiagnostic(
          DiagnosticId::EnvironmentRedeclarationMismatch,
          declaration.restriction.source.empty() ? declaration.declaration
                                                 : declaration.restriction,
          {"Declarations of '" + declaration.name +
           "' must have the same effective environments."});
      diagnostic.related.push_back(
          {found->second->declaration, "The other declaration is here."});
      diagnostics.push_back(std::move(diagnostic));
    }
  }
}

} // namespace lang
