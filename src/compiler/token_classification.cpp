#include "gti/token_classification.h"

#include "gti/lexer.h"

#include <cctype>

namespace lang {
namespace {

using enum TokenKind;

class TokenClassifier {
public:
  explicit TokenClassifier(const std::vector<Token> &tokens) : tokens(tokens) {}

  // Call once per index, in ascending order: the attribute-list bounds are
  // carried forward so a long identifier run is not rescanned per token.
  std::optional<LexicalTokenClass> classify(std::size_t index) {
    const Token &token = tokens[index];
    if (index == 0 || !codegenListMember(index - 1))
      codegenListBegin = index;
    if (index == 0 || !nameListMember(index - 1))
      nameListBegin = index;

    if (token.kind == TRUE || token.kind == FALSE || token.kind == NULLPTR ||
        token.kind == THIS)
      return LexicalTokenClass::BuiltinValue;
    if (isDirectiveToken(token.kind))
      return LexicalTokenClass::Directive;
    // `inline` remains a reserved word outside a declaration attribute.
    // Recognize its attribute context before keyword coloring, including
    // comma lists.
    if ((token.lexeme == "inline" || token.lexeme == "cold" ||
         token.lexeme == "noinline") &&
        opensAttribute(codegenListBegin))
      return LexicalTokenClass::Attribute;
    if (isKeywordToken(token.kind))
      return LexicalTokenClass::Keyword;
    if (isTypeKeywordToken(token.kind))
      return LexicalTokenClass::Type;
    if (token.kind == STRING_LITERAL || token.kind == CHARACTER_LITERAL)
      return LexicalTokenClass::String;
    if (token.kind == INT_LITERAL || token.kind == FLOAT_LITERAL)
      return LexicalTokenClass::Number;
    if (isOperatorToken(token.kind))
      return LexicalTokenClass::Operator;
    if (token.kind != IDENTIFIER)
      return std::nullopt;
    if (implicitModifier(index))
      return LexicalTokenClass::Keyword;
    if (attribute(index))
      return LexicalTokenClass::Attribute;
    if (token.lexeme == "target")
      return LexicalTokenClass::Target;
    return std::nullopt;
  }

private:
  [[nodiscard]] bool kindAt(std::size_t index, TokenKind kind) const {
    return index < tokens.size() && tokens[index].kind == kind;
  }

  [[nodiscard]] bool codegenListMember(std::size_t index) const {
    return nameListMember(index) || (tokens[index].kind == CPP_RESERVED &&
                                     tokens[index].lexeme == "inline");
  }

  [[nodiscard]] bool nameListMember(std::size_t index) const {
    return tokens[index].kind == IDENTIFIER || tokens[index].kind == COMMA;
  }

  // `[[` directly before `index`.
  [[nodiscard]] bool opensAttribute(std::size_t index) const {
    return index >= 2 && tokens[index - 2].kind == LEFT_BRACKET &&
           tokens[index - 1].kind == LEFT_BRACKET;
  }

  [[nodiscard]] bool closesAttribute(std::size_t index) const {
    return kindAt(index, RIGHT_BRACKET) && kindAt(index + 1, RIGHT_BRACKET);
  }

  [[nodiscard]] bool conversionOperatorAt(std::size_t index) const {
    return index + 1 < tokens.size() && tokens[index].kind == OPERATOR &&
           (tokens[index + 1].kind == IDENTIFIER ||
            isTypeKeywordToken(tokens[index + 1].kind));
  }

  // `implicit` is a modifier only before a constructor's name or constant
  // specifier, or before a conversion operator: `operator` and its target
  // type, possibly after `virtual`.
  [[nodiscard]] bool implicitModifier(std::size_t index) const {
    return tokens[index].lexeme == "implicit" && index + 2 < tokens.size() &&
           (tokens[index + 1].kind == CONSTEXPR ||
            tokens[index + 1].kind == CONSTEVAL ||
            conversionOperatorAt(index + 1) ||
            (tokens[index + 1].kind == VIRTUAL &&
             conversionOperatorAt(index + 2)) ||
            (tokens[index + 1].kind == IDENTIFIER &&
             (tokens[index + 2].kind == LEFT_PAREN ||
              tokens[index + 2].kind == LESS)));
  }

  [[nodiscard]] bool attribute(std::size_t index) {
    const Token &token = tokens[index];
    if (opensAttribute(index)) {
      if (token.lexeme == "discard" && closesAttribute(index + 1))
        return true;
      if ((token.lexeme == "c_array" || token.lexeme == "link_name") &&
          kindAt(index + 1, LEFT_PAREN) &&
          kindAt(index + 2,
                 token.lexeme == "c_array" ? IDENTIFIER : STRING_LITERAL) &&
          kindAt(index + 3, RIGHT_PAREN) && closesAttribute(index + 4))
        return true;
    }
    if (!opensAttribute(nameListBegin))
      return false;
    if (nameListEnd <= index) {
      nameListEnd = index + 1;
      while (nameListEnd < tokens.size() && nameListMember(nameListEnd))
        ++nameListEnd;
    }
    const std::size_t declaration = nameListEnd + 2;
    return closesAttribute(nameListEnd) &&
           (kindAt(declaration, CLASS) || kindAt(declaration, STRUCT) ||
            kindAt(declaration, INTERFACE) || kindAt(declaration, UNION));
  }

  const std::vector<Token> &tokens;
  std::size_t codegenListBegin = 0;
  std::size_t nameListBegin = 0;
  std::size_t nameListEnd = 0;
};

} // namespace

std::vector<std::optional<LexicalTokenClass>>
classifyTokens(const std::vector<Token> &tokens) {
  std::vector<std::optional<LexicalTokenClass>> result;
  result.reserve(tokens.size());
  TokenClassifier classifier(tokens);
  for (std::size_t index = 0; index < tokens.size(); ++index)
    result.push_back(classifier.classify(index));
  return result;
}

std::vector<std::pair<std::size_t, std::size_t>>
commentRanges(std::string_view source) {
  std::vector<std::pair<std::size_t, std::size_t>> result;
  for (std::size_t index = 0; index < source.size();) {
    if (source[index] == 'R' && index + 1 < source.size() &&
        source[index + 1] == '"' &&
        (index == 0 ||
         !(std::isalnum(static_cast<unsigned char>(source[index - 1])) != 0 ||
           source[index - 1] == '_'))) {
      // A raw string may hold quotes and `//` without ending.
      index = scanRawStringLiteral(source, index).end;
      continue;
    }
    if (source[index] == '"' || source[index] == '\'') {
      const char delimiter = source[index];
      for (++index; index < source.size();) {
        if (source[index] == '\\' && index + 1 < source.size()) {
          index += 2;
        } else if (source[index++] == delimiter) {
          break;
        }
      }
      continue;
    }
    if (source[index] != '/' || index + 1 >= source.size() ||
        (source[index + 1] != '/' && source[index + 1] != '*')) {
      ++index;
      continue;
    }
    const std::size_t start = index;
    if (source[index + 1] == '/') {
      const std::size_t newline = source.find('\n', start);
      index = newline == std::string_view::npos ? source.size() : newline;
    } else {
      const std::size_t close = source.find("*/", start + 2);
      index = close == std::string_view::npos ? source.size() : close + 2;
    }
    result.emplace_back(start, index);
  }
  return result;
}

} // namespace lang
