#include "gti/ast_printer.h"
#include "semantic_spelling.h"

#include <cstddef>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>

namespace lang {

std::string AstPrinter::print(const Expr &expr) {
  expr.accept(*this);
  return result;
}

void AstPrinter::visitAssignExpr(const Assign &expr) {
  std::string name;
  for (const Token &segment : expr.path().segments) {
    name += (name.empty() ? "" : "::") + segment.lexeme;
  }
  result = "(" + expr.oper().lexeme + " " + name + " " +
           printPtr(expr.value()) + ")";
}

void AstPrinter::visitArrayInitializerExpr(const ArrayInitializer &expr) {
  std::string text = "(array";
  for (const ExprPtr &element : expr.elements()) {
    text += " " + printPtr(element);
  }
  result = text + ")";
}

void AstPrinter::visitBinaryExpr(const Binary &expr) {
  result =
      parenthesize(expr.oper().lexeme, {expr.left().get(), expr.right().get()});
}

void AstPrinter::visitCallExpr(const Call &expr) {
  std::string text =
      (expr.macroBang() ? "(macro-call " : "(call ") + printPtr(expr.callee());
  if (!expr.typeArguments().empty()) {
    text += "<";
    for (std::size_t index = 0; index < expr.typeArguments().size(); ++index) {
      if (index > 0) {
        text += ",";
      }
      text += typeToString(expr.typeArguments()[index]);
    }
    text += ">";
  }
  if (expr.capturedArguments()) {
    result = text + "!" + expr.capturedArguments()->text + ")";
    return;
  }
  for (const auto &argument : expr.arguments()) {
    text += " " + printPtr(argument);
  }
  result = text + ")";
}

void AstPrinter::visitConditionalExpr(const ConditionalExpr &expr) {
  result =
      parenthesize("?:", {expr.condition().get(), expr.thenExpression().get(),
                          expr.elseExpression().get()});
}

void AstPrinter::visitConversionExpr(const Conversion &expr) {
  result = "(convert " + typeToString(expr.targetType()) + " " +
           printPtr(expr.value()) + ")";
}

void AstPrinter::visitDirectInitializerExpr(const DirectInitializer &expr) {
  std::string text = "(direct-init";
  for (std::size_t i = 0; i < expr.arguments().size(); ++i) {
    text += " ";
    if (!expr.designators().empty()) {
      text += "." + expr.designators()[i].lexeme + "=";
    }
    text += printPtr(expr.arguments()[i]);
  }
  result = text + ")";
}

void AstPrinter::visitDereferenceSetExpr(const DereferenceSet &expr) {
  result = "(" + expr.oper().lexeme + " *" + printPtr(expr.object()) + " " +
           printPtr(expr.value()) + ")";
}

void AstPrinter::visitGetExpr(const Get &expr) {
  result = "(" + expr.access().lexeme + " " + printPtr(expr.object()) + " " +
           expr.name().lexeme + ")";
}

void AstPrinter::visitPlaceSetExpr(const PlaceSet &expr) {
  result = parenthesize(expr.oper().lexeme,
                        {expr.target().get(), expr.value().get()});
}

void AstPrinter::visitGroupingExpr(const Grouping &expr) {
  result = parenthesize(expr.unsafeKeyword() ? "unsafe" : "group",
                        {expr.expression().get()});
}

void AstPrinter::visitIndexExpr(const Index &expr) {
  result = parenthesize("index", {expr.object().get(), expr.index().get()});
}

void AstPrinter::visitIndexSetExpr(const IndexSet &expr) {
  result = "(" + expr.oper().lexeme + " " + printPtr(expr.object()) + "[" +
           printPtr(expr.index()) + "] " + printPtr(expr.value()) + ")";
}

void AstPrinter::visitLambdaExpr(const Lambda &expr) {
  std::ostringstream stream;
  stream << (expr.isAsync() ? "(async lambda [" : "(lambda [");
  for (std::size_t index = 0; index < expr.captures().size(); ++index) {
    if (index != 0) {
      stream << ",";
    }
    const LambdaCapture &capture = expr.captures()[index];
    if (capture.mutKeyword)
      stream << "mut ";
    if (capture.borrow)
      stream << '&';
    stream << capture.name.lexeme;
    if (capture.explicitInitializer()) {
      stream << "=" << printPtr(capture.initializer);
    }
  }
  stream << "]";
  if (!expr.infersReturnType())
    stream << " -> " << typeToString(expr.returnType());
  stream << ")";
  result = stream.str();
}

void AstPrinter::visitLayoutQueryExpr(const LayoutQuery &expr) {
  result = "(" + expr.keyword().lexeme + " " + typeToString(expr.type()) + ")";
}

void AstPrinter::visitLiteralExpr(const LiteralExpr &expr) {
  result = literalToString(expr.value());
}

void AstPrinter::visitConceptTestExpr(const ConceptTest &expr) {
  result = "(concept-test " +
           typeToString(
               TypeRef{expr.application().name, expr.application().arguments}) +
           ")";
}

void AstPrinter::visitMemberRequirementExpr(const MemberRequirement &expr) {
  if (expr.isExpressionRequirement()) {
    std::string parameters;
    for (std::size_t index = 0; index < expr.parameters().size(); ++index)
      parameters += " " + typeToString(expr.parameters()[index]) + " " +
                    expr.bindings()[index].lexeme;
    const auto *loop = stmtAs<RangeForStmt>(expr.iteration().get());
    result =
        "(requires" + parameters + (expr.unsafeKeyword() ? " unsafe " : " ") +
        (loop ? "(for " + typeToString(loop->bindingType()) + " " +
                    loop->bindingName().lexeme + " : "
              : "") +
        printPtr(expr.expression()) + " " + typeToString(expr.result()) + ")";
    if (loop) {
      std::string text = result;
      if (const auto *body = stmtAs<BlockStmt>(loop->sourceBody()))
        for (const auto &statement : body->statements())
          if (const auto *check = stmtAs<StaticAssertDecl>(statement.get()))
            text += " (static_assert " + printPtr(check->condition()) + ")";
      result = text + ")";
    }
    return;
  }
  result = "(requires " + typeToString(expr.receiver()) + " " +
           expr.binding().lexeme;
  for (std::size_t index = 0; index < expr.parameters().size(); ++index)
    result += " " + typeToString(expr.parameters()[index]) + " " +
              expr.bindings()[index].lexeme;
  if (expr.unsafeKeyword())
    result += " unsafe";
  result += " (" + expr.receiverUse().lexeme + "." + expr.member().lexeme;
  for (const auto &argument : expr.arguments())
    result += " " + argument.lexeme;
  result += ") " + typeToString(expr.result()) + ")";
}

void AstPrinter::visitLogicalExpr(const Logical &expr) {
  result =
      parenthesize(expr.oper().lexeme, {expr.left().get(), expr.right().get()});
}

void AstPrinter::visitPackFoldExpr(const PackFold &expr) {
  result = "(pack-fold " + printPtr(expr.pattern()) + ")";
}

void AstPrinter::visitPackExpansionExpr(const PackExpansion &expr) {
  result = expr.name().lexeme + "...";
}

void AstPrinter::visitPostfixExpr(const Postfix &expr) {
  result = "(" + printPtr(expr.expression()) + expr.oper().lexeme + ")";
}

void AstPrinter::visitQualifiedNameExpr(const QualifiedName &expr) {
  if (expr.ownerType()) {
    result = semantic_spelling::typeRefSpelling(*expr.ownerType()) +
             "::" + expr.name().last().lexeme;
    return;
  }
  result.clear();
  for (const Token &segment : expr.name().segments) {
    if (!result.empty()) {
      result += "::";
    }
    result += segment.lexeme;
  }
}

void AstPrinter::visitThisExpr(const This &expr) {
  result = expr.keyword().lexeme;
}

void AstPrinter::visitSetExpr(const Set &expr) {
  result = "(" + expr.oper().lexeme + " " + printPtr(expr.object()) +
           expr.access().lexeme + expr.name().lexeme + " " +
           printPtr(expr.value()) + ")";
}

void AstPrinter::visitUnaryExpr(const Unary &expr) {
  result = parenthesize(expr.oper().lexeme, {expr.right().get()});
}

void AstPrinter::visitVariableExpr(const Variable &expr) {
  result = (expr.isMutablePattern() ? "mut " : "") +
           std::string(expr.isReferencePattern() ? "auto& " : "") +
           expr.name().lexeme;
}

std::string AstPrinter::typeToString(const TypeRef &type) {
  if (type.isFunctionSignature()) {
    const std::size_t count = *type.functionSignatureParameterCount;
    if (type.arguments.size() != count + 1) {
      return "?()";
    }
    std::string text;
    if (type.lifetimeBinder) {
      text = "for<";
      for (std::size_t index = 0;
           index < type.lifetimeBinder->parameters.size(); ++index) {
        if (index != 0) {
          text += ",";
        }
        text +=
            "lifetime " + type.lifetimeBinder->parameters[index].name.lexeme;
      }
      text += "> ";
    }
    text += typeToString(type.arguments.back()) + "(";
    for (std::size_t index = 0; index < count; ++index) {
      if (index != 0) {
        text += ",";
      }
      text += typeToString(type.arguments[index]);
    }
    return text + ")" +
           (type.functionSignatureQualifier
                ? " " + type.functionSignatureQualifier->lexeme
                : "");
  }
  if (type.isNativeFunction()) {
    std::string text = "(";
    const std::size_t parameterCount =
        type.nativeFunctionParameterCount.value_or(0);
    for (std::size_t index = 0;
         index < parameterCount && index < type.arguments.size(); ++index) {
      if (index != 0) {
        text += ",";
      }
      text += typeToString(type.arguments[index]);
    }
    text += ") -> ";
    text += type.arguments.size() == parameterCount + 1
                ? typeToString(type.arguments.back())
                : "?";
    return text;
  }
  std::string text;
  if (type.qualifiedOwner) {
    text = typeToString(*type.qualifiedOwner) + "::" + type.name.last().lexeme;
  } else {
    for (std::size_t index = 0; index < type.name.segments.size(); ++index) {
      if (index != 0) {
        text += "::";
      }
      text += type.name.segments[index].lexeme;
    }
  }
  if (!type.pointers.empty() && type.pointers.front().pointeeConst) {
    text = "const " + text;
  }
  if (type.referenceMutability) {
    text = "mut " + text;
  }
  if (!type.arguments.empty() || !type.lifetimeArguments.empty()) {
    // Type and value arguments, then lifetime arguments (RFC 0004 order).
    text += "<";
    bool first = true;
    for (const auto *list : {&type.arguments, &type.lifetimeArguments})
      for (const TypeRef &argument : *list) {
        if (!first) {
          text += ",";
        }
        first = false;
        text += typeToString(argument);
      }
    text += ">";
  }
  for (std::size_t index = 0; index < type.pointers.size(); ++index) {
    if (index != 0 && type.pointers[index].pointeeConst) {
      text += " const";
    }
    text += "*";
  }
  for (const ArrayExtentExprPtr &extent : type.arrayExtents) {
    text +=
        "[" + (extent ? arrayExtentSpelling(*extent) : std::string("?")) + "]";
  }
  if (type.reference) {
    text += type.reference->lexeme;
    if (type.referenceLifetime) {
      text += "<" + type.referenceLifetime->name.lexeme + ">";
    }
  }
  if (type.packExpansion) {
    text += "...";
  }
  return text;
}

std::string AstPrinter::printPtr(const ExprPtr &expr) {
  if (!expr) {
    return "<null>";
  }
  return print(*expr);
}

std::string
AstPrinter::parenthesize(std::string_view name,
                         std::initializer_list<const Expr *> expressions) {
  std::string text = "(";
  text += name;

  for (const Expr *expr : expressions) {
    text += " ";
    text += expr == nullptr ? "<null>" : print(*expr);
  }

  text += ")";
  return text;
}

std::string AstPrinter::literalToString(const Literal &literal) {
  if (std::holds_alternative<std::monostate>(literal)) {
    return "nil";
  }
  if (std::holds_alternative<std::nullptr_t>(literal)) {
    return "nullptr";
  }
  if (const auto *value = std::get_if<std::uint64_t>(&literal)) {
    return std::to_string(*value);
  }
  if (const auto *value = std::get_if<BinaryFloat>(&literal)) {
    std::ostringstream stream;
    const bool binary64 = value->format == BinaryFloatFormat::Binary64;
    stream << (binary64 ? "float64(0x" : "float32(0x") << std::hex
           << std::setw(binary64 ? 16 : 8) << std::setfill('0') << value->bits
           << ')';
    return stream.str();
  }
  if (const auto *value = std::get_if<CharacterLiteral>(&literal)) {
    switch (value->value) {
    case 0:
      return "'\\0'";
    case '\n':
      return "'\\n'";
    case '\r':
      return "'\\r'";
    case '\t':
      return "'\\t'";
    case '\\':
      return "'\\\\'";
    case '\'':
      return "'\\\''";
    default:
      if (value->value >= 32 && value->value <= 126) {
        return std::string("'") + static_cast<char>(value->value) + "'";
      }
      return "char(" + std::to_string(value->value) + ")";
    }
  }
  if (const auto *value = std::get_if<std::string>(&literal)) {
    return *value;
  }
  if (const auto *value = std::get_if<bool>(&literal)) {
    return *value ? "true" : "false";
  }

  return "nil";
}

} // namespace lang
