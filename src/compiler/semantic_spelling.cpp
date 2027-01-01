#include "semantic_spelling.h"

#include "gti/generic_instantiation_limits.h"

#include <algorithm>

namespace lang::semantic_spelling {

std::string expressionSpelling(const Expr &expression) {
  if (const auto *test = exprAs<ConceptTest>(&expression))
    return typeRefSpelling(
        TypeRef{test->application().name, test->application().arguments});
  if (const auto *query = exprAs<MemberRequirement>(&expression)) {
    const auto type = [](const TypeRef &value) {
      return (value.referenceMutability ? std::string("mut ") : std::string()) +
             typeRefSpelling(value);
    };
    std::string result = "requires";
    if (!query->isExpressionRequirement() || !query->parameters().empty()) {
      result += " (";
      if (!query->isExpressionRequirement())
        result += type(query->receiver()) + " " + query->binding().lexeme;
      for (std::size_t i = 0; i < query->parameters().size(); ++i) {
        if (i || !query->isExpressionRequirement())
          result += ", ";
        result +=
            type(query->parameters()[i]) + " " + query->bindings()[i].lexeme;
      }
      result += ")";
    }
    result += " { ";
    if (query->unsafeKeyword())
      result += "unsafe ";
    if (const auto *loop = stmtAs<RangeForStmt>(query->iteration().get())) {
      result += "for (";
      if (loop->bindingMutability() == Mutability::Mutable)
        result += "mut ";
      result += typeRefSpelling(loop->bindingType()) + " " +
                loop->bindingName().lexeme + " : " +
                expressionSpelling(*query->expression()) + ") {";
      if (const auto *body = stmtAs<BlockStmt>(loop->sourceBody()))
        for (const auto &statement : body->statements())
          if (const auto *check = stmtAs<StaticAssertDecl>(statement.get())) {
            result +=
                " static_assert(" + expressionSpelling(*check->condition());
            if (check->messageToken())
              result += ", " + check->messageToken()->lexeme;
            result += "); ";
          }
      return result + "} }";
    }
    result += "{ ";
    if (query->isExpressionRequirement()) {
      result += expressionSpelling(*query->expression());
    } else {
      result += query->binding().lexeme + "." + query->member().lexeme + "(";
      for (std::size_t i = 0; i < query->arguments().size(); ++i) {
        if (i)
          result += ", ";
        result += query->arguments()[i].lexeme;
      }
      result += ")";
    }
    result += " }";
    if (!query->inferredResult() || query->borrowedFrom()) {
      // The supplier is the requirement parameter the result's region names.
      std::string spelled = type(query->result());
      if (query->borrowedFrom()) {
        const std::string region = query->borrowedFrom()->lexeme;
        if (!spelled.empty() && spelled.back() == '>' &&
            !query->result().reference)
          spelled.insert(spelled.size() - 1, ", " + region);
        else
          spelled += "<" + region + ">";
      }
      result += " -> " + spelled;
    }
    return result + "; }";
  }
  if (const auto *variable = exprAs<Variable>(&expression))
    return variable->name().lexeme;
  if (const auto *qualified = exprAs<QualifiedName>(&expression))
    return pathSpelling(qualified->name());
  if (const auto *literal = exprAs<LiteralExpr>(&expression))
    return literal->token().lexeme;
  if (const auto *layout = exprAs<LayoutQuery>(&expression))
    return layout->keyword().lexeme + "(" + typeRefSpelling(layout->type()) +
           ")";
  if (const auto *group = exprAs<Grouping>(&expression)) {
    const auto value = expressionSpelling(*group->expression());
    return group->unsafeKeyword() ? "unsafe { " + value + " }"
                                  : "(" + value + ")";
  }
  if (const auto *binary = exprAs<Binary>(&expression))
    return "(" + expressionSpelling(*binary->left()) + " " +
           binary->oper().lexeme + " " + expressionSpelling(*binary->right()) +
           ")";
  if (const auto *logical = exprAs<Logical>(&expression))
    return "(" + expressionSpelling(*logical->left()) + " " +
           logical->oper().lexeme + " " +
           expressionSpelling(*logical->right()) + ")";
  if (const auto *unary = exprAs<Unary>(&expression))
    return unary->oper().lexeme + expressionSpelling(*unary->right());
  if (const auto *get = exprAs<Get>(&expression))
    return expressionSpelling(*get->object()) + get->access().lexeme +
           get->name().lexeme;
  if (const auto *call = exprAs<Call>(&expression)) {
    std::string result = expressionSpelling(*call->callee());
    if (!call->typeArguments().empty()) {
      result += "<";
      for (std::size_t index = 0; index < call->typeArguments().size();
           ++index) {
        if (index != 0)
          result += ", ";
        result += typeRefSpelling(call->typeArguments()[index]);
      }
      result += ">";
    }
    result += "(";
    for (std::size_t index = 0; index < call->arguments().size(); ++index) {
      if (index != 0)
        result += ", ";
      result += expressionSpelling(*call->arguments()[index]);
    }
    return result + ")";
  }
  return "<expression>";
}

std::string qualifiedName(const std::vector<std::string> &scope,
                          std::size_t segmentCount, std::string_view name) {
  std::string result;
  for (std::size_t index = 0; index < segmentCount; ++index) {
    if (!result.empty()) {
      result += "::";
    }
    result += scope[index];
  }
  if (!result.empty()) {
    result += "::";
  }
  result += name;
  return result;
}

std::string qualifiedName(const std::vector<std::string> &scope,
                          std::string_view name) {
  return qualifiedName(scope, scope.size(), name);
}

std::string pathSpelling(const NamePath &path) {
  std::string result;
  for (const Token &segment : path.segments) {
    if (!result.empty()) {
      result += "::";
    }
    result += segment.lexeme;
  }
  return result;
}

std::string typeRefSpelling(const TypeRef &type) {
  if (type.genericValueExpression) {
    return arrayExtentSpelling(*type.genericValueExpression);
  }
  std::string result =
      !type.pointers.empty() && type.pointers.front().pointeeConst ? "const "
                                                                   : "";
  result += type.qualifiedOwner ? typeRefSpelling(*type.qualifiedOwner) +
                                      "::" + type.name.last().lexeme
                                : pathSpelling(type.name);
  if (!type.arguments.empty()) {
    result += '<';
    for (std::size_t index = 0; index < type.arguments.size(); ++index) {
      if (index != 0) {
        result += ", ";
      }
      result += typeRefSpelling(type.arguments[index]);
    }
    result += '>';
  }
  for (std::size_t index = 0; index < type.pointers.size(); ++index) {
    if (index != 0 && type.pointers[index].pointeeConst) {
      result += " const";
    }
    result += '*';
  }
  for (const ArrayExtentExprPtr &extent : type.arrayExtents) {
    result +=
        '[' + (extent ? arrayExtentSpelling(*extent) : std::string("?")) + ']';
  }
  if (type.reference) {
    result += type.reference->lexeme;
  }
  return result;
}

std::string callableSpelling(const ExprPtr &callee) {
  if (const auto *variable = exprAs<Variable>(callee.get())) {
    return variable->name().lexeme;
  }
  if (const auto *qualified = exprAs<QualifiedName>(callee.get())) {
    return pathSpelling(qualified->name());
  }
  if (const auto *member = exprAs<Get>(callee.get())) {
    return member->name().lexeme;
  }
  return "function";
}

std::string_view classKindSpelling(ClassKind kind) {
  switch (kind) {
  case ClassKind::Class:
    return "class";
  case ClassKind::Struct:
    return "struct";
  case ClassKind::Interface:
    return "interface";
  case ClassKind::Union:
    return "union";
  }
  return "type";
}

std::string typeSpelling(const SemanticModel &semantics,
                         const SemanticType &type) {
  return SemanticTypePrinter(semantics).print(type);
}

namespace {

std::string instanceOutline(const SemanticModel &semantics, std::string name,
                            std::span<const SemanticType> arguments,
                            std::size_t levels) {
  name += '<';
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if (index != 0)
      name += ", ";
    name += typeOutline(semantics, arguments[index], levels);
  }
  return name + '>';
}

} // namespace

std::string typeOutline(const SemanticModel &semantics,
                        const SemanticType &type, std::size_t levels) {
  if (type.arguments.empty())
    return typeSpelling(semantics, type);
  if (levels == 0)
    return "...";
  if (type.kind == SemanticType::Class || type.kind == SemanticType::Enum) {
    SemanticType plain = type;
    plain.arguments.clear();
    plain.valueArguments.clear();
    return instanceOutline(semantics, typeSpelling(semantics, plain),
                           type.arguments, levels - 1);
  }
  std::size_t budget = 8;
  return typeExceeds(type, budget) ? "..." : typeSpelling(semantics, type);
}

std::string growingInstance(const SemanticModel &semantics,
                            std::string_view name,
                            std::span<const SemanticType> arguments) {
  constexpr std::size_t deep = 8;
  const auto nests = [](const auto &self, const SemanticType &type,
                        std::size_t levels) -> bool {
    return levels == 0 || std::ranges::any_of(type.arguments, [&](auto &inner) {
             return self(self, inner, levels - 1);
           });
  };
  if (std::ranges::none_of(arguments, [&](const SemanticType &argument) {
        return nests(nests, argument, deep);
      }))
    return {};
  return instanceOutline(semantics, std::string(name), arguments, 3);
}

} // namespace lang::semantic_spelling
