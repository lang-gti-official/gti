#include "written.h"

#include "gti/ast_clone.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace lang::regions {
namespace {

using NameSet = std::set<std::string, std::less<>>;

// The names that a declaration binds for the types inside it.
struct Scope {
  // The class around it. Its aliases hide what else has their names.
  const ClassDecl *owner = nullptr;
  NameSet parameters;
  // Those of a pattern. A name that something else declares is looked up
  // first, because a pattern can name a type, too.
  NameSet patterns;
  NameSet lifetimes;

  void add(const std::vector<GenericParameter> &written) {
    for (const GenericParameter &parameter : written)
      (parameter.lifetimeKeyword ? lifetimes : parameters)
          .insert(parameter.name.lexeme);
  }
  // A definition for exact arguments, such as `Call<R(Args...)>`, binds names
  // in its patterns.
  void addPattern(const TypeRef &pattern) {
    if (pattern.name.segments.size() == 1)
      patterns.insert(pattern.name.last().lexeme);
    for (const TypeRef &argument : pattern.arguments)
      addPattern(argument);
  }
  void add(const ClassDecl &type) {
    add(type.genericParameters());
    for (const TypeRef &pattern : type.genericArgumentPatterns())
      addPattern(pattern);
    if (type.exactSpecialization())
      addPattern(*type.exactSpecialization());
  }
};

bool isBuiltIn(TokenKind kind) {
  switch (kind) {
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
  case TokenKind::FLOAT:
  case TokenKind::DOUBLE:
  case TokenKind::BOOL:
  case TokenKind::CHAR:
  case TokenKind::NULLPTR_TYPE:
  case TokenKind::VOID:
  case TokenKind::AUTO:
    return true;
  default:
    return false;
  }
}

} // namespace

namespace {

// What a name brings into a body that mentions it.
enum class Brings {
  Unknown,
  // An alias in a class can name the class's lifetimes. Behind the class's
  // written arguments these stand for them; alone they are written ones.
  OwnersLifetime,
  Nothing,
};

} // namespace

struct WrittenTypes::Names {
  // The worst of the declarations with each name.
  std::map<std::string, Brings, std::less<>> names;
  // The same for the aliases of each class, by themselves.
  std::unordered_map<const ClassDecl *,
                     std::map<std::string, Brings, std::less<>>>
      own;
  // What declares lifetimes of its own. The parser does not keep those that
  // are written before a `::` in an expression, so nobody can look at them.
  NameSet withLifetimes;
  const TargetInfo &target;
  // Functions of a conformance use its parameters.
  std::unordered_map<const FunctionDecl *, const ConformanceDecl *> blocks;

  explicit Names(const TargetInfo &target) : target(target) {}

  const Brings *find(const std::string &name, bool alone,
                     const Scope &scope) const {
    if (const auto type = own.find(scope.owner); alone && type != own.end())
      if (const auto alias = type->second.find(name);
          alias != type->second.end())
        return &alias->second;
    const auto known = names.find(name);
    return known == names.end() ? nullptr : &known->second;
  }

  // The first part of `type` that is not known to be harmless.
  std::optional<std::string> harm(const TypeRef &type, Scope scope) const {
    if (type.lifetimeBinder)
      for (const auto &parameter : type.lifetimeBinder->parameters)
        scope.lifetimes.insert(parameter.name.lexeme);
    const auto written =
        [&](const std::string &name) -> std::optional<std::string> {
      if (name == "_" || scope.lifetimes.contains(name))
        return std::nullopt;
      return "a lifetime written in the body";
    };
    if (type.genericArgumentSyntax == GenericArgumentSyntax::Lifetime)
      return written(type.name.last().lexeme);
    if (type.referenceLifetime)
      if (auto found = written(type.referenceLifetime->name.lexeme))
        return found;
    for (const auto *arguments : {&type.lifetimeArguments, &type.arguments})
      for (const TypeRef &argument : *arguments)
        if (auto found = harm(argument, scope))
          return found;
    if (type.qualifiedOwner)
      if (auto found = harm(*type.qualifiedOwner, scope))
        return found;
    // A signature has its result's name, and its result among its arguments.
    if (type.genericArgumentSyntax == GenericArgumentSyntax::Value ||
        type.isFunctionSignature() || type.isNativeFunction())
      return std::nullopt;
    return harm(type.name, scope, type.qualifiedOwner != nullptr);
  }

  std::optional<std::string> harm(const NamePath &name, const Scope &scope,
                                  bool ownerWritten) const {
    const auto harmful = [](const Token &segment) {
      return "a name in the body that can bring a lifetime: " + segment.lexeme;
    };
    if (name.segments.empty())
      return "a type without a name in the body";
    // What the path goes through is a namespace, or is declared here.
    for (std::size_t i = 0; i + 1 < name.segments.size(); ++i) {
      const Token &segment = name.segments[i];
      const Brings *known = find(segment.lexeme, i == 0, scope);
      if (known && *known != Brings::Nothing &&
          !(i == 0 && scope.parameters.contains(segment.lexeme)))
        return harmful(segment);
    }
    const Token &last = name.last();
    if (isBuiltIn(last.kind))
      return std::nullopt;
    const bool alone = name.segments.size() == 1;
    if (alone && scope.parameters.contains(last.lexeme))
      return std::nullopt;
    const Brings *known = find(last.lexeme, alone, scope);
    if (!known ? alone && scope.patterns.contains(last.lexeme)
               : *known == Brings::Nothing ||
                     (*known == Brings::OwnersLifetime && ownerWritten))
      return std::nullopt;
    return harmful(last);
  }
};

namespace {

// Something that a body can mention.
struct Entry {
  std::string name;
  // What it brings, as far as is known by now.
  std::function<Brings()> find;
  Brings brings = Brings::Unknown;
  // The class that an alias belongs to.
  const ClassDecl *owner = nullptr;
};

// What a class or a conformance declares, inside `mut` groups and in every
// branch of an `#if`, too. An alias that this would not find is still known by
// itself, but without the parameters around it, so it counts as harmful
// wherever its target uses them.
void forEachMember(const StmtList &members,
                   const std::function<void(const Stmt &)> &visit) {
  for (const StmtPtr &member : members) {
    if (!member)
      continue;
    visit(*member);
    if (const auto *group = stmtAs<MutableFieldGroupDecl>(member.get()))
      forEachMember(group->members(), visit);
    if (const auto *conditional = stmtAs<ConditionalStmt>(member.get()))
      for (const ConditionalBranch &branch : conditional->branches())
        forEachMember(branch.statements, visit);
  }
}

} // namespace

WrittenTypes::WrittenTypes(const std::vector<const Stmt *> &declarations,
                           const HirBody &module, const TargetInfo &target) {
  auto table = std::make_unique<Names>(target);
  std::vector<Entry> entries;
  const auto addValue = [&](const Token &name) {
    entries.push_back({name.lexeme, [] { return Brings::Nothing; }});
  };
  // What a default type argument writes is not in the body that relies on it.
  const auto defaults = [&table](const std::vector<GenericParameter> &written,
                                 const Scope &scope) {
    return std::ranges::all_of(written, [&](const GenericParameter &one) {
      return !one.defaultType || !table->harm(*one.defaultType, scope);
    });
  };
  const auto addLifetimes = [&](const Token &name, const auto &parameters) {
    if (!parameters.empty())
      table->withLifetimes.insert(name.lexeme);
  };
  // `owners` are the lifetimes of the class around it.
  const auto addAlias = [&](const TypeAliasDecl &alias, Scope scope,
                            const std::vector<GenericParameter> &owners = {}) {
    scope.add(alias.sourceGenericParameters());
    Scope inside = scope;
    inside.add(owners);
    addLifetimes(alias.name(), alias.lifetimeParameters());
    entries.push_back(
        {alias.name().lexeme, [&table, &alias, defaults, scope, inside] {
           if (!defaults(alias.genericParameters(), scope) ||
               table->harm(alias.target(), inside))
             return Brings::Unknown;
           return table->harm(alias.target(), scope) ? Brings::OwnersLifetime
                                                     : Brings::Nothing;
         }});
  };
  // Something with parameters that can have defaults, and nothing else that a
  // body gets from it without writing it.
  const auto addGeneric =
      [&](const Token &name,
          std::vector<const std::vector<GenericParameter> *> parameters,
          Scope scope) {
        for (const auto *written : parameters)
          scope.add(*written);
        entries.push_back({name.lexeme, [parameters, defaults, scope] {
                             return std::ranges::all_of(
                                        parameters,
                                        [&](const auto *written) {
                                          return defaults(*written, scope);
                                        })
                                        ? Brings::Nothing
                                        : Brings::Unknown;
                           }});
      };
  for (const Stmt *declaration : declarations) {
    if (const auto *alias = stmtAs<TypeAliasDecl>(declaration)) {
      addAlias(*alias, {});
    } else if (const auto *type = stmtAs<ClassDecl>(declaration)) {
      Scope scope;
      scope.add(*type);
      std::vector<const std::vector<GenericParameter> *> parameters{
          &type->genericParameters()};
      forEachMember(type->members(), [&](const Stmt &member) {
        if (const auto *alias = stmtAs<TypeAliasDecl>(&member)) {
          addAlias(*alias, scope, type->lifetimeParameters());
          entries.back().owner = type;
        }
        if (const auto *made = stmtAs<ConstructorDecl>(&member))
          parameters.push_back(&made->genericParameters());
        if (const auto *field = stmtAs<VariableDecl>(&member))
          if (field->isStatic())
            addValue(field->name());
      });
      addLifetimes(type->name(), type->lifetimeParameters());
      addGeneric(type->name(), std::move(parameters), scope);
    } else if (const auto *type = stmtAs<EnumDecl>(declaration)) {
      addLifetimes(type->name(), type->lifetimeParameters());
      addGeneric(type->name(), {&type->genericParameters()}, {});
      for (const EnumeratorDecl &one : type->enumerators())
        addValue(one.name);
    } else if (const auto *function = stmtAs<FunctionDecl>(declaration)) {
      addGeneric(function->name(), {&function->genericParameters()}, {});
    } else if (const auto *concepts = stmtAs<ConceptDecl>(declaration)) {
      addLifetimes(concepts->name(), concepts->lifetimeParameters());
      addGeneric(concepts->name(), {&concepts->genericParameters()}, {});
      // What a conformance supplies for it decides, too.
      if (concepts->protocolBody())
        for (const auto &one : concepts->protocolBody()->associatedTypes)
          addValue(one.name);
    } else if (const auto *block = stmtAs<ConformanceDecl>(declaration)) {
      Scope scope;
      // Its lifetimes come from the arguments, which the body writes itself.
      scope.add(block->sourceGenericParameters());
      for (const TypeRef &pattern : block->target().arguments)
        scope.addPattern(pattern);
      forEachMember(block->members(), [&](const Stmt &member) {
        if (const auto *alias = stmtAs<TypeAliasDecl>(&member))
          addAlias(*alias, scope);
        if (const auto *function = stmtAs<FunctionDecl>(&member)) {
          table->blocks.emplace(function, block);
          addGeneric(function->name(), {&function->genericParameters()}, scope);
        }
      });
    }
  }
  for (const HirBinding &binding : module.bindings)
    if (binding.variable)
      addValue(binding.variable->name());

  // What depends on itself stays unknown, except that a name says nothing
  // about itself: `using size = internal::size` is about the others.
  std::map<std::string, std::vector<std::size_t>, std::less<>> sharing;
  for (std::size_t i = 0; i < entries.size(); ++i)
    sharing[entries[i].name].push_back(i);
  const auto worst = [&](const std::string &name, std::size_t except) {
    Brings result = Brings::Nothing;
    for (const std::size_t one : sharing.find(name)->second)
      if (one != except)
        result = std::min(result, entries[one].brings);
    return result;
  };
  for (const auto &[name, unused] : sharing)
    table->names.emplace(name, Brings::Unknown);
  for (bool grew = true; grew;) {
    grew = false;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      Entry &entry = entries[i];
      if (entry.brings == Brings::Nothing)
        continue;
      Brings &known = table->names.find(entry.name)->second;
      known = worst(entry.name, i);
      const Brings found = entry.find();
      grew = grew || found > entry.brings;
      entry.brings = std::max(entry.brings, found);
      known = worst(entry.name, entries.size());
    }
  }
  for (const Entry &entry : entries)
    if (entry.owner) {
      Brings &brings = table->own[entry.owner]
                           .emplace(entry.name, Brings::Nothing)
                           .first->second;
      brings = std::min(brings, entry.brings);
    }
  names = std::move(table);
}

WrittenTypes::~WrittenTypes() = default;

class WrittenTypes::Search {
public:
  Search(const Names &names, const ClassDecl *owner, const HirBody &body)
      : names(names) {
    if (owner)
      scope.add(*owner);
    scope.owner = owner;
    options.target = &names.target;
    for (const HirBinding &binding : body.bindings) {
      if (binding.variable)
        values.insert(binding.variable->name().lexeme);
      if (binding.parameter)
        values.insert(binding.parameter->name.lexeme);
      if (binding.payloadPattern)
        values.insert(binding.payloadPattern->lexeme);
    }
    options.type = [this](const TypeRef &type) {
      note(this->names.harm(type, scope));
    };
    options.token = [this](const Token &token) {
      const Brings *known = this->names.find(token.lexeme, true, scope);
      if (known && *known == Brings::Unknown &&
          !scope.parameters.contains(token.lexeme))
        note("a name in the body that can bring a lifetime: " + token.lexeme);
      return token;
    };
    options.expression = [this](const Expr &expression) -> ExprPtr {
      seen.insert(&expression);
      if (const auto *name = exprAs<QualifiedName>(&expression)) {
        note(this->names.harm(name->name(), scope,
                              name->ownerType().has_value()));
        const std::vector<Token> &path = name->name().segments;
        for (std::size_t i = 0; i + 1 < path.size(); ++i)
          if (this->names.withLifetimes.contains(path[i].lexeme))
            note("a member of " + path[i].lexeme +
                 ", whose lifetimes are not kept");
      }
      if (const auto *call = exprAs<Call>(&expression))
        // As a token, a name is caught only when it is known to be harmful by
        // itself. An alias that names a lifetime of its own class and a callee
        // that nothing declares are caught only here.
        if (const auto *name = exprAs<Variable>(call->callee().get());
            name && !values.contains(name->name().lexeme))
          note(this->names.harm(NamePath({name->name()}), scope, false));
      return nullptr;
    };
  }
  Search(const Search &) = delete;
  Search &operator=(const Search &) = delete;

  void add(const std::vector<GenericParameter> &parameters) {
    scope.add(withoutLifetimeParameters(parameters));
  }
  void add(const FunctionDecl &function) {
    add(function.genericParameters());
    const auto block = names.blocks.find(&function);
    if (block == names.blocks.end())
      return;
    add(block->second->genericParameters());
    for (const TypeRef &pattern : block->second->target().arguments)
      scope.addPattern(pattern);
  }

  // Copying visits every type and every name that the source has.
  void visit(const Stmt &statement) {
    const AstCloneResult copy = cloneStmt(statement, 0, options);
    if (!copy.statement)
      note("a body whose written lifetimes are not known");
    for (const auto &[original, unused] : copy.statements)
      seenStatements.insert(original);
  }
  void visit(const ExprPtr &expression) {
    if (expression)
      visit(*expression);
  }
  void visit(const Expr &expression) {
    if (!cloneExpr(expression, 0, options))
      note("a body whose written lifetimes are not known");
  }
  // What the body runs and its source does not show.
  void visitRest(const HirBody &body, bool statements) {
    if (statements)
      for (const HirStatement &statement : body.statements)
        if (statement.source && !seenStatements.contains(statement.source))
          visit(*statement.source);
    for (const HirValue &value : body.values)
      if (value.source && !seen.contains(value.source))
        visit(*value.source);
  }

  std::optional<std::string> result() const { return found; }

private:
  void note(std::optional<std::string> reason) {
    if (reason && !found)
      found = std::move(reason);
  }

  const Names &names;
  Scope scope;
  NameSet values;
  AstCloneOptions options;
  std::unordered_set<const Expr *> seen;
  std::unordered_set<const Stmt *> seenStatements;
  std::optional<std::string> found;
};

std::optional<std::string> WrittenTypes::reason(const FunctionDecl *source,
                                                const ClassDecl *owner,
                                                const HirBody &body) const {
  Search search(*names, owner, body);
  if (source) {
    search.add(*source);
    if (source->body())
      search.visit(*source->body());
  }
  search.visitRest(body, true);
  return search.result();
}

std::optional<std::string> WrittenTypes::reason(const ConstructorDecl *source,
                                                const ClassDecl *owner,
                                                const HirBody &body) const {
  Search search(*names, owner, body);
  if (source) {
    search.add(source->genericParameters());
    for (const ConstructorInitializer &initializer : source->initializers())
      for (const ExprPtr &argument : initializer.arguments)
        search.visit(argument);
    if (source->body())
      search.visit(*source->body());
  }
  search.visitRest(body, true);
  return search.result();
}

std::optional<std::string> WrittenTypes::reason(const DestructorDecl *source,
                                                const ClassDecl *owner,
                                                const HirBody &body) const {
  Search search(*names, owner, body);
  if (source && source->body())
    search.visit(*source->body());
  search.visitRest(body, true);
  return search.result();
}

std::optional<std::string>
WrittenTypes::initializerReason(const ClassDecl *owner,
                                const HirBody &body) const {
  Search search(*names, owner, body);
  search.visitRest(body, false);
  return search.result();
}

} // namespace lang::regions
