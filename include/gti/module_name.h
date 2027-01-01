#pragma once

#include "gti/diagnostic.h"
#include "gti/environment.h"
#include "gti/token.h"
#include <span>
#include <string_view>

namespace lang {

// A component of an owner-local module name may also be a path-segment
// keyword, as the lexer classifies it in a `module` header, because importers
// always reach that name through a prefix (`std.async`, `dep.async`). An
// import alias or the first component of an import path may not.
[[nodiscard]] inline bool isModuleNameComponent(std::string_view name,
                                                bool pathSegment = false) {
  const auto letter = [](char value) {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
           value == '_';
  };
  if (name.empty() || !letter(name.front()) || name.starts_with("__gti_") ||
      isCppReservedIdentifier(name))
    return false;
  if (const auto keyword = keywords.find(name);
      keyword != keywords.end() &&
      !(pathSegment && isPathSegmentKeyword(keyword->second)))
    return false;
  for (char value : name)
    if (!letter(value) && !(value >= '0' && value <= '9'))
      return false;
  return true;
}

[[nodiscard]] inline bool isModuleName(std::string_view name) {
  if (name.empty())
    return false;
  while (true) {
    const auto separator = name.find('.');
    if (!isModuleNameComponent(name.substr(0, separator), true))
      return false;
    if (separator == std::string_view::npos)
      return true;
    name.remove_prefix(separator + 1);
  }
}

struct ModuleHeader {
  Token declaration;
  SourceSpan span;
  bool interface = false;
  std::size_t tokenEnd = 0;
  std::optional<EnvironmentAttribute> environment;
};

// Shared by source loading and project discovery; neither invents a second
// interpretation of a module's spelling or leading declaration.
[[nodiscard]] inline std::optional<ModuleHeader>
parseModuleHeader(std::span<const Token> tokens) {
  std::size_t first = 0;
  bool interface = !tokens.empty() && tokens[0].kind == TokenKind::EXPORT;
  if (interface)
    ++first;
  std::optional<EnvironmentAttribute> environment;
  if (startsEnvironmentAttribute(tokens.subspan(first))) {
    std::size_t failure = 0;
    const char *message = nullptr;
    auto parsed =
        parseEnvironmentAttribute(tokens.subspan(first), failure, message);
    if (!parsed)
      return std::nullopt;
    environment = std::move(parsed->attribute);
    first += parsed->tokenEnd;
    if (!interface && first < tokens.size() &&
        tokens[first].kind == TokenKind::EXPORT) {
      interface = true;
      ++first;
    }
  }
  if (first >= tokens.size() || tokens[first].kind != TokenKind::MODULE)
    return std::nullopt;
  ++first;
  std::size_t at = first;
  std::string name;
  while (at < tokens.size() && tokens[at].kind == TokenKind::IDENTIFIER) {
    name += tokens[at++].lexeme;
    if (at >= tokens.size() || tokens[at].kind != TokenKind::DOT)
      break;
    name += '.';
    ++at;
  }
  if (!isModuleName(name) || at >= tokens.size() ||
      tokens[at].kind != TokenKind::SEMICOLON)
    return std::nullopt;
  Token declaration = tokens[first];
  declaration.lexeme = std::move(name);
  // The documentation block belongs to the header's first token.
  declaration.leadingDocumentationMarkdown =
      tokens.front().leadingDocumentationMarkdown;
  return ModuleHeader{std::move(declaration),
                      {tokens[first].source.text(), tokens[first].position,
                       tokens[at - 1].position + tokens[at - 1].lexeme.size(),
                       tokens[first].line},
                      interface,
                      at + 1,
                      std::move(environment)};
}

[[nodiscard]] inline bool
startsModuleDeclaration(std::span<const Token> tokens) {
  if (tokens.empty())
    return false;
  if (tokens[0].kind == TokenKind::MODULE)
    return true;
  if (tokens.size() > 1 && tokens[0].kind == TokenKind::EXPORT &&
      tokens[1].kind == TokenKind::MODULE)
    return true;
  return parseModuleHeader(tokens).has_value();
}

} // namespace lang
