#include "written.h"

#include "gti/ast_clone.h"

#include <algorithm>
#include <string_view>

namespace lang::regions {
namespace {

void addNames(const std::vector<GenericParameter> &parameters, Names &names) {
  for (const GenericParameter &parameter : parameters)
    names.insert(parameter.name.lexeme);
}

// A definition for exact arguments, such as `Box<int&<a>>`, names lifetimes in
// its patterns. A type's name among them does no harm: it stands for no
// lifetime argument, so it can only add a reason.
void addNames(const TypeRef &pattern, Names &names) {
  if (pattern.referenceLifetime)
    names.insert(pattern.referenceLifetime->name.lexeme);
  for (const TypeRef &argument : pattern.lifetimeArguments)
    if (!argument.name.segments.empty())
      names.insert(argument.name.last().lexeme);
  for (const TypeRef &argument : pattern.arguments) {
    if (argument.genericArgumentSyntax != GenericArgumentSyntax::Type &&
        argument.name.segments.size() == 1)
      names.insert(argument.name.last().lexeme);
    addNames(argument, names);
  }
}

Names lifetimesOf(const ClassDecl &type) {
  Names names;
  addNames(type.lifetimeParameters(), names);
  for (const TypeRef &pattern : type.genericArgumentPatterns())
    addNames(pattern, names);
  return names;
}

// Whether `type` itself, and not a type inside it, writes a lifetime other
// than those in `bound`.
bool writes(const TypeRef &type, const Names &names, const Names &bound = {}) {
  const auto written = [&](std::string_view name) {
    return name != "_" && !bound.contains(name);
  };
  const auto spelling = [](const TypeRef &argument) -> std::string_view {
    return argument.name.segments.empty()
               ? std::string_view()
               : std::string_view(argument.name.last().lexeme);
  };
  // A generic argument is a type of its own here. The parser leaves open what
  // a plain name among them is.
  return (type.referenceLifetime &&
          written(type.referenceLifetime->name.lexeme)) ||
         (type.genericArgumentSyntax == GenericArgumentSyntax::Lifetime &&
          written(spelling(type))) ||
         (type.genericArgumentSyntax ==
              GenericArgumentSyntax::UnresolvedIdentifier &&
          names.contains(spelling(type)) && written(spelling(type))) ||
         std::ranges::any_of(type.lifetimeArguments,
                             [&](const TypeRef &argument) {
                               return written(spelling(argument));
                             });
}

// The same for the types inside it, too, and for the names it mentions.
bool writesAnywhere(const TypeRef &type, const Names &names,
                    const Names &writing, Names bound) {
  if (type.lifetimeBinder)
    for (const auto &parameter : type.lifetimeBinder->parameters)
      bound.insert(parameter.name.lexeme);
  const auto inside = [&](const TypeRef &one) {
    return writesAnywhere(one, names, writing, bound);
  };
  return writes(type, names, bound) ||
         std::ranges::any_of(type.name.segments,
                             [&](const Token &segment) {
                               return writing.contains(segment.lexeme);
                             }) ||
         std::ranges::any_of(type.arguments, inside) ||
         std::ranges::any_of(type.lifetimeArguments, inside) ||
         (type.qualifiedOwner && inside(*type.qualifiedOwner));
}

bool writes(const TypeAliasDecl &alias, const Names &names,
            const Names &writing) {
  Names bound;
  addNames(alias.lifetimeParameters(), bound);
  return writesAnywhere(alias.target(), names, writing, std::move(bound));
}

class Search {
public:
  Search(const std::vector<GenericParameter> &own, const ClassDecl *owner,
         const Names &writing)
      : writing(writing) {
    if (owner) {
      names = lifetimesOf(*owner);
      // Inside the class, its own aliases can name its lifetimes.
      for (const StmtPtr &member : owner->members())
        if (const auto *alias = stmtAs<TypeAliasDecl>(member.get());
            alias && writes(*alias, names, writing))
          this->writing.insert(alias->name().lexeme);
    }
    addNames(own, names);
    options.type = [this](const TypeRef &type) {
      found = found || writes(type, names);
    };
    options.token = [this](const Token &token) {
      found = found || this->writing.contains(token.lexeme);
      return token;
    };
  }
  Search(const Search &) = delete;
  Search &operator=(const Search &) = delete;

  // Copying visits every type and every name that the source has.
  void visit(const Stmt &statement) {
    if (!cloneStmt(statement, 0, options).statement)
      unknown = true;
  }
  void visit(const ExprPtr &expression) {
    if (expression && !cloneExpr(*expression, 0, options))
      unknown = true;
  }

  std::optional<std::string> result() const {
    if (found)
      return "a lifetime written in the body";
    if (unknown)
      return "a body whose written lifetimes are not known";
    return std::nullopt;
  }

private:
  Names names;
  Names writing;
  AstCloneOptions options;
  bool found = false;
  bool unknown = false;
};

void addFields(const StmtList &members,
               std::vector<const VariableDecl *> &fields) {
  for (const StmtPtr &member : members) {
    if (const auto *group = stmtAs<MutableFieldGroupDecl>(member.get()))
      addFields(group->members(), fields);
    if (const auto *field = stmtAs<VariableDecl>(member.get()))
      fields.push_back(field);
  }
}

} // namespace

Names namesThatWrite(const std::vector<const Stmt *> &declarations) {
  Names writing;
  const auto defaults = [&](const std::vector<GenericParameter> &parameters) {
    return std::ranges::any_of(
        parameters, [&](const GenericParameter &parameter) {
          return parameter.defaultType &&
                 writesAnywhere(*parameter.defaultType, {}, writing, {});
        });
  };
  const auto one = [&](const Stmt *statement) -> const Token * {
    if (const auto *alias = stmtAs<TypeAliasDecl>(statement))
      return writes(*alias, {}, writing) ? &alias->name() : nullptr;
    if (const auto *type = stmtAs<ClassDecl>(statement))
      return defaults(type->genericParameters()) ? &type->name() : nullptr;
    if (const auto *type = stmtAs<EnumDecl>(statement))
      return defaults(type->genericParameters()) ? &type->name() : nullptr;
    if (const auto *function = stmtAs<FunctionDecl>(statement))
      return defaults(function->genericParameters()) ? &function->name()
                                                     : nullptr;
    return nullptr;
  };
  // One alias can name another.
  for (bool grew = true; grew;) {
    grew = false;
    const auto add = [&](const Stmt *statement) {
      if (const Token *name = one(statement))
        grew = writing.insert(name->lexeme).second || grew;
    };
    for (const Stmt *declaration : declarations) {
      add(declaration);
      if (const auto *type = stmtAs<ClassDecl>(declaration))
        for (const StmtPtr &member : type->members())
          add(member.get());
    }
  }
  return writing;
}

std::optional<std::string> writtenLifetime(const FunctionDecl &function,
                                           const ClassDecl *owner,
                                           const Names &writing) {
  Search search(function.lifetimeParameters(), owner, writing);
  if (function.body())
    search.visit(*function.body());
  return search.result();
}

std::optional<std::string> writtenLifetime(const ConstructorDecl &constructor,
                                           const ClassDecl *owner,
                                           const Names &writing) {
  Search search(constructor.lifetimeParameters(), owner, writing);
  for (const ConstructorInitializer &initializer : constructor.initializers())
    for (const ExprPtr &argument : initializer.arguments)
      search.visit(argument);
  if (constructor.body())
    search.visit(*constructor.body());
  return search.result();
}

std::optional<std::string> writtenLifetime(const DestructorDecl &destructor,
                                           const ClassDecl *owner,
                                           const Names &writing) {
  Search search({}, owner, writing);
  if (destructor.body())
    search.visit(*destructor.body());
  return search.result();
}

std::optional<std::string> writtenLifetime(const VariableDecl &variable,
                                           const ClassDecl *owner,
                                           const Names &writing) {
  Search search({}, owner, writing);
  search.visit(variable.initializer());
  return search.result();
}

std::vector<const VariableDecl *> fieldsOf(const ClassDecl &type) {
  std::vector<const VariableDecl *> fields;
  addFields(type.members(), fields);
  return fields;
}

} // namespace lang::regions
