#pragma once

#include "gti/formatter.h"
#include "gti/lexer.h"
#include "gti/syntax_capture.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lang::format_detail {

// This is an editor convention, not a symbol resolver. Keep declarations
// visible before the invocation opaque, and prefer the frontend's known
// prose boundaries when formatting a checked document generation.
struct SourceSelection {
  std::string_view source;
  const FormatOptions &options;
  std::unordered_map<std::size_t, const FormatOptions::EmbeddedFormat *>
      &providers;
  std::span<const std::pair<std::size_t, std::size_t>> prose;
  bool hasSnapshot;
  std::unordered_set<std::string> local;
  std::size_t visited = 0;
  bool inHeader = false;

  bool operator()(const std::vector<Token> &prefix, std::size_t name) {
    const auto open =
        source.find_first_not_of(" \t\r\n", prefix.back().position + 1);
    if (open == source.npos || source[open] != '{')
      return false;
    const auto start = source.find_first_not_of(" \t\r\n", open + 1);
    if (start == source.npos)
      return false;
    if (hasSnapshot) {
      const auto it = std::lower_bound(
          prose.begin(), prose.end(), open + 1,
          [](const auto &range, auto offset) { return range.first < offset; });
      if (it == prose.end() || it->first != open + 1)
        return false;
    }
    for (; visited < name; ++visited) {
      const auto &token = prefix[visited];
      if (token.kind == TokenKind::HASH_MACRO)
        inHeader = true;
      if (token.kind == TokenKind::LEFT_BRACE ||
          token.kind == TokenKind::SEMICOLON)
        inHeader = false;
      if (inHeader && token.kind == TokenKind::IDENTIFIER &&
          (prefix[visited + 1].kind == TokenKind::LEFT_PAREN ||
           prefix[visited + 1].kind == TokenKind::LESS))
        local.insert(token.lexeme);
    }
    std::string qualified = prefix[name].lexeme;
    if (name && prefix[name - 1].kind == TokenKind::SCOPE) {
      if (name < 2 || (name > 2 && prefix[name - 3].kind == TokenKind::SCOPE))
        return false;
      qualified = prefix[name - 2].lexeme + "::" + qualified;
    } else if (local.contains(qualified) ||
               (name && (prefix[name - 1].kind == TokenKind::DOT ||
                         prefix[name - 1].kind == TokenKind::ARROW))) {
      return false;
    }
    if (auto provider = options.embeddedMacros.find(qualified);
        provider != options.embeddedMacros.end()) {
      providers.emplace(open, &provider->second);
      return true;
    }
    const auto &names = options.markupMacros;
    return source[start] == '<' &&
           std::find(names.begin(), names.end(), qualified) != names.end();
  }
};

// A layout reader for the source-input markup dialect. The language lexer
// supplies the GTI islands, including their nested strings and comments. No
// expansion, tag registry, component resolution or attribute semantics here.
class MarkupLayout {
  using Text = std::string_view;
  using Expression = std::function<std::string(Text, std::size_t)>;

public:
  MarkupLayout(Text group, const FormatOptions &options, Expression expression)
      : group(group), options(options), expression(std::move(expression)) {}

  std::optional<std::string> render(std::size_t columns) {
    Lexer lexer;
    const auto scan =
        lexer.scanProceduralGroup(std::string(group), {}, 0,
                                  ProceduralInputKind::Source, CompileLimits{});
    if (scan.problem != ProceduralGroupScan::Problem::None ||
        scan.offset != group.size())
      return std::nullopt;
    for (auto [begin, end] : scan.interpolations) {
      const auto &tokens = scan.capture.tokens;
      bool nested = false;
      for (std::size_t i = begin + 1; i + 1 < end; ++i) {
        if ((tokens[i].kind == TokenKind::BANG &&
             tokens[i - 1].kind == TokenKind::IDENTIFIER &&
             (tokens[i + 1].kind == TokenKind::LEFT_BRACE ||
              tokens[i + 1].kind == TokenKind::LEFT_PAREN)) ||
            (tokens[i].kind == TokenKind::QUESTION &&
             tokens[i + 1].kind == TokenKind::LESS))
          nested = true;
      }
      islands.push_back(
          {tokens[begin].position, tokens[end - 1].position + 1, nested});
    }
    skip();
    auto root = element(columns + options.indentWidth, 0);
    skip();
    if (!root || cursor != group.size() - 1 || island != islands.size() ||
        exceeded)
      return std::nullopt;
    if (root->find('\n') == Text::npos && group.find('\n') == Text::npos &&
        columns + root->size() + 4 <= width)
      return "{ " + *root + " }";
    auto result =
        "{" + line(columns + options.indentWidth) + *root + line(columns) + "}";
    if (exceeded || result.size() > CompileLimits{}.syntaxBytes)
      return std::nullopt;
    return result;
  }

private:
  static constexpr std::size_t width = 100;
  Text group;
  const FormatOptions &options;
  Expression expression;
  struct Island {
    std::size_t start;
    std::size_t end;
    bool nested;
  };
  std::vector<Island> islands;
  std::size_t cursor = 1;
  std::size_t island = 0;
  std::size_t remaining = CompileLimits{}.syntaxBytes;
  bool exceeded = false;

  std::string line(std::size_t columns) {
    // Bound amplification by deeply nested, densely packed tags.
    if (columns >= remaining) {
      exceeded = true;
      return {};
    }
    remaining -= columns + 1;
    if (options.insertSpaces)
      return "\n" + std::string(columns, ' ');
    return "\n" + std::string(columns / options.indentWidth, '\t') +
           std::string(columns % options.indentWidth, ' ');
  }

  char peek() const { return cursor < group.size() ? group[cursor] : '\0'; }

  bool take(Text pattern) {
    if (!group.substr(cursor).starts_with(pattern))
      return false;
    cursor += pattern.size();
    return true;
  }

  static bool space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  }

  bool skip() {
    const auto start = cursor;
    while (space(peek()))
      ++cursor;
    return start != cursor;
  }

  static bool letter(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  }

  Text name(bool tag) {
    const auto start = cursor;
    do {
      if (!letter(peek()))
        return {};
      ++cursor;
      while (letter(peek()) || (peek() >= '0' && peek() <= '9'))
        ++cursor;
    } while (take("-") || (tag && take("::")));
    return group.substr(start, cursor - start);
  }

  std::optional<std::string> quoted() {
    const auto start = cursor++;
    while (cursor < group.size()) {
      if (take("\""))
        return std::string(group.substr(start, cursor - start));
      if (take("\\") && cursor == group.size())
        break;
      ++cursor;
    }
    return std::nullopt;
  }

  std::optional<std::string> braced(std::size_t columns, bool spread = false) {
    if (island == islands.size() || islands[island].start != cursor)
      return std::nullopt;
    auto [begin, end, nested] = islands[island++];
    cursor = end;
    auto body = group.substr(begin + 1, end - begin - 2);
    const auto first = body.find_first_not_of(" \t\r\n");
    if (first == Text::npos)
      return std::nullopt;
    if (spread) {
      if (!body.substr(first).starts_with("..."))
        return std::nullopt;
      body.remove_prefix(first + 3);
    }
    // GTI must never reflow inline markup branches as comparisons. Leave
    // complex branches and nested macros exactly as the author wrote them.
    if (nested || body.find("//") != Text::npos ||
        body.find("/*") != Text::npos)
      return std::string(group.substr(begin, end - begin));
    auto formatted = expression(body, columns);
    if (formatted.empty() || formatted.size() > remaining)
      return std::nullopt;
    remaining -= formatted.size();
    return (spread ? "{..." : "{") + formatted + "}";
  }

  std::optional<std::string> attribute(std::size_t columns) {
    if (peek() == '{')
      return braced(columns, true);
    auto key = name(false);
    if (key.empty())
      return std::nullopt;
    const auto end = cursor;
    skip();
    if (!take("=")) {
      cursor = end;
      return std::string(key);
    }
    skip();
    auto value = peek() == '"' ? quoted() : braced(columns);
    if (!value)
      return std::nullopt;
    return std::string(key) + "=" + *value;
  }

  std::optional<std::string> element(std::size_t columns, std::size_t depth) {
    if (exceeded || depth >= CompileLimits{}.syntaxDepth || !take("<"))
      return std::nullopt;
    const bool fragment = peek() == '>';
    const auto tag = name(true);
    if (tag.empty() && !fragment)
      return std::nullopt;
    const auto indent = columns + options.indentWidth;
    std::string result = "<" + std::string(tag);
    std::vector<std::string> attrs;
    auto length = columns + result.size();
    bool multiline = false;
    bool selfClosing = false;
    for (;;) {
      const bool spaced = skip();
      if (take(">"))
        break;
      if (take("/>")) {
        selfClosing = true;
        break;
      }
      if (!spaced)
        return std::nullopt;
      auto attr = attribute(indent);
      if (!attr)
        return std::nullopt;
      length += attr->size() + 1;
      multiline |= attr->find('\n') != Text::npos;
      attrs.push_back(std::move(*attr));
    }
    multiline |= !attrs.empty() && length + (selfClosing ? 2 : 1) > width;
    for (const auto &attr : attrs)
      result += (multiline ? line(indent) : " ") + attr;
    if (multiline)
      result += line(columns);
    if (selfClosing)
      return result + "/>";
    result += ">";

    // Whitespace-only runs between nodes are ignored. Every byte of a run
    // containing prose belongs to the rendered value, including its edges.
    std::vector<std::string> children;
    bool prose = false;
    bool structural = false;
    bool trailingBreak = false;
    while (!take("</")) {
      if (cursor >= group.size() - 1 || exceeded)
        return std::nullopt;
      trailingBreak = false;
      std::optional<std::string> child;
      if (peek() == '<') {
        structural = true;
        child = element(indent, depth + 1);
      } else if (peek() == '{') {
        child = braced(indent);
      } else if (peek() == '"') {
        child = quoted();
      } else {
        const auto start = cursor;
        while (cursor < group.size() - 1 && peek() != '<' && peek() != '{' &&
               peek() != '"') {
          if (peek() == '\\' && cursor + 1 < group.size() &&
              Text("\\\"{}").find(group[cursor + 1]) != Text::npos)
            ++cursor;
          ++cursor;
        }
        auto raw = group.substr(start, cursor - start);
        if (std::all_of(raw.begin(), raw.end(), space)) {
          trailingBreak = raw.find('\n') != Text::npos;
          continue;
        }
        child = std::string(raw);
        prose = true;
      }
      if (!child)
        return std::nullopt;
      structural |= child->find('\n') != Text::npos;
      children.push_back(std::move(*child));
    }
    if (!take(tag))
      return std::nullopt;
    skip();
    if (!take(">"))
      return std::nullopt;
    const bool block = !prose && !children.empty() &&
                       (multiline || structural || children.size() > 1);
    for (const auto &child : children) {
      if (block)
        result += line(indent);
      result += child;
    }
    if (block || (trailingBreak && !children.empty()))
      result += line(columns);
    result += "</";
    result += tag;
    return result + ">";
  }
};

} // namespace lang::format_detail
