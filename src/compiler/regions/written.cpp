#include "written.h"

#include "gti/ast_clone.h"

#include <algorithm>
#include <functional>
#include <map>
#include <numeric>
#include <set>
#include <span>
#include <stdexcept>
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

  bool operator==(const Scope &) const = default;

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
  // Lowering puts a call of the array's `as_span` in the place of this one, so
  // no body that is searched has it.
  case TokenKind::EMBED_BYTES:
    return false;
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
  // What declares lifetimes of its own and has members, each of which can need
  // something of them. A case of an enum needs only what the enum's type says,
  // and lifetimes written before its `::` are judged like any others.
  NameSet withLifetimes;
  // The functions that bring something by a default type argument.
  NameSet functions;
  const TargetInfo &target;
  // Functions of a conformance use its parameters.
  std::unordered_map<const FunctionDecl *, const ConformanceDecl *> blocks;
  // A call runs a default argument, but the names in it are those around the
  // declaration that has it.
  std::unordered_map<const Expr *, Scope> defaultArguments;
  void addDefaults(const auto &declaration, Scope scope) {
    // A lifetime written there is not judged.
    scope.add(withoutLifetimeParameters(declaration.genericParameters()));
    for (const auto &parameter : declaration.parameters())
      if (parameter.defaultArgument && parameter.defaultArgument->expression)
        defaultArguments.try_emplace(
            parameter.defaultArgument->expression.get(), scope);
  }
  // `{.x = 1}` runs the initializers of the fields that it leaves out, in a
  // body that knows no name of the class. The scope of a class never has its
  // lifetimes, so one that is written there is not judged.
  std::unordered_map<const Expr *, Scope> fieldDefaults;
  void addDefault(const VariableDecl &field, const Scope &scope) {
    if (!field.isStatic() && field.initializer())
      fieldDefaults.try_emplace(field.initializer().get(), scope);
  }
  // The names around a default that something of another declaration runs.
  const Scope *aroundDefault(const Expr *value, const Scope &running) const {
    if (const auto written = defaultArguments.find(value);
        written != defaultArguments.end())
      return &written->second;
    const auto field = fieldDefaults.find(value);
    return field == fieldDefaults.end() || field->second.owner == running.owner
               ? nullptr
               : &field->second;
  }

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
    // What the parser writes for an element of a `constexpr for`. It makes a
    // new value of the element's type, and the sequence's type is judged where
    // it is written.
    if (!known && alone && last.generated &&
        last.lexeme == "__constexpr_for_element")
      return std::nullopt;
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
  bool function = false;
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

WrittenTypes::Inputs::Inputs(std::vector<const Stmt *> declarations,
                             const HirProgram &program,
                             const TargetInfo &target)
    : declarations(std::move(declarations)), target(target) {
  for (const HirBinding &binding : program.module().bindings)
    if (binding.variable)
      variables.push_back(binding.variable->name().lexeme);
  for (const HirThreadLocalStorage &storage : program.threadLocalStorage())
    if (storage.source)
      variables.push_back(storage.source->name().lexeme);
}

bool WrittenTypes::Inputs::operator==(const Inputs &other) const {
  return declarations == other.declarations && variables == other.variables &&
         target == other.target;
}

std::shared_ptr<const WrittenTypes>
WrittenTypes::find(Inputs inputs, std::shared_ptr<const WrittenTypes> *kept) {
  if (kept && *kept && (*kept)->inputs == inputs) {
    if (compareKept >= 0) {
      if (!(*kept)->same(WrittenTypes(std::move(inputs))))
        throw std::logic_error("a kept table of written types is out of date");
      ++compareKept;
    }
    return *kept;
  }
  auto made = std::make_shared<const WrittenTypes>(std::move(inputs));
  if (kept)
    *kept = made;
  return made;
}

// It reads nothing but `inputs`, or `find` would mix up two programs.
WrittenTypes::WrittenTypes(Inputs given) : inputs(std::move(given)) {
  const std::vector<const Stmt *> &declarations = inputs.declarations;
  auto table = std::make_unique<Names>(inputs.target);
  std::vector<Entry> entries;
  const auto addValue = [&](const std::string &name) {
    entries.push_back({name, [] { return Brings::Nothing; }});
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
      scope.owner = type;
      std::vector<const std::vector<GenericParameter> *> parameters{
          &type->genericParameters()};
      forEachMember(type->members(), [&](const Stmt &member) {
        if (const auto *alias = stmtAs<TypeAliasDecl>(&member)) {
          addAlias(*alias, scope, type->lifetimeParameters());
          entries.back().owner = type;
        }
        if (const auto *made = stmtAs<ConstructorDecl>(&member)) {
          parameters.push_back(&made->genericParameters());
          table->addDefaults(*made, scope);
        }
        if (const auto *method = stmtAs<FunctionDecl>(&member))
          table->addDefaults(*method, scope);
        if (const auto *field = stmtAs<VariableDecl>(&member)) {
          table->addDefault(*field, scope);
          if (field->isStatic())
            addValue(field->name().lexeme);
        }
      });
      addLifetimes(type->name(), type->lifetimeParameters());
      addGeneric(type->name(), std::move(parameters), scope);
    } else if (const auto *type = stmtAs<EnumDecl>(declaration)) {
      addGeneric(type->name(), {&type->genericParameters()}, {});
      for (const EnumeratorDecl &one : type->enumerators())
        addValue(one.name.lexeme);
    } else if (const auto *function = stmtAs<FunctionDecl>(declaration)) {
      addGeneric(function->name(), {&function->genericParameters()}, {});
      entries.back().function = true;
    } else if (const auto *concepts = stmtAs<ConceptDecl>(declaration)) {
      addLifetimes(concepts->name(), concepts->lifetimeParameters());
      addGeneric(concepts->name(), {&concepts->genericParameters()}, {});
      // What a conformance supplies for it decides, too.
      if (concepts->protocolBody())
        for (const auto &one : concepts->protocolBody()->associatedTypes)
          addValue(one.name.lexeme);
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
          entries.back().function = true;
        }
      });
    }
  }
  for (const std::string &name : inputs.variables)
    addValue(name);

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
    if (entry.function && entry.brings != Brings::Nothing)
      table->functions.insert(entry.name);
  for (const Entry &entry : entries)
    if (entry.owner) {
      Brings &brings = table->own[entry.owner]
                           .emplace(entry.name, Brings::Nothing)
                           .first->second;
      brings = std::min(brings, entry.brings);
    }
  // Methods have the scope of their class by now.
  for (const Stmt *declaration : declarations)
    if (const auto *function = stmtAs<FunctionDecl>(declaration))
      table->addDefaults(*function, {});
  names = std::move(table);
}

WrittenTypes::~WrittenTypes() = default;

bool WrittenTypes::same(const WrittenTypes &other) const {
  return names->names == other.names->names && names->own == other.names->own &&
         names->withLifetimes == other.names->withLifetimes &&
         names->functions == other.names->functions &&
         names->target == other.names->target &&
         names->blocks == other.names->blocks &&
         names->defaultArguments == other.names->defaultArguments &&
         names->fieldDefaults == other.names->fieldDefaults;
}

class WrittenTypes::Search {
public:
  Search(const Names &names, const ClassDecl *owner, const HirBody &body,
         const Judged &judged)
      : names(names), judged(judged) {
    if (owner)
      scope.add(*owner);
    scope.owner = owner;
    options.target = &names.target;
    const auto bind = [&](const Token &name) {
      values.insert(name.lexeme);
      variables.insert(&name);
    };
    // Whatever the name of a number's type is here, it has no lifetime. An
    // initializer outside of a function has no scheme that says so for a
    // macro's type parameter.
    const auto number = [&](const TypeRef &type) {
      if (type.arguments.empty() && type.lifetimeArguments.empty() &&
          !type.qualifiedOwner) {
        numbers.insert(&type);
        for (const Token &segment : type.name.segments)
          variables.insert(&segment);
      }
    };
    for (const HirBinding &binding : body.bindings) {
      if (binding.variable) {
        bind(binding.variable->name());
        // A type's argument can be a constant of the body.
        if (binding.variable->isConstexpr())
          scope.patterns.insert(binding.variable->name().lexeme);
        if (isPassiveScalarValueType(binding.info.type))
          number(binding.variable->type());
      }
      if (binding.parameter)
        bind(binding.parameter->name);
      if (binding.payloadPattern)
        bind(*binding.payloadPattern);
    }
    // A name that lowering found to be a variable is no type of that name.
    std::unordered_set<SymbolId> bound;
    for (const HirBinding &binding : body.bindings)
      if (binding.info.symbol != 0)
        bound.insert(binding.info.symbol);
    for (const HirValue &value : body.values)
      if (value.source) {
        lowered.insert(value.source);
        if (const auto *name = exprAs<Variable>(value.source);
            name && bound.contains(value.symbol))
          variables.insert(&name->name());
        // The same for `T(1)`.
        if (const auto *call = exprAs<Call>(value.source);
            call &&
            value.intrinsic == IntrinsicKind::NumericTypeParameterConversion)
          if (const auto *name = exprAs<Variable>(call->callee().get())) {
            variables.insert(&name->name());
            numbers.insert(name);
          }
      }
    // The program has nothing of a branch that `if constexpr` did not select.
    std::unordered_set<const Stmt *> selected;
    for (const HirStatement &statement : body.statements)
      if (statement.source)
        selected.insert(statement.source);
    for (const HirStatement &statement : body.statements)
      if (const auto *branches = stmtAs<IfStmt>(statement.source);
          branches && branches->isConstexpr() &&
          statement.kind == HirStatementKind::CompileTimeBranch)
        for (const StmtPtr &branch :
             {branches->thenBranch(), branches->elseBranch()})
          if ((stmtAs<BlockStmt>(branch.get()) ||
               stmtAs<IfStmt>(branch.get())) &&
              !selected.contains(branch.get()))
            discarded.insert(branch.get());
    options.discarded = [this](const Stmt &branch) {
      return discarded.contains(&branch);
    };
    options.type = [this](const TypeRef &type) {
      if (!this->judged.contains(&type) && !numbers.contains(&type))
        note(this->names.harm(type, scope));
    };
    options.token = [this](const Token &token) {
      const Brings *known = this->names.find(token.lexeme, true, scope);
      if (known && *known == Brings::Unknown &&
          !this->judged.contains(&token) &&
          !scope.parameters.contains(token.lexeme))
        suspects.push_back(&token);
      return token;
    };
    options.expression = [this](const Expr &expression) -> ExprPtr {
      seen.insert(&expression);
      // A question about types. The compiler answers it; the program runs
      // nothing of it and keeps no value, and the code that depends on the
      // answer is judged by itself.
      if (exprAs<MemberRequirement>(&expression) ||
          exprAs<ConceptTest>(&expression) || exprAs<LayoutQuery>(&expression))
        return std::make_unique<LiteralExpr>(Literal(false));
      // Only a variable can be assigned or have a field.
      const auto used = [&](const ExprPtr &object) {
        if (const auto *name = exprAs<Variable>(object.get()))
          variables.insert(&name->name());
      };
      if (const auto *assigned = exprAs<Assign>(&expression))
        variables.insert(&assigned->path().last());
      // What stands after `.` or `->` is a member of a value, never a type.
      // Only a function can have defaults there.
      if (const auto *call = exprAs<Call>(&expression))
        if (const auto *member = exprAs<Get>(call->callee().get());
            member && this->names.functions.contains(member->name().lexeme))
          called.insert(member);
      if (const auto *field = exprAs<Get>(&expression)) {
        used(field->object());
        if (!called.contains(field))
          variables.insert(&field->name());
      }
      if (const auto *field = exprAs<Set>(&expression)) {
        used(field->object());
        variables.insert(&field->name());
      }
      // The initializer of a field that writes none has the field's name here.
      if (const auto *braces = exprAs<DirectInitializer>(&expression))
        for (const Token *brace : {&braces->brace(), &braces->closingBrace()})
          variables.insert(brace);
      const auto *name = exprAs<QualifiedName>(&expression);
      if (name && !this->judged.contains(name)) {
        note(this->names.harm(name->name(), scope,
                              name->ownerType().has_value()));
        const std::vector<Token> &path = name->name().segments;
        for (std::size_t i = 0; i + 1 < path.size(); ++i)
          if (this->names.withLifetimes.contains(path[i].lexeme))
            members.emplace_back(name, path[i].lexeme);
      }
      if (const auto *call = exprAs<Call>(&expression))
        // As a token, a name is caught only when it is known to be harmful by
        // itself. An alias that names a lifetime of its own class and a callee
        // that nothing declares are caught only here. The latter is harmless
        // where this body doesn't run it, as in a branch that was discarded,
        // and where the scheme could read it, as a macro's type parameter.
        if (const auto *name = exprAs<Variable>(call->callee().get());
            name && !this->judged.contains(name) && !numbers.contains(name) &&
            !values.contains(name->name().lexeme) &&
            (this->names.find(name->name().lexeme, true, scope) ||
             (lowered.contains(&expression) &&
              !this->judged.contains(&expression))))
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
    std::unordered_set<const Expr *> constant;
    for (const auto &[original, unused] : copy.statements) {
      seenStatements.insert(original);
      if (const auto *branches = stmtAs<IfStmt>(original);
          branches && branches->isConstexpr())
        addConstant(branches->condition(), constant);
      if (const auto *assertion = stmtAs<StaticAssertDecl>(original))
        addConstant(assertion->condition(), constant);
      // The start repeats the first name of the expression, which is judged.
      if (const auto *run = stmtAs<ExpressionStmt>(original))
        variables.insert(&run->expressionStart());
    }
    noteMembers(constant);
    noteSuspects();
  }
  void visit(const ExprPtr &expression) {
    if (expression)
      visit(*expression);
  }
  void visit(const Expr &expression) {
    if (!cloneExpr(expression, 0, options))
      note("a body whose written lifetimes are not known");
    noteMembers({});
    noteSuspects();
  }
  // What the body runs and its source does not show.
  void visitRest(const HirBody &body) {
    visitValues(body, [](const HirStatement &) { return true; });
  }
  // Of the statements beside an initializer, only those of its macros belong to
  // it. The others are declarations, which are judged by themselves.
  void visitInitializers(const HirBody &body, bool macrosToo) {
    std::vector<HirValueId> macros;
    for (const HirValue &value : body.values)
      if (macrosToo && value.kind == HirValueKind::ScopedResult)
        macros.push_back(value.id);
    const HirInitializerReachability run =
        hirInitializerReachability(body, macros);
    if (!run.complete)
      note("a macro whose statements are not known");
    visitValues(body, [&](const HirStatement &statement) {
      return run.statements.contains(statement.id);
    });
  }

  std::optional<std::string> result() const { return found; }

private:
  template <typename Runs> void visitValues(const HirBody &body, Runs runs) {
    for (const HirValue &value : body.values)
      if (const Scope *written = names.aroundDefault(value.source, scope);
          written && !seen.contains(value.source)) {
        const Scope around = std::exchange(scope, *written);
        visit(*value.source);
        scope = around;
      }
    for (const HirStatement &statement : body.statements)
      if (statement.source && !seenStatements.contains(statement.source) &&
          runs(statement))
        visit(*statement.source);
    for (const HirValue &value : body.values)
      if (value.source && !seen.contains(value.source))
        visit(*value.source);
  }

  // Names that are types with a lifetime somewhere, and may be variables here.
  std::vector<const Token *> suspects;
  void noteSuspects() {
    for (const Token *name : suspects)
      if (!variables.contains(name))
        note("a name in the body that can bring a lifetime: " + name->lexeme);
    suspects.clear();
  }

  // Where a member of a class with lifetimes is named, whose need nobody has
  // compared with what the class is given.
  std::vector<std::pair<const Expr *, std::string>> members;
  void noteMembers(const std::unordered_set<const Expr *> &constant) {
    for (const auto &[name, owner] : members)
      if (!constant.contains(name))
        note("a member of " + owner + ", which has lifetimes");
    members.clear();
  }
  // The names in a condition that the compiler answers. What such a call runs
  // is judged before it runs, and the call has only constants. So each lifetime
  // can be `static`, which every need allows; one that is written is noted by
  // itself. A closure in it has a body of its own.
  static void addConstant(const ExprPtr &condition,
                          std::unordered_set<const Expr *> &constant) {
    std::unordered_set<const Expr *> named;
    AstCloneOptions options;
    options.expression = [&named](const Expr &expression) -> ExprPtr {
      if (exprAs<Lambda>(&expression))
        return std::make_unique<LiteralExpr>(Literal(false));
      named.insert(&expression);
      return nullptr;
    };
    if (cloneExpr(*condition, 0, options))
      constant.merge(named);
  }

  void note(std::optional<std::string> reason) {
    if (reason && !found)
      found = std::move(reason);
  }

  const Names &names;
  const Judged &judged;
  Scope scope;
  NameSet values;
  std::unordered_set<const Token *> variables;
  // The members that a call names and that a function with defaults can be.
  std::unordered_set<const Expr *> called;
  // Where the body names the type of a number.
  std::unordered_set<const void *> numbers;
  // What this body runs, and what it leaves out.
  std::unordered_set<const Expr *> lowered;
  std::unordered_set<const Stmt *> discarded;
  AstCloneOptions options;
  std::unordered_set<const Expr *> seen;
  std::unordered_set<const Stmt *> seenStatements;
  std::optional<std::string> found;
};

std::optional<std::string> WrittenTypes::reason(const FunctionDecl *source,
                                                const ClassDecl *owner,
                                                const HirBody &body,
                                                const Judged &judged) const {
  Search search(*names, owner, body, judged);
  if (source) {
    search.add(*source);
    if (source->body())
      search.visit(*source->body());
  }
  search.visitRest(body);
  return search.result();
}

std::optional<std::string> WrittenTypes::reason(const ConstructorDecl *source,
                                                const ClassDecl *owner,
                                                const HirBody &body,
                                                const Judged &judged) const {
  Search search(*names, owner, body, judged);
  if (source) {
    search.add(source->genericParameters());
    for (const ConstructorInitializer &initializer : source->initializers())
      for (const ExprPtr &argument : initializer.arguments)
        search.visit(argument);
    if (source->body())
      search.visit(*source->body());
  }
  search.visitRest(body);
  return search.result();
}

std::optional<std::string> WrittenTypes::reason(const DestructorDecl *source,
                                                const ClassDecl *owner,
                                                const HirBody &body,
                                                const Judged &judged) const {
  Search search(*names, owner, body, judged);
  if (source && source->body())
    search.visit(*source->body());
  search.visitRest(body);
  return search.result();
}

std::optional<std::string>
WrittenTypes::initializerReason(const ClassDecl *owner, bool fields,
                                const HirBody &body,
                                const Judged &judged) const {
  Search search(*names, owner, body, judged);
  // The constructors have the initializers of the fields too, with what a macro
  // writes there, and know the lifetimes of the class.
  search.visitInitializers(body, !fields);
  return search.result();
}

namespace {

void addType(const TypeRef &type, std::unordered_set<const void *> &judged) {
  judged.insert(&type);
  for (const Token &segment : type.name.segments)
    judged.insert(&segment);
  for (const auto *arguments : {&type.arguments, &type.lifetimeArguments})
    for (const TypeRef &argument : *arguments)
      addType(argument, judged);
  if (type.qualifiedOwner)
    addType(*type.qualifiedOwner, judged);
}

// Whether a type names a type parameter anywhere.
bool mentions(const TypeRef &type, const std::string &name) {
  const auto inside = [&](const TypeRef &part) { return mentions(part, name); };
  return std::ranges::any_of(
             type.name.segments,
             [&](const Token &segment) { return segment.lexeme == name; }) ||
         std::ranges::any_of(type.arguments, inside) ||
         (type.qualifiedOwner && inside(*type.qualifiedOwner));
}

// Whether a type or a lifetime names one of a declaration's own parameters.
bool namesParameter(const RegionType &type);

bool bringsLifetime(const std::optional<WrittenLocal> &written) {
  return written &&
         (written->incomplete || written->type || !written->bounds.empty());
}

// The defaults with a lifetime that a call relies on. A written argument
// decides a type parameter, and so does an operand whose parameter is just that
// type. No answer where that or a default is not known.
std::optional<std::vector<std::pair<std::size_t, RegionType>>>
reliedDefaults(const HirFunctionInstance &callee, const Call &call,
               RegionSchemeProvider &schemes, const RegionSource &fresh) {
  auto defaults = schemes.typeDefaults(
      {SchemeOwner::Kind::Function, callee.declaration}, fresh);
  if (!defaults)
    return std::nullopt;
  const auto parameters =
      withoutLifetimeParameters(callee.source->genericParameters());
  std::vector<std::pair<std::size_t, RegionType>> result;
  const auto decided = [&](const Token &name) {
    for (std::size_t i = 0; i < std::min(callee.source->parameters().size(),
                                         call.arguments().size());
         ++i) {
      const Parameter &parameter = callee.source->parameters()[i];
      const TypeRef &type = parameter.type;
      if (!parameter.pack && type.name.segments.size() == 1 &&
          type.name.last().lexeme == name.lexeme && !type.qualifiedOwner &&
          type.arguments.empty() && type.pointers.empty() &&
          type.arrayExtents.empty() && !type.isFunctionSignature())
        return true;
    }
    return false;
  };
  // An operand can decide it through a larger type, too.
  const auto inOperand = [&](const Token &name) {
    for (std::size_t i = 0; i < callee.source->parameters().size(); ++i) {
      const Parameter &parameter = callee.source->parameters()[i];
      if ((parameter.pack || i < call.arguments().size()) &&
          mentions(parameter.type, name.lexeme))
        return true;
    }
    return false;
  };
  // Then the position of an argument is not that of its parameter.
  const bool shifted =
      std::ranges::any_of(parameters, [](const GenericParameter &parameter) {
        return bool(parameter.pack);
      });
  for (std::size_t i = 0; i < defaults->size(); ++i) {
    std::optional<WrittenLocal> &one = (*defaults)[i];
    // Without a lifetime it brings nothing, whether the call relies on it.
    if (!bringsLifetime(one))
      continue;
    if (shifted || parameters.size() != defaults->size())
      return std::nullopt;
    if (i < call.typeArguments().size() || decided(parameters[i].name))
      continue;
    if (one->incomplete || !one->type || !one->bounds.empty() ||
        namesParameter(*one->type) || inOperand(parameters[i].name))
      return std::nullopt;
    result.emplace_back(i, std::move(*one->type));
  }
  return result;
}

// The parts of a body whose text stands somewhere else.
struct Elsewhere {
  // A default argument belongs to the declaration that the call selects.
  std::unordered_map<HirValueId, SchemeOwner> values;
  std::unordered_map<HirBindingId, SchemeOwner> bindings;
  // The initializer of a `thread_local`, which is a body of its own.
  std::unordered_set<HirValueId> ownValues;
  std::unordered_set<HirBindingId> ownBindings;
  // What the function runs besides.
  std::unordered_set<const void *> run;
  bool leavesOut(const HirValue &value) const {
    return ownValues.contains(value.id) && !run.contains(value.source);
  }
  bool leavesOut(const HirBinding &binding) const {
    return ownBindings.contains(binding.id) && !run.contains(binding.variable);
  }
};

Elsewhere writtenElsewhere(const HirBody &body, const HirProgram &hir) {
  std::vector<std::vector<HirValueId>> roots;
  std::vector<SchemeOwner> owners;
  const auto add = [&](const HirConstructorInstance *callee,
                       std::span<const HirValueId> arguments) {
    if (!callee || arguments.empty())
      return;
    roots.emplace_back(arguments.begin(), arguments.end());
    owners.push_back({SchemeOwner::Kind::Constructor, callee->declaration});
  };
  // The elements that empty braces make. They only have default arguments, and
  // the HIR does not mark those.
  std::unordered_set<HirValueId> elements;
  for (const HirValue &value : body.values)
    if (const auto *braces = exprAs<ArrayInitializer>(value.source);
        value.kind == HirValueKind::ArrayInitializer &&
        (!value.source || (braces && braces->elements().empty())))
      elements.insert(value.operands.begin(), value.operands.end());
  for (const HirValue &value : body.values) {
    if (value.constructorTarget)
      add(hir.findConstructorInstance(*value.constructorTarget),
          elements.contains(value.id) ? value.operands
                                      : value.defaultArguments);
    else if (value.functionTarget && !value.defaultArguments.empty())
      if (const auto *callee =
              hir.findFunctionInstance(*value.functionTarget)) {
        roots.push_back(value.defaultArguments);
        owners.push_back({SchemeOwner::Kind::Function, callee->declaration});
      }
  }
  for (const HirConstructorInstance &constructor : hir.constructorInstances())
    if (&constructor.body == &body)
      for (const HirConstructorInitializer &initializer :
           constructor.initializers)
        if (initializer.constructorTarget)
          add(hir.findConstructorInstance(*initializer.constructorTarget),
              std::span(initializer.arguments)
                  .subspan(std::min(initializer.explicitArgumentCount,
                                    initializer.arguments.size())));
  Elsewhere result;
  std::vector<HirInitializerReachability> parts =
      hirInitializerReachabilityBatch(body, roots);
  // One default argument can call something with another one, which is the
  // smaller part and belongs to that callee.
  std::vector<std::size_t> order(parts.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::ranges::stable_sort(
      order, {}, [&](std::size_t i) { return parts[i].values.size(); });
  for (const std::size_t i : order) {
    for (const HirValueId value : parts[i].values)
      result.values.try_emplace(value, owners[i]);
    for (const HirBindingId binding : parts[i].bindings)
      result.bindings.try_emplace(binding, owners[i]);
  }
  std::vector<HirValueId> own;
  for (const HirStatement &statement : body.statements)
    if (const auto *variable = stmtAs<VariableDecl>(statement.source);
        variable && variable->isThreadLocal() &&
        statement.kind == HirStatementKind::Variable && statement.value)
      own.push_back(*statement.value);
  if (!own.empty()) {
    HirInitializerReachability part = hirInitializerReachability(body, own);
    // The function can run the same default argument itself.
    for (const HirValue &value : body.values)
      if (!part.values.contains(value.id))
        result.run.insert(value.source);
    for (const HirBinding &binding : body.bindings)
      if (!part.bindings.contains(binding.id))
        result.run.insert(binding.variable);
    result.ownValues = std::move(part.values);
    result.ownBindings = std::move(part.bindings);
  }
  return result;
}

bool isParameter(SchemeRegion region) {
  return region != staticSchemeRegion && region < firstUnwritten;
}
bool namesParameter(const RegionType &type) {
  return type.erased.kind == SemanticType::TypeParameter ||
         std::ranges::any_of(type.regions, isParameter) ||
         std::ranges::any_of(type.arguments, namesParameter);
}

} // namespace

BodyWrites findWrites(const HirBody &body, const SchemeOwner &owner,
                      const HirProgram &hir, RegionSchemeProvider &schemes,
                      const HirLambda *closure, SchemeRegion *next) {
  SchemeRegion own = firstUnwritten;
  SchemeRegion &numbers = next ? *next : own;
  BodyWrites found;
  // What a closure's own signature writes is in its scheme. A lifetime of the
  // function or class around it stands for any lifetime there: the body has to
  // hold for each, so every call can mean another one.
  if (closure && closure->source &&
      !schemes.lambdaScheme(closure->type).incomplete) {
    for (const Parameter &parameter : closure->source->parameters())
      addType(parameter.type, found.judged);
    addType(closure->source->returnType(), found.judged);
  }
  const RegionSource fresh = [&numbers] { return numbers++; };
  const Elsewhere elsewhere = writtenElsewhere(body, hir);
  for (const HirBinding &binding : body.bindings) {
    // The variables of an initializer are the fields, which the class
    // describes.
    if (!binding.variable || owner.kind == SchemeOwner::Kind::Class)
      continue;
    const auto place = elsewhere.bindings.find(binding.id);
    const bool called = place != elsewhere.bindings.end();
    WrittenLocal type = schemes.writtenLocalType(called ? place->second : owner,
                                                 *binding.variable, fresh);
    // The parameters of a callee mean nothing in this body.
    if (type.incomplete ||
        (called &&
         ((type.type && namesParameter(*type.type)) || !type.bounds.empty())))
      continue;
    if (type.type && !elsewhere.leavesOut(binding))
      found.locals.emplace(binding.variable, std::move(type));
    addType(binding.variable->type(), found.judged);
  }
  // A `for` over a range states the type of its variable a second time.
  for (const HirStatement &statement : body.statements)
    if (const auto *loop = stmtAs<RangeForStmt>(statement.source))
      if (const auto *element = stmtAs<VariableDecl>(loop->elementBinding());
          element && found.judged.contains(&element->type()))
        addType(loop->bindingType(), found.judged);
  // The type before the `::` of a case only says which case it is. The names
  // in the pattern get their types from the value that is matched.
  for (const HirStatement &statement : body.statements)
    if (const auto *match = stmtAs<SwitchStmt>(statement.source))
      for (const SwitchArm &arm : match->arms())
        for (const SwitchLabel &label : arm.labels) {
          const auto *call = exprAs<Call>(label.value.get());
          const auto *path = exprAs<QualifiedName>(call ? call->callee().get()
                                                        : label.value.get());
          if (!path)
            continue;
          if (path->ownerType())
            addType(*path->ownerType(), found.judged);
          for (const Token &segment : path->name().segments)
            found.judged.insert(&segment);
          found.judged.insert(path);
        }
  // A variable of this body is no type of its name. A body around it searches
  // its text, too, and knows only its own variables.
  for (const HirBinding &binding : body.bindings) {
    if (binding.variable)
      found.judged.insert(&binding.variable->name());
    if (binding.parameter)
      found.judged.insert(&binding.parameter->name);
    if (binding.payloadPattern)
      found.judged.insert(&*binding.payloadPattern);
  }
  if (closure && closure->source) {
    for (const LambdaCapture &capture : closure->source->captures())
      found.judged.insert(&capture.name);
  }
  // A field that is called without `this.` is no declaration's name, either.
  // Its type is the class's to describe.
  const auto isValue = [&](const Expr *callee) {
    return std::ranges::any_of(body.values, [&](const HirValue &value) {
      return value.source == callee && value.symbol != 0 &&
             (value.kind == HirValueKind::Variable ||
              value.kind == HirValueKind::MemberAccess) &&
             value.info.category == ValueCategory::Place;
    });
  };
  // A field or a variable that the body reads or writes is no type of its name.
  for (const HirValue &value : body.values)
    if (const auto *name = exprAs<Variable>(value.source);
        name && value.symbol != 0 &&
        value.info.category == ValueCategory::Place &&
        (value.kind == HirValueKind::Variable ||
         value.kind == HirValueKind::MemberAccess)) {
      found.judged.insert(name);
      found.judged.insert(&name->name());
    }
  // An operation of the compiler has no callee here. Each function that
  // declares it has to be without a lifetime in its defaults. Nothing declares
  // the members of a text view or an array.
  const auto ownMember = [&](const HirValue &value, const Call &call) {
    const auto *member = exprAs<Get>(call.callee().get());
    const auto first = [&](const HirValue &of) {
      return of.operands.empty() ? nullptr
                                 : body.findValue(of.operands.front());
    };
    const HirValue *object = member ? first(value) : nullptr;
    if (object && object->source == member)
      object = first(*object);
    return object && (object->info.type.kind == SemanticType::StringView ||
                      object->info.type.kind == SemanticType::Array);
  };
  std::unordered_map<IntrinsicKind, bool> operations;
  const auto plain = [&](IntrinsicKind kind) {
    if (kind == IntrinsicKind::None)
      return false;
    const auto [known, first] = operations.emplace(kind, false);
    if (first) {
      const auto declared = schemes.intrinsicDeclarations(kind);
      known->second =
          std::ranges::all_of(declared, [&](const SchemeOwner &one) {
            const auto defaults = schemes.typeDefaults(one, fresh);
            return defaults && std::ranges::none_of(*defaults, bringsLifetime);
          });
    }
    return known->second;
  };
  std::unordered_map<const Expr *, IntrinsicKind> operation;
  const auto undeclared = [&](IntrinsicKind kind) {
    return schemes.intrinsicDeclarations(kind).empty();
  };
  // The function that a call runs, if it is the same one each time that the
  // body has the call. Only that declaration's defaults matter, whatever else
  // has its name.
  std::unordered_map<const Expr *, const HirFunctionInstance *> resolved;
  for (const HirValue &value : body.values) {
    const auto *call = exprAs<Call>(value.source);
    if (!call || (!value.functionTarget && value.kind != HirValueKind::Call))
      continue;
    // None where one of them has a callee.
    const IntrinsicKind kind =
        value.functionTarget ||
                (undeclared(value.intrinsic) && !ownMember(value, *call))
            ? IntrinsicKind::None
            : value.intrinsic;
    if (const auto [known, first] = operation.emplace(value.source, kind);
        !first && known->second != kind)
      known->second = IntrinsicKind::None;
    const Expr *named = call->callee().get();
    const auto *alone = exprAs<Variable>(named);
    const auto *member = exprAs<Get>(named);
    const auto *path = exprAs<QualifiedName>(named);
    const Token *name = alone    ? &alone->name()
                        : member ? &member->name()
                        : path   ? &path->name().last()
                                 : nullptr;
    const HirFunctionInstance *callee =
        value.functionTarget ? hir.findFunctionInstance(*value.functionTarget)
                             : nullptr;
    if (!callee || !callee->source || !name ||
        callee->source->name().lexeme != name->lexeme)
      callee = nullptr;
    const auto [known, first] = resolved.emplace(value.source, callee);
    if (!first && (!callee || !known->second ||
                   known->second->declaration != callee->declaration))
      known->second = nullptr;
  }
  // `f.run()` can call what the field `run` has. A method is no place.
  for (const HirValue &value : body.values)
    if (const auto *member = exprAs<Get>(value.source);
        member && value.kind == HirValueKind::MemberAccess &&
        value.info.category == ValueCategory::Place && value.symbol != 0)
      found.judged.insert(&member->name());
  // The name of a call's callee is a part of the call.
  std::unordered_set<const Expr *> callees;
  for (const HirValue &value : body.values)
    if (const auto *call = exprAs<Call>(value.source))
      callees.insert(call->callee().get());
  std::unordered_set<const Expr *> asked;
  for (const HirValue &value : body.values) {
    const auto *call = exprAs<Call>(value.source);
    const auto *cast = exprAs<Conversion>(value.source);
    const auto *path = exprAs<QualifiedName>(value.source);
    if ((!call && !cast && !path) || callees.contains(value.source) ||
        !asked.insert(value.source).second)
      continue;
    const auto place = elsewhere.values.find(value.id);
    const bool called = place != elsewhere.values.end();
    WrittenRegions written = schemes.writtenRegions(
        called ? place->second : owner, *value.source, fresh);
    if (written.incomplete ||
        (called && ((written.type && namesParameter(*written.type)) ||
                    std::ranges::any_of(written.arguments, namesParameter) ||
                    std::ranges::any_of(written.lifetimes, isParameter) ||
                    !written.forwarded.empty() || !written.open.empty() ||
                    !written.bounds.empty()))) {
      found.unknown.insert(value.source);
      continue;
    }
    if (call && value.functionTarget && !written.forwarded.empty())
      found.forwarded.emplace(value.source, std::move(written.forwarded));
    if (call && value.functionTarget && !written.open.empty())
      found.open.emplace(value.source, std::move(written.open));
    // The function is asked for the default type arguments that the call relies
    // on. Its own name stays in question where that has no answer.
    const auto target = resolved.find(value.source);
    auto relied = call && target != resolved.end() && target->second
                      ? reliedDefaults(*target->second, *call, schemes, fresh)
                      : std::nullopt;
    const auto runs = operation.find(value.source);
    if (!relied && call && runs != operation.end() && plain(runs->second))
      relied.emplace();
    if (relied)
      written.defaults = std::move(*relied);
    if ((written.type || !written.arguments.empty() ||
         !written.lifetimes.empty() || !written.defaults.empty()) &&
        !elsewhere.leavesOut(value))
      found.expressions.emplace(value.source, std::move(written));
    if (cast)
      addType(cast->targetType(), found.judged);
    const auto *name = call ? exprAs<Variable>(call->callee().get()) : nullptr;
    if (call) {
      found.judged.insert(value.source);
      for (const auto *arguments :
           {&call->typeArguments(), &call->lifetimeArguments()})
        for (const TypeRef &argument : *arguments)
          addType(argument, found.judged);
      path = exprAs<QualifiedName>(call->callee().get());
    }
    const bool function =
        call && !value.constructorTarget && !value.enumVariant && !relied;
    if (relied)
      if (const auto *member = exprAs<Get>(call->callee().get()))
        found.judged.insert(&member->name());
    if (path) {
      if (path->ownerType())
        addType(*path->ownerType(), found.judged);
      const std::vector<Token> &segments = path->name().segments;
      for (std::size_t i = 0; i + (function ? 1 : 0) < segments.size(); ++i)
        found.judged.insert(&segments[i]);
      found.judged.insert(path);
    }
    if (name && (!function || (!value.functionTarget && isValue(name)))) {
      found.judged.insert(&name->name());
      found.judged.insert(name);
    }
  }
  // A statement keeps the first token of its expression a second time.
  std::unordered_map<const Expr *, const Token *> starts;
  for (const HirStatement &statement : body.statements)
    if (const auto *whole = stmtAs<ExpressionStmt>(statement.source))
      starts.emplace(whole->expression().get(), &whole->expressionStart());
  for (const auto &[expression, start] : starts) {
    const auto *call = exprAs<Call>(expression);
    const auto *name = call ? exprAs<Variable>(call->callee().get()) : nullptr;
    const auto *path =
        call ? exprAs<QualifiedName>(call->callee().get()) : nullptr;
    const Token *first = name ? &name->name()
                         : path && !path->ownerType()
                             ? &path->name().segments.front()
                             : nullptr;
    if (first && found.judged.contains(first) && first->lexeme == start->lexeme)
      found.judged.insert(start);
  }
  return found;
}

} // namespace lang::regions
