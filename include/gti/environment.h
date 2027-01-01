#pragma once

#include "gti/diagnostic.h"

#include <memory>
#include <string>
#include <vector>

namespace lang {

struct EnvironmentSelection {
  std::string selected;
  std::vector<std::string> vocabulary;

  bool operator==(const EnvironmentSelection &) const = default;
};

struct EnvironmentAttribute {
  Token name;
  std::vector<Token> roles;
};

[[nodiscard]] inline bool
startsEnvironmentAttribute(std::span<const Token> tokens) {
  return tokens.size() >= 3 && tokens[0].kind == TokenKind::LEFT_BRACKET &&
         tokens[1].kind == TokenKind::LEFT_BRACKET &&
         tokens[2].kind == TokenKind::IDENTIFIER &&
         tokens[2].lexeme == "environment";
}

struct ParsedEnvironmentAttribute {
  EnvironmentAttribute attribute;
  std::size_t tokenEnd;
};

// The parser reports the exact failing token. Module discovery uses the
// same successful shape to recognize attributed source headers.
[[nodiscard]] inline std::optional<ParsedEnvironmentAttribute>
parseEnvironmentAttribute(std::span<const Token> tokens, std::size_t &failure,
                          const char *&message) {
  std::size_t at = 3;
  const auto take = [&](TokenKind kind, const char *expected) {
    if (at >= tokens.size() || tokens[at].kind != kind) {
      failure = at;
      message = expected;
      return false;
    }
    ++at;
    return true;
  };

  EnvironmentAttribute attribute{.name = tokens[2]};
  if (!take(TokenKind::LEFT_PAREN, "Expect '(' after 'environment'."))
    return std::nullopt;
  do {
    if (!take(TokenKind::STRING_LITERAL,
              "Expect an environment string literal."))
      return std::nullopt;
    attribute.roles.push_back(tokens[at - 1]);
  } while (at < tokens.size() && tokens[at].kind == TokenKind::COMMA && ++at);
  if (!take(TokenKind::RIGHT_PAREN, "Expect ')' after environment names.") ||
      !take(TokenKind::RIGHT_BRACKET, "Expect ']]' after environment names.") ||
      !take(TokenKind::RIGHT_BRACKET, "Expect ']]' after environment names."))
    return std::nullopt;
  return ParsedEnvironmentAttribute{std::move(attribute), at};
}

struct EnvironmentFunctionSignature;

struct EnvironmentDeclaration {
  std::string name;
  std::string signature;
  SourceSpan declaration;
  SourceSpan restriction;
  std::vector<std::string> roles;
  bool available = true;
  bool exported = false;
  std::shared_ptr<const EnvironmentFunctionSignature> function;
};

} // namespace lang
