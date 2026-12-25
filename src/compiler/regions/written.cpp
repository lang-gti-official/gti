#include "written.h"

#include "gti/ast_clone.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <vector>

namespace lang::regions {
namespace {

using Names = std::set<std::string, std::less<>>;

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

bool writes(const TypeRef &type, const Names &names) {
  if (type.referenceLifetime && type.referenceLifetime->name.lexeme != "_")
    return true;
  const auto spelling = [](const TypeRef &argument) -> std::string_view {
    return argument.name.segments.empty()
               ? std::string_view()
               : std::string_view(argument.name.last().lexeme);
  };
  return std::ranges::any_of(type.lifetimeArguments,
                             [&](const TypeRef &argument) {
                               return spelling(argument) != "_";
                             }) ||
         std::ranges::any_of(type.arguments, [&](const TypeRef &argument) {
           // The parser leaves open what a plain name is.
           return (argument.genericArgumentSyntax ==
                       GenericArgumentSyntax::Lifetime &&
                   spelling(argument) != "_") ||
                  (argument.genericArgumentSyntax ==
                       GenericArgumentSyntax::UnresolvedIdentifier &&
                   names.contains(spelling(argument)));
         });
}

class Search {
public:
  Search(const std::vector<GenericParameter> &own, const ClassDecl *owner) {
    addNames(own, names);
    if (owner) {
      addNames(owner->lifetimeParameters(), names);
      for (const TypeRef &pattern : owner->genericArgumentPatterns())
        addNames(pattern, names);
    }
    options.type = [this](const TypeRef &type) {
      found = found || writes(type, names);
    };
  }

  // Copying visits every type that the source has.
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
  AstCloneOptions options;
  bool found = false;
  bool unknown = false;
};

} // namespace

std::optional<std::string> writtenLifetime(const FunctionDecl &function,
                                           const ClassDecl *owner) {
  Search search(function.lifetimeParameters(), owner);
  if (function.body())
    search.visit(*function.body());
  return search.result();
}

std::optional<std::string> writtenLifetime(const ConstructorDecl &constructor,
                                           const ClassDecl *owner) {
  Search search(constructor.lifetimeParameters(), owner);
  for (const ConstructorInitializer &initializer : constructor.initializers())
    for (const ExprPtr &argument : initializer.arguments)
      search.visit(argument);
  if (constructor.body())
    search.visit(*constructor.body());
  return search.result();
}

std::optional<std::string> writtenLifetime(const DestructorDecl &destructor,
                                           const ClassDecl *owner) {
  Search search({}, owner);
  if (destructor.body())
    search.visit(*destructor.body());
  return search.result();
}

} // namespace lang::regions
