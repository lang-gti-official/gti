#include "gti/driver/doc_markdown.h"

#include "../compiler/source_text.h"
#include "gti/compile_limits.h"
#include "gti/lexer.h"
#include "gti/token_classification.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <deque>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace lang::driver {
namespace {

using ByteRange = std::pair<std::size_t, std::size_t>;

bool isSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v';
}
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isLetter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool isWord(char c) { return isLetter(c) || isDigit(c) || c == '_'; }
bool isPunctuation(char c) {
  const auto byte = static_cast<unsigned char>(c);
  return byte > 0x20 && byte < 0x7F && !isLetter(c) && !isDigit(c);
}
char lower(char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::string_view trim(std::string_view value) {
  while (!value.empty() && isSpace(value.front()))
    value.remove_prefix(1);
  while (!value.empty() && isSpace(value.back()))
    value.remove_suffix(1);
  return value;
}

void appendEscaped(std::string &out, std::string_view value) {
  for (const char c : value) {
    switch (c) {
    case '&':
      out += "&amp;";
      break;
    case '<':
      out += "&lt;";
      break;
    case '>':
      out += "&gt;";
      break;
    case '"':
      out += "&quot;";
      break;
    case '\'':
      out += "&#39;";
      break;
    default:
      out += c;
    }
  }
}

// The scalar of a bidirectional control encoded at `offset`, or 0. These can
// make code read differently from what the compiler sees.
std::uint32_t bidiControl(std::string_view text, std::size_t offset,
                          std::size_t &length) {
  const auto byte = [&](std::size_t index) -> unsigned {
    return offset + index < text.size()
               ? static_cast<unsigned char>(text[offset + index])
               : 0U;
  };
  if (byte(0) == 0xD8 && byte(1) == 0x9C) {
    length = 2;
    return 0x061C;
  }
  if (byte(0) != 0xE2 || (byte(1) != 0x80 && byte(1) != 0x81))
    return 0;
  const std::uint32_t scalar =
      0x2000 + ((byte(1) & 0x3F) << 6) + (byte(2) >= 0x80 ? byte(2) & 0x3F : 0);
  length = 3;
  return scalar == 0x200E || scalar == 0x200F ||
                 (scalar >= 0x202A && scalar <= 0x202E) ||
                 (scalar >= 0x2066 && scalar <= 0x2069)
             ? scalar
             : 0;
}

void appendCode(std::string &out, std::string_view text) {
  std::size_t plain = 0;
  for (std::size_t i = 0; i < text.size();) {
    std::size_t length = 1;
    if (const auto scalar = bidiControl(text, i, length)) {
      static constexpr std::string_view digits = "0123456789ABCDEF";
      appendEscaped(out, text.substr(plain, i - plain));
      out += "<span class=\"tok-bidi\">[U+";
      for (int shift = 12; shift >= 0; shift -= 4)
        out += digits[(scalar >> shift) & 0xF];
      out += "]</span>";
      i += length;
      plain = i;
    } else {
      ++i;
    }
  }
  appendEscaped(out, text.substr(plain));
}

// --- Highlighting ----------------------------------------------------------

struct CodeSpan {
  std::size_t begin;
  std::size_t end;
  std::string_view name;
};

std::string_view className(LexicalTokenClass value) {
  switch (value) {
  case LexicalTokenClass::Keyword:
    return "tok-keyword";
  case LexicalTokenClass::BuiltinValue:
    return "tok-literal";
  case LexicalTokenClass::Type:
    return "tok-type";
  case LexicalTokenClass::String:
    return "tok-string";
  case LexicalTokenClass::Number:
    return "tok-number";
  case LexicalTokenClass::Directive:
    return "tok-macro";
  case LexicalTokenClass::Attribute:
    return "tok-attribute";
  case LexicalTokenClass::Operator:
  case LexicalTokenClass::Target:
    return {};
  }
  return {};
}

void blank(std::string &code, std::size_t begin, std::size_t end) {
  for (std::size_t i = begin; i < end && i < code.size(); ++i)
    if (code[i] != '\n')
      code[i] = ' ';
}

// The literal text of each source-input macro group: everything at the
// group's own level, between its braces and interpolations.
void blankMacroText(std::string &code, const std::vector<Token> &tokens) {
  std::vector<bool> groups;
  for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
    const Token &token = tokens[i];
    switch (token.kind) {
    case TokenKind::LEFT_BRACE:
    case TokenKind::LEFT_PAREN:
    case TokenKind::LEFT_BRACKET:
      groups.push_back(token.proceduralSource);
      break;
    case TokenKind::RIGHT_BRACE:
    case TokenKind::RIGHT_PAREN:
    case TokenKind::RIGHT_BRACKET:
      if (!groups.empty())
        groups.pop_back();
      break;
    default:
      break;
    }
    if (!groups.empty() && groups.back())
      blank(code, token.position + token.lexeme.size(), tokens[i + 1].position);
  }
}

// Attribute names on functions and fields, which the shared classifier leaves
// to syntax-aware tools.
void markAttributes(const std::vector<Token> &tokens,
                    std::vector<std::optional<LexicalTokenClass>> &classes) {
  constexpr std::size_t limit = 64;
  for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
    if (tokens[i].kind != TokenKind::LEFT_BRACKET ||
        tokens[i + 1].kind != TokenKind::LEFT_BRACKET ||
        (i > 0 && (tokens[i - 1].kind == TokenKind::IDENTIFIER ||
                   tokens[i - 1].kind == TokenKind::RIGHT_BRACKET ||
                   tokens[i - 1].kind == TokenKind::RIGHT_PAREN)))
      continue;
    std::vector<std::size_t> names;
    int depth = 0;
    std::size_t j = i + 2;
    for (; j < tokens.size() && j < i + limit; ++j) {
      const TokenKind kind = tokens[j].kind;
      if (kind == TokenKind::LEFT_PAREN) {
        ++depth;
      } else if (kind == TokenKind::RIGHT_PAREN) {
        --depth;
      } else if (depth == 0 && (kind == TokenKind::IDENTIFIER ||
                                kind == TokenKind::CPP_RESERVED)) {
        names.push_back(j);
      } else if (depth == 0 && kind != TokenKind::COMMA &&
                 kind != TokenKind::SCOPE) {
        break;
      }
    }
    if (j + 1 < tokens.size() && tokens[j].kind == TokenKind::RIGHT_BRACKET &&
        tokens[j + 1].kind == TokenKind::RIGHT_BRACKET)
      for (const std::size_t name : names)
        classes[name] = LexicalTokenClass::Attribute;
  }
}

std::vector<CodeSpan> codeSpans(std::string_view source,
                                std::span<const ByteRange> prose) {
  // The lexer rejects a whole file for one bad byte and reports each stray
  // character. Blank what can only be literal or comment content; offsets and
  // token boundaries stay the same.
  std::string code(source);
  for (const auto &[begin, end] : prose)
    blank(code, begin, end);
  for (char &c : code)
    if (static_cast<unsigned char>(c) >= 0x80 || c == '$' || c == '`' ||
        c == '\r' || c == '\0')
      c = ' ';

  // Each diagnostic costs a scan for its line number, so stop at a few.
  constexpr std::size_t errorLimit = 50;
  bool markup = false;
  std::vector<Token> tokens;
  {
    Lexer lexer;
    lexer.setErrorLimit(errorLimit);
    // Without the program, `name! { <` is the only evidence that a macro takes
    // source text rather than tokens.
    lexer.selectProceduralSource(
        [&](const std::vector<Token> &, std::size_t) {
          const auto next =
              code.find_first_not_of(" \t\n", lexer.scanOffset() + 1);
          const bool selected = next != std::string::npos && code[next] == '<';
          markup = markup || selected;
          return selected;
        },
        CompileLimits{});
    tokens = lexer.scan(code);
    if (markup && !lexer.hadError()) {
      blankMacroText(code, tokens);
    } else if (markup) {
      Lexer plain;
      plain.setErrorLimit(errorLimit);
      tokens = plain.scan(code);
    }
  }

  auto classes = classifyTokens(tokens);
  markAttributes(tokens, classes);
  std::vector<CodeSpan> found;
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    if (!classes[i] || tokens[i].kind == TokenKind::END_OF_FILE)
      continue;
    const std::string_view name = className(*classes[i]);
    if (!name.empty() && !tokens[i].lexeme.empty())
      found.push_back({tokens[i].position,
                       tokens[i].position + tokens[i].lexeme.size(), name});
  }
  const std::size_t tokenCount = found.size();
  for (auto [begin, end] : commentRanges(code)) {
    if (end > begin && source[end - 1] == '\r')
      --end;
    const auto text = source.substr(begin, end - begin);
    found.push_back({begin, end,
                     text.starts_with("///") && !text.starts_with("////")
                         ? "tok-doc"
                         : "tok-comment"});
  }
  std::inplace_merge(
      found.begin(), found.begin() + static_cast<std::ptrdiff_t>(tokenCount),
      found.end(),
      [](const CodeSpan &a, const CodeSpan &b) { return a.begin < b.begin; });
  // The two scans can disagree after malformed input.
  std::size_t reached = 0;
  std::erase_if(found, [&](const CodeSpan &span) {
    if (span.begin < reached || span.end > source.size())
      return true;
    reached = span.end;
    return false;
  });
  return found;
}

class CodeWriter {
public:
  CodeWriter(std::string_view source, std::span<const CodeLink> requested,
             std::span<const ByteRange> prose)
      : source(source), spans(codeSpans(source, prose)) {
    for (const CodeLink &link : requested)
      if (link.length != 0 && link.offset < source.size() &&
          link.length <= source.size() - link.offset && !link.href.empty())
        links.push_back(&link);
    std::stable_sort(links.begin(), links.end(),
                     [](const CodeLink *a, const CodeLink *b) {
                       return a->offset < b->offset;
                     });
    std::size_t reached = 0;
    std::erase_if(links, [&](const CodeLink *link) {
      if (link->offset < reached)
        return true;
      reached = link->offset + link->length;
      return false;
    });
  }

  // Ranges must be requested in ascending order.
  void write(std::string &out, std::size_t begin, std::size_t end) {
    while (begin < end) {
      while (nextLink < links.size() &&
             links[nextLink]->offset + links[nextLink]->length <= begin)
        ++nextLink;
      if (nextLink == links.size() || links[nextLink]->offset >= end) {
        writeSpans(out, begin, end);
        return;
      }
      const CodeLink &link = *links[nextLink];
      if (link.offset > begin) {
        writeSpans(out, begin, link.offset);
        begin = link.offset;
      }
      const std::size_t stop = std::min(end, link.offset + link.length);
      out += "<a href=\"";
      appendEscaped(out, link.href);
      out += "\">";
      writeSpans(out, begin, stop);
      out += "</a>";
      begin = stop;
    }
  }

private:
  void writeSpans(std::string &out, std::size_t begin, std::size_t end) {
    while (begin < end) {
      while (nextSpan < spans.size() && spans[nextSpan].end <= begin)
        ++nextSpan;
      if (nextSpan == spans.size() || spans[nextSpan].begin >= end) {
        appendCode(out, source.substr(begin, end - begin));
        return;
      }
      const CodeSpan &span = spans[nextSpan];
      if (span.begin > begin) {
        appendCode(out, source.substr(begin, span.begin - begin));
        begin = span.begin;
      }
      const std::size_t stop = std::min(end, span.end);
      out += "<span class=\"";
      out += span.name;
      out += "\">";
      appendCode(out, source.substr(begin, stop - begin));
      out += "</span>";
      begin = stop;
    }
  }

  std::string_view source;
  std::vector<CodeSpan> spans;
  std::vector<const CodeLink *> links;
  std::size_t nextSpan = 0;
  std::size_t nextLink = 0;
};

// --- Shared inline syntax --------------------------------------------------

void appendUtf8(std::string &out, std::uint32_t scalar) {
  if (scalar == 0 || scalar > 0x10FFFF ||
      (scalar >= 0xD800 && scalar <= 0xDFFF))
    scalar = 0xFFFD;
  if (scalar < 0x80) {
    out += static_cast<char>(scalar);
  } else if (scalar < 0x800) {
    out += static_cast<char>(0xC0 | (scalar >> 6));
    out += static_cast<char>(0x80 | (scalar & 0x3F));
  } else if (scalar < 0x10000) {
    out += static_cast<char>(0xE0 | (scalar >> 12));
    out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (scalar & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (scalar >> 18));
    out += static_cast<char>(0x80 | ((scalar >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (scalar & 0x3F));
  }
}

// Decodes a character reference at `text[i] == '&'`. Names outside this list
// stay literal text.
bool decodeEntity(std::string_view text, std::size_t &i, std::string &out) {
  static const std::unordered_map<std::string_view, std::uint32_t> names{
      {"amp", '&'},       {"lt", '<'},       {"gt", '>'},
      {"quot", '"'},      {"apos", '\''},    {"nbsp", 0xA0},
      {"copy", 0xA9},     {"reg", 0xAE},     {"trade", 0x2122},
      {"deg", 0xB0},      {"plusmn", 0xB1},  {"micro", 0xB5},
      {"para", 0xB6},     {"sect", 0xA7},    {"middot", 0xB7},
      {"times", 0xD7},    {"divide", 0xF7},  {"euro", 0x20AC},
      {"pound", 0xA3},    {"yen", 0xA5},     {"cent", 0xA2},
      {"laquo", 0xAB},    {"raquo", 0xBB},   {"frac12", 0xBD},
      {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013},
      {"lsquo", 0x2018},  {"rsquo", 0x2019}, {"ldquo", 0x201C},
      {"rdquo", 0x201D},  {"bull", 0x2022},  {"larr", 0x2190},
      {"uarr", 0x2191},   {"rarr", 0x2192},  {"darr", 0x2193},
      {"harr", 0x2194},   {"le", 0x2264},    {"ge", 0x2265},
      {"ne", 0x2260},     {"infin", 0x221E}, {"lbrack", '['},
      {"rbrack", ']'},    {"lpar", '('},     {"rpar", ')'},
      {"ast", '*'},       {"lowbar", '_'},   {"vert", '|'},
      {"num", '#'},       {"grave", '`'},    {"bsol", '\\'},
      {"lcub", '{'},      {"rcub", '}'},
  };
  const auto window = text.substr(i + 1, 12);
  const auto end = window.find(';');
  if (end == std::string_view::npos || end == 0)
    return false;
  const auto name = window.substr(0, end);
  if (name.front() != '#') {
    const auto known = names.find(name);
    if (known == names.end())
      return false;
    appendUtf8(out, known->second);
    i += end + 2;
    return true;
  }
  const bool hexadecimal =
      name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
  const auto digits = name.substr(hexadecimal ? 2 : 1);
  if (digits.empty() || digits.size() > (hexadecimal ? 6U : 7U))
    return false;
  std::uint32_t scalar = 0;
  for (const char c : digits) {
    if (hexadecimal ? !std::isxdigit(static_cast<unsigned char>(c))
                    : !isDigit(c))
      return false;
    const std::uint32_t digit =
        isDigit(c) ? static_cast<std::uint32_t>(c - '0')
                   : static_cast<std::uint32_t>(lower(c) - 'a' + 10);
    scalar = scalar * (hexadecimal ? 16 : 10) + digit;
  }
  appendUtf8(out, scalar);
  i += end + 2;
  return true;
}

std::string unescape(std::string_view text) {
  std::string result;
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '\\' && i + 1 < text.size() && isPunctuation(text[i + 1])) {
      result += text[i + 1];
      i += 2;
    } else if (text[i] != '&' || !decodeEntity(text, i, result)) {
      result += text[i++];
    }
  }
  return result;
}

std::optional<std::string> linkDestination(std::string_view text,
                                           std::size_t &i) {
  const std::size_t begin = i;
  if (i < text.size() && text[i] == '<') {
    for (std::size_t j = i + 1; j < text.size(); ++j) {
      if (text[j] == '\\' && j + 1 < text.size() && isPunctuation(text[j + 1]))
        ++j;
      else if (text[j] == '\n' || text[j] == '<')
        return std::nullopt;
      else if (text[j] == '>') {
        i = j + 1;
        return unescape(text.substr(begin + 1, j - begin - 1));
      }
    }
    return std::nullopt;
  }
  unsigned depth = 0;
  std::size_t j = i;
  for (; j < text.size(); ++j) {
    const char c = text[j];
    if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7F)
      break;
    if (c == '\\' && j + 1 < text.size() && isPunctuation(text[j + 1])) {
      ++j;
    } else if (c == '(') {
      if (++depth > 32)
        return std::nullopt;
    } else if (c == ')') {
      if (depth == 0)
        break;
      --depth;
    }
  }
  if (depth != 0)
    return std::nullopt;
  i = j;
  return unescape(text.substr(begin, j - begin));
}

std::optional<std::string> linkTitle(std::string_view text, std::size_t &i) {
  if (i >= text.size() || (text[i] != '"' && text[i] != '\'' && text[i] != '('))
    return std::nullopt;
  const char close = text[i] == '(' ? ')' : text[i];
  for (std::size_t j = i + 1; j < text.size(); ++j) {
    if (text[j] == '\\' && j + 1 < text.size() && isPunctuation(text[j + 1])) {
      ++j;
    } else if (text[j] == close) {
      auto title = unescape(text.substr(i + 1, j - i - 1));
      i = j + 1;
      return title;
    } else if (text[j] == '(' && close == ')') {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

// Reference labels match without regard to case or the amount of whitespace.
std::string normalizeLabel(std::string_view label) {
  std::string result;
  for (const char c : trim(label)) {
    if (!isSpace(c))
      result += lower(c);
    else if (result.back() != ' ')
      result += ' ';
  }
  return result;
}

constexpr std::size_t labelLimit = 999;

// `[label]` starting at `text[i]`; labels hold no unescaped brackets.
std::optional<std::string_view> linkLabel(std::string_view text,
                                          std::size_t &i) {
  if (i >= text.size() || text[i] != '[')
    return std::nullopt;
  for (std::size_t j = i + 1; j < text.size() && j - i <= labelLimit + 1; ++j) {
    if (text[j] == '\\' && j + 1 < text.size()) {
      ++j;
    } else if (text[j] == '[') {
      return std::nullopt;
    } else if (text[j] == ']') {
      const auto label = text.substr(i + 1, j - i - 1);
      i = j + 1;
      return label;
    }
  }
  return std::nullopt;
}

std::string percentEncode(std::string_view url) {
  static constexpr std::string_view allowed = "-._~:/?#[]@!$&'()*+,;=";
  static constexpr std::string_view digits = "0123456789ABCDEF";
  std::string result;
  for (std::size_t i = 0; i < url.size(); ++i) {
    const char c = url[i];
    const bool escape = c == '%' && i + 2 < url.size() &&
                        std::isxdigit(static_cast<unsigned char>(url[i + 1])) &&
                        std::isxdigit(static_cast<unsigned char>(url[i + 2]));
    if (isLetter(c) || isDigit(c) || escape ||
        allowed.find(c) != std::string_view::npos) {
      result += c;
      continue;
    }
    const auto byte = static_cast<unsigned char>(c);
    result += '%';
    result += digits[byte >> 4];
    result += digits[byte & 0xF];
  }
  return result;
}

std::optional<std::string> externalUrl(std::string_view url) {
  for (const char c : url)
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
      return std::nullopt;
  std::string prefix;
  for (const char c : url.substr(0, 8))
    prefix += lower(c);
  for (const std::string_view scheme : {"https://", "http://", "mailto:"})
    if (prefix.starts_with(scheme) && url.size() > scheme.size())
      return percentEncode(url);
  return std::nullopt;
}

// --- Declaration paths -----------------------------------------------------

struct DeclarationPath {
  std::string path;
  DocLinkKind kind = DocLinkKind::Any;
  // Text without a `kind@` prefix.
  std::string display;
  bool code = false;
  bool disambiguated = false;
  bool dotted = false;
  // Written so that it can only mean a declaration.
  bool explicitPath = false;
};

std::optional<DocLinkKind> disambiguator(std::string_view name) {
  static const std::unordered_map<std::string_view, DocLinkKind> kinds{
      {"type", DocLinkKind::Type},
      {"struct", DocLinkKind::Type},
      {"class", DocLinkKind::Type},
      {"interface", DocLinkKind::Type},
      {"union", DocLinkKind::Type},
      {"enum", DocLinkKind::Type},
      {"concept", DocLinkKind::Concept},
      {"fn", DocLinkKind::Function},
      {"function", DocLinkKind::Function},
      {"method", DocLinkKind::Function},
      {"field", DocLinkKind::Field},
      {"enumerator", DocLinkKind::Field},
      {"const", DocLinkKind::Field},
      {"value", DocLinkKind::Field},
      {"macro", DocLinkKind::Macro},
      {"namespace", DocLinkKind::Namespace},
      {"mod", DocLinkKind::Module},
      {"module", DocLinkKind::Module},
  };
  const auto found = kinds.find(name);
  return found == kinds.end() ? std::nullopt : std::optional(found->second);
}

bool isIdentifier(std::string_view name) {
  return !name.empty() && !isDigit(name.front()) &&
         std::all_of(name.begin(), name.end(), isWord);
}

// The start of a final `operator...` segment.
std::size_t operatorSegment(std::string_view path) {
  const auto separator = path.rfind("::operator");
  const std::size_t start = separator != std::string_view::npos ? separator + 2
                            : path.starts_with("operator")
                                ? 0
                                : std::string_view::npos;
  if (start == std::string_view::npos)
    return start;
  const auto symbol = path.substr(start + 8);
  return !symbol.empty() && !isWord(symbol.front()) ? start
                                                    : std::string_view::npos;
}

std::optional<DeclarationPath> declarationPath(std::string_view written) {
  if (written.size() > labelLimit)
    return std::nullopt;
  DeclarationPath result;
  std::string_view text = trim(written);
  if (text.size() > 2 && text.front() == '`' && text.back() == '`') {
    result.code = true;
    while (text.size() > 2 && text.front() == '`' && text.back() == '`')
      text = text.substr(1, text.size() - 2);
    text = trim(text);
  }
  if (const auto at = text.find('@'); at != std::string_view::npos) {
    const auto kind = disambiguator(text.substr(0, at));
    if (!kind)
      return std::nullopt;
    result.kind = *kind;
    result.disambiguated = true;
    text.remove_prefix(at + 1);
  }
  result.display = text;

  bool suffixed = false;
  std::size_t operatorStart = operatorSegment(text);
  if (text.ends_with("()") && !text.ends_with("operator()")) {
    text.remove_suffix(2);
    suffixed = true;
    if (result.kind == DocLinkKind::Any)
      result.kind = DocLinkKind::Function;
  } else if (text.ends_with('!') && operatorStart == std::string_view::npos) {
    text.remove_suffix(1);
    suffixed = true;
    if (result.kind == DocLinkKind::Any)
      result.kind = DocLinkKind::Macro;
  }

  std::string_view names = text;
  std::string_view symbol;
  if (operatorStart != std::string_view::npos) {
    names = text.substr(0, operatorStart);
    symbol = text.substr(operatorStart);
    if (symbol.size() > 12 ||
        !std::all_of(symbol.begin() + 8, symbol.end(), isPunctuation))
      return std::nullopt;
  }
  unsigned depth = 0;
  for (const char c : names) {
    if (c == '<')
      ++depth;
    else if (c == '>' && depth == 0)
      return std::nullopt;
    else if (c == '>')
      --depth;
    else if (depth == 0)
      result.path += c;
  }
  if (depth != 0)
    return std::nullopt;

  std::string_view rest = result.path;
  if (rest.starts_with("::"))
    rest.remove_prefix(2);
  if (rest.find("::") == std::string_view::npos && symbol.empty() &&
      rest.find('.') != std::string_view::npos) {
    if ((result.disambiguated && result.kind != DocLinkKind::Module) ||
        suffixed)
      return std::nullopt;
    for (;;) {
      const auto dot = rest.find('.');
      if (!isIdentifier(rest.substr(0, dot)))
        return std::nullopt;
      if (dot == std::string_view::npos)
        break;
      rest.remove_prefix(dot + 1);
    }
    result.dotted = true;
    result.kind = DocLinkKind::Module;
    result.explicitPath = result.disambiguated;
    return result;
  }
  while (!rest.empty()) {
    const auto separator = rest.find("::");
    auto name = rest.substr(0, separator);
    const bool last = separator == std::string_view::npos;
    if (last && name.starts_with('~'))
      name.remove_prefix(1);
    if (!isIdentifier(name))
      return std::nullopt;
    if (last)
      break;
    rest.remove_prefix(separator + 2);
    if (rest.empty() && symbol.empty())
      return std::nullopt;
  }
  result.path += symbol;
  if (result.path.empty() || result.path == "::")
    return std::nullopt;
  result.explicitPath = result.code || result.disambiguated || suffixed ||
                        result.path.find("::") != std::string::npos;
  return result;
}

// Names that usually have no page in a package's own documentation.
bool isLanguageName(const std::string &path) {
  return path.starts_with("std::") || path.starts_with("::std::") ||
         keywords.contains(path);
}

// --- Blocks ----------------------------------------------------------------

struct Line {
  std::string_view text;
  std::size_t number = 1;
};

struct Block {
  enum class Kind { Paragraph, Heading, Code, Quote, List, Item, Rule, Table };
  Kind kind = Kind::Paragraph;
  std::string text;
  std::size_t line = 1;
  unsigned level = 0;
  std::string info;
  std::string id;
  std::vector<Block> children;
  bool afterBlank = false;
  bool ordered = false;
  bool loose = false;
  std::string start;
  // For tables. Rows are numbered from the header; the delimiter row between
  // the header and the body has no entry here.
  std::vector<std::string_view> alignment;
  std::vector<std::vector<std::string>> rows;
};

struct Reference {
  std::string destination;
  std::string title;
};

struct ListMarker {
  char type = 0;
  std::string_view number;
  std::size_t content = 0;
  bool empty = false;
};

struct Fence {
  char character = 0;
  std::size_t length = 0;
};

std::size_t indentation(std::string_view line) {
  return std::min(line.find_first_not_of(' '), line.size());
}

bool isBlank(std::string_view line) { return trim(line).empty(); }

bool isRule(std::string_view line) {
  if (indentation(line) >= 4)
    return false;
  char character = 0;
  std::size_t count = 0;
  for (const char c : line) {
    if (c == ' ' || c == '\t')
      continue;
    if ((c != '-' && c != '*' && c != '_') || (character && c != character))
      return false;
    character = c;
    ++count;
  }
  return count >= 3;
}

unsigned headingLevel(std::string_view line) {
  const std::size_t indent = indentation(line);
  if (indent >= 4)
    return 0;
  line.remove_prefix(indent);
  const std::size_t level = std::min(line.find_first_not_of('#'), line.size());
  return level >= 1 && level <= 6 &&
                 (level == line.size() || isSpace(line[level]))
             ? static_cast<unsigned>(level)
             : 0;
}

std::optional<Fence> openingFence(std::string_view line) {
  const std::size_t indent = indentation(line);
  if (indent >= 4 || indent == line.size() ||
      (line[indent] != '`' && line[indent] != '~'))
    return std::nullopt;
  line.remove_prefix(indent);
  const char character = line.front();
  const std::size_t length =
      std::min(line.find_first_not_of(character), line.size());
  if (length < 3 ||
      (character == '`' && line.find('`', length) != std::string_view::npos))
    return std::nullopt;
  return Fence{character, length};
}

bool closesFence(std::string_view line, const Fence &fence) {
  if (indentation(line) >= 4)
    return false;
  line = trim(line);
  return line.size() >= fence.length &&
         line.find_first_not_of(fence.character) == std::string_view::npos;
}

bool isQuote(std::string_view line) {
  const std::size_t indent = indentation(line);
  return indent < 4 && indent < line.size() && line[indent] == '>';
}

std::optional<ListMarker> listMarker(std::string_view line) {
  const std::size_t indent = indentation(line);
  if (indent >= 4 || indent == line.size() || isRule(line))
    return std::nullopt;
  std::size_t end = indent;
  ListMarker result;
  if (line[end] == '-' || line[end] == '*' || line[end] == '+') {
    result.type = line[end++];
  } else {
    while (end < line.size() && isDigit(line[end]) && end - indent < 9)
      ++end;
    if (end == indent || end == line.size() ||
        (line[end] != '.' && line[end] != ')'))
      return std::nullopt;
    result.number = line.substr(indent, end - indent);
    result.type = line[end++];
  }
  if (end < line.size() && !isSpace(line[end]))
    return std::nullopt;
  result.empty = isBlank(line.substr(end));
  const std::size_t padding =
      std::min(line.find_first_not_of(' ', end), line.size()) - end;
  result.content = end + (result.empty || padding > 4 ? 1 : padding);
  return result;
}

// Whether `line` ends an open paragraph by starting another block.
bool interruptsParagraph(std::string_view line) {
  if (isQuote(line) || headingLevel(line) != 0 || isRule(line) ||
      openingFence(line))
    return true;
  const auto marker = listMarker(line);
  return marker && !marker->empty &&
         (marker->number.empty() || marker->number == "1");
}

std::vector<std::string> tableCells(std::string_view line) {
  line = trim(line);
  if (line.starts_with('|'))
    line.remove_prefix(1);
  std::vector<std::string> cells(1);
  for (std::size_t i = 0; i < line.size(); ++i) {
    if (line[i] == '\\' && i + 1 < line.size()) {
      if (line[i + 1] != '|')
        cells.back() += '\\';
      cells.back() += line[++i];
    } else if (line[i] != '|') {
      cells.back() += line[i];
    } else if (i + 1 < line.size()) {
      cells.emplace_back();
    }
  }
  for (std::string &cell : cells)
    cell = std::string(trim(cell));
  return cells;
}

std::optional<std::vector<std::string_view>>
tableAlignment(std::string_view header, std::string_view delimiter) {
  if (header.find('|') == std::string_view::npos ||
      delimiter.find('|') == std::string_view::npos ||
      delimiter.find('-') == std::string_view::npos ||
      delimiter.find_first_not_of("|-: \t") != std::string_view::npos ||
      indentation(delimiter) >= 4)
    return std::nullopt;
  std::vector<std::string_view> result;
  for (const std::string &cell : tableCells(delimiter)) {
    const bool left = cell.starts_with(':');
    const bool right = cell.ends_with(':');
    const auto dashes = std::string_view(cell).substr(
        left, cell.size() - std::min<std::size_t>(cell.size(), left + right));
    if (dashes.empty() ||
        dashes.find_first_not_of('-') != std::string_view::npos)
      return std::nullopt;
    result.push_back(left && right ? "center"
                     : left        ? "left"
                     : right       ? "right"
                                   : "");
  }
  if (tableCells(header).size() != result.size())
    return std::nullopt;
  return result;
}

// Tracks whether the last line inside a container left a paragraph open, which
// a following unmarked line may continue.
class LazyState {
public:
  void add(std::string_view line) {
    if (fence) {
      if (closesFence(line, *fence))
        fence.reset();
      return;
    }
    bool nested = false;
    for (unsigned depth = 0; depth < 16; ++depth) {
      if (isQuote(line)) {
        line.remove_prefix(line.find('>') + 1);
        if (line.starts_with(' '))
          line.remove_prefix(1);
      } else if (const auto marker = listMarker(line)) {
        line.remove_prefix(std::min(marker->content, line.size()));
      } else {
        break;
      }
      nested = true;
    }
    fence = openingFence(line);
    paragraph = !fence && !isBlank(line) && headingLevel(line) == 0 &&
                !isRule(line) &&
                (indentation(line) < 4 || (paragraph && !nested));
  }

  [[nodiscard]] bool accepts(std::string_view line) const {
    return paragraph && !fence && !isBlank(line) &&
           !interruptsParagraph(line) && !listMarker(line);
  }

private:
  std::optional<Fence> fence;
  bool paragraph = false;
};

class BlockParser {
public:
  using References = std::unordered_map<std::string, Reference>;

  static std::vector<Block> parse(std::string_view markdown,
                                  References &references) {
    BlockParser parser(references);
    std::vector<Line> lines;
    for (std::size_t number = 1; !markdown.empty(); ++number) {
      const auto end = std::min(markdown.find('\n'), markdown.size());
      auto text = markdown.substr(0, end);
      if (text.ends_with('\r'))
        text.remove_suffix(1);
      lines.push_back({parser.expandTabs(text, 0), number});
      markdown.remove_prefix(std::min(end + 1, markdown.size()));
    }
    // `///text` and `///   text` blocks have a common margin, not code.
    std::size_t margin = std::string_view::npos;
    for (const Line &line : lines)
      if (!isBlank(line.text))
        margin = std::min(margin, indentation(line.text));
    for (Line &line : lines)
      line.text.remove_prefix(std::min(margin, line.text.size()));
    return parser.blocks(lines, 0);
  }

private:
  // Containers nested deeper than this are read as text, which bounds both
  // recursion and rescanning.
  static constexpr unsigned depthLimit = 16;

  explicit BlockParser(References &references) : references(references) {}

  // Replaces tabs in the indentation by the spaces they stand for.
  std::string_view expandTabs(std::string_view line, std::size_t column) {
    const auto content = std::min(line.find_first_not_of(" \t"), line.size());
    if (line.substr(0, content).find('\t') == std::string_view::npos)
      return line;
    std::string expanded;
    for (const char c : line.substr(0, content)) {
      const std::size_t width =
          c == '\t' ? 4 - (column + expanded.size()) % 4 : 1;
      expanded.append(width, ' ');
    }
    expanded += line.substr(content);
    return storage.emplace_back(std::move(expanded));
  }

  std::vector<Block> blocks(const std::vector<Line> &lines, unsigned depth) {
    std::vector<Block> result;
    bool afterBlank = false;
    for (std::size_t i = 0; i < lines.size();) {
      const std::string_view line = lines[i].text;
      if (isBlank(line)) {
        afterBlank = true;
        ++i;
        continue;
      }
      Block block;
      block.line = lines[i].number;
      block.afterBlank = afterBlank;
      if (indentation(line) >= 4) {
        indentedCode(lines, i, block);
      } else if (const auto fence = openingFence(line)) {
        fencedCode(lines, i, *fence, block);
      } else if (const unsigned level = headingLevel(line)) {
        heading(line, level, block);
        ++i;
      } else if (isRule(line)) {
        block.kind = Block::Kind::Rule;
        ++i;
      } else if (depth < depthLimit && isQuote(line)) {
        quote(lines, i, depth, block);
      } else if (depth < depthLimit && listMarker(line)) {
        list(lines, i, depth, block);
      } else if (i + 1 < lines.size() && table(lines, i, block)) {
        // Consumed.
      } else {
        paragraph(lines, i, block);
        if (block.kind == Block::Kind::Paragraph) {
          removeDefinitions(block);
          if (block.text.empty())
            continue;
        }
      }
      afterBlank = false;
      result.push_back(std::move(block));
    }
    return result;
  }

  static void indentedCode(const std::vector<Line> &lines, std::size_t &i,
                           Block &block) {
    block.kind = Block::Kind::Code;
    std::size_t end = i;
    for (std::size_t j = i; j < lines.size(); ++j) {
      if (isBlank(lines[j].text))
        continue;
      if (indentation(lines[j].text) < 4)
        break;
      end = j + 1;
    }
    for (; i < end; ++i) {
      const auto text = lines[i].text;
      block.text += text.substr(std::min<std::size_t>(4, indentation(text)));
      block.text += '\n';
    }
  }

  static void fencedCode(const std::vector<Line> &lines, std::size_t &i,
                         const Fence &fence, Block &block) {
    block.kind = Block::Kind::Code;
    const std::size_t indent = indentation(lines[i].text);
    block.info = unescape(trim(lines[i].text.substr(indent + fence.length)));
    for (++i; i < lines.size(); ++i) {
      const auto text = lines[i].text;
      if (closesFence(text, fence)) {
        ++i;
        break;
      }
      block.text += text.substr(std::min(indent, indentation(text)));
      block.text += '\n';
    }
  }

  static void heading(std::string_view line, unsigned level, Block &block) {
    block.kind = Block::Kind::Heading;
    block.level = level;
    line = trim(trim(line).substr(level));
    // A closing `##` counts only after a space.
    const auto last = line.find_last_not_of('#');
    if (last == std::string_view::npos)
      line = {};
    else if (last + 1 < line.size() && isSpace(line[last]))
      line = trim(line.substr(0, last));
    block.text = line;
  }

  void quote(const std::vector<Line> &lines, std::size_t &i, unsigned depth,
             Block &block) {
    block.kind = Block::Kind::Quote;
    std::vector<Line> inner;
    LazyState lazy;
    for (; i < lines.size(); ++i) {
      auto text = lines[i].text;
      if (isQuote(text)) {
        const std::size_t marker = text.find('>') + 1;
        text = expandTabs(text.substr(marker), marker);
        if (text.starts_with(' '))
          text.remove_prefix(1);
        lazy.add(text);
      } else if (!lazy.accepts(text)) {
        break;
      } else {
        text.remove_prefix(indentation(text));
      }
      inner.push_back({text, lines[i].number});
    }
    block.children = blocks(inner, depth + 1);
  }

  void list(const std::vector<Line> &lines, std::size_t &i, unsigned depth,
            Block &block) {
    block.kind = Block::Kind::List;
    const auto first = listMarker(lines[i].text);
    block.ordered = !first->number.empty();
    block.start = first->number;
    bool blankBefore = false;
    while (i < lines.size()) {
      const std::string_view expanded = expandMarker(lines[i].text);
      const auto marker = listMarker(expanded);
      if (!marker || marker->type != first->type ||
          marker->number.empty() == block.ordered)
        break;
      block.loose = block.loose || blankBefore;

      Block item;
      item.kind = Block::Kind::Item;
      item.line = lines[i].number;
      std::vector<Line> inner{
          {expanded.substr(std::min(marker->content, expanded.size())),
           lines[i].number}};
      LazyState lazy;
      lazy.add(inner.front().text);
      std::size_t next = i + 1;
      for (; next < lines.size(); ++next) {
        auto text = lines[next].text;
        if (isBlank(text)) {
          if (marker->empty && inner.size() == 1)
            break;
          text = {};
          lazy.add(text);
        } else if (indentation(text) >= marker->content) {
          text.remove_prefix(marker->content);
          lazy.add(text);
        } else if (lazy.accepts(text)) {
          text.remove_prefix(indentation(text));
        } else {
          break;
        }
        inner.push_back({text, lines[next].number});
      }
      while (next < lines.size() && isBlank(lines[next].text))
        ++next;
      blankBefore = isBlank(lines[next - 1].text);
      i = next;
      item.children = blocks(inner, depth + 1);
      for (std::size_t child = 1; child < item.children.size(); ++child)
        block.loose = block.loose || item.children[child].afterBlank;
      block.children.push_back(std::move(item));
    }
  }

  // Expands tabs between a list marker and its content.
  std::string_view expandMarker(std::string_view line) {
    const auto marker = listMarker(line);
    if (!marker || line.find('\t') == std::string_view::npos)
      return line;
    const std::size_t end = marker->number.empty()
                                ? indentation(line) + 1
                                : indentation(line) + marker->number.size() + 1;
    const auto rest = expandTabs(line.substr(end), end);
    return storage.emplace_back(std::string(line.substr(0, end)) +
                                std::string(rest));
  }

  static bool table(const std::vector<Line> &lines, std::size_t &i,
                    Block &block) {
    auto alignment = tableAlignment(lines[i].text, lines[i + 1].text);
    if (!alignment)
      return false;
    block.kind = Block::Kind::Table;
    block.alignment = std::move(*alignment);
    block.rows.push_back(tableCells(lines[i].text));
    for (i += 2; i < lines.size() && !isBlank(lines[i].text) &&
                 !interruptsParagraph(lines[i].text);
         ++i) {
      auto cells = tableCells(lines[i].text);
      // Missing cells stay missing: padding them could square the output.
      if (cells.size() > block.alignment.size())
        cells.resize(block.alignment.size());
      block.rows.push_back(std::move(cells));
    }
    return true;
  }

  static void paragraph(const std::vector<Line> &lines, std::size_t &i,
                        Block &block) {
    for (; i < lines.size(); ++i) {
      const auto text = lines[i].text;
      if (!block.text.empty()) {
        const auto underline = trim(text);
        if (!underline.empty() && indentation(text) < 4 &&
            (underline.find_first_not_of('=') == std::string_view::npos ||
             underline.find_first_not_of('-') == std::string_view::npos)) {
          block.kind = Block::Kind::Heading;
          block.level = underline.front() == '=' ? 1 : 2;
          ++i;
          break;
        }
        if (isBlank(text) || interruptsParagraph(text))
          break;
        block.text += '\n';
      }
      block.text += text.substr(indentation(text));
    }
    while (!block.text.empty() && isSpace(block.text.back()))
      block.text.pop_back();
  }

  void removeDefinitions(Block &block) {
    std::string_view text = block.text;
    while (text.starts_with('[') && !text.starts_with("[^")) {
      const auto end = std::min(text.find('\n'), text.size());
      const auto line = text.substr(0, end);
      std::size_t i = 0;
      const auto label = linkLabel(line, i);
      if (!label || isBlank(*label) || i >= line.size() || line[i] != ':')
        break;
      const auto skip = [&] {
        const std::size_t before = i;
        while (i < line.size() && isSpace(line[i]))
          ++i;
        return i != before;
      };
      ++i;
      skip();
      const std::size_t begin = i;
      auto destination = linkDestination(line, i);
      if (!destination || i == begin)
        break;
      Reference reference{std::move(*destination), {}};
      const bool separated = skip();
      if (i < line.size()) {
        auto title = separated ? linkTitle(line, i) : std::nullopt;
        skip();
        if (!title || i < line.size())
          break;
        reference.title = std::move(*title);
      }
      references.try_emplace(normalizeLabel(*label), std::move(reference));
      text.remove_prefix(std::min(end + 1, text.size()));
      ++block.line;
    }
    block.text = std::string(text);
  }

  References &references;
  std::deque<std::string> storage;
};

// --- Inlines ---------------------------------------------------------------

struct RenderContext {
  const DocMarkdownOptions &options;
  BlockParser::References references;
  // Heading ids of this text, without the prefix.
  std::unordered_set<std::string> headingIds;
  std::vector<DocLinkProblem> *problems = nullptr;
};

enum class InlineMode { Html, HtmlWithoutLinks, Text };

// CommonMark's delimiter-stack algorithm. Each piece of output is a node, so
// links and emphasis found later only edit the nodes at their two ends.
class InlineRenderer {
public:
  InlineRenderer(const RenderContext &context, std::string_view text,
                 std::size_t firstLine, InlineMode mode)
      : context(context), text(text), mode(mode), line(firstLine) {}

  std::string render() {
    findCodeRuns();
    while (position < text.size())
      step();
    processEmphasis(-1);
    std::string result;
    for (const Node &node : nodes) {
      result += node.closes;
      result += node.text;
      result.append(node.count, node.marker);
      for (auto tag = node.opens.rbegin(); tag != node.opens.rend(); ++tag)
        if (mode != InlineMode::Text) {
          result += '<';
          result += *tag;
          result += '>';
        }
    }
    return result;
  }

private:
  struct Node {
    std::string text;
    // Delimiter characters not yet used for emphasis.
    char marker = 0;
    std::size_t count = 0;
    std::string closes;
    std::vector<std::string_view> opens;
  };
  struct Delimiter {
    std::size_t node;
    std::size_t length;
    bool canOpen;
    bool canClose;
    int previous;
    int next;
  };
  struct Bracket {
    std::size_t node;
    std::size_t content;
    int delimiter;
    bool image;
    // Holds another `[`, so its text is not a label.
    bool nested;
    // `name[` or `][`: indexing, not a reference.
    bool subscript;
  };
  struct Link {
    std::string href;
    std::string title;
  };
  enum class Outcome { None, TextOnly, Link };

  void append(std::string_view value) {
    if (nodes.empty() || !plainNode) {
      nodes.emplace_back();
      plainNode = true;
    }
    if (mode == InlineMode::Text)
      nodes.back().text += value;
    else
      appendEscaped(nodes.back().text, value);
  }

  std::size_t addNode(std::string value) {
    nodes.emplace_back();
    nodes.back().text = std::move(value);
    plainNode = false;
    return nodes.size() - 1;
  }

  void findCodeRuns() {
    for (std::size_t i = text.find('`'); i != std::string_view::npos;) {
      const auto end = std::min(text.find_first_not_of('`', i), text.size());
      codeRuns[end - i].push_back(i);
      i = text.find('`', end);
    }
  }

  void step() {
    const char c = text[position];
    switch (c) {
    case '\\':
      if (position + 1 < text.size() && text[position + 1] == '\n') {
        ++position;
        lineBreak(true);
      } else if (position + 1 < text.size() &&
                 isPunctuation(text[position + 1])) {
        append(text.substr(position + 1, 1));
        position += 2;
      } else {
        append("\\");
        ++position;
      }
      return;
    case '\n':
      lineBreak(false);
      return;
    case '`':
      codeSpan();
      return;
    case '*':
    case '_':
    case '~':
      delimiterRun(c);
      return;
    case '!':
      if (position + 1 < text.size() && text[position + 1] == '[') {
        openBracket(true);
        return;
      }
      break;
    case '[':
      openBracket(false);
      return;
    case ']':
      closeBracket();
      return;
    case '<':
      if (autolink())
        return;
      break;
    case '&': {
      std::string decoded;
      if (decodeEntity(text, position, decoded)) {
        append(decoded);
        return;
      }
      break;
    }
    default: {
      const auto end =
          std::min(text.find_first_of("\\\n`*_~![]<&", position), text.size());
      append(text.substr(position, end - position));
      position = end;
      return;
    }
    }
    append(text.substr(position, 1));
    ++position;
  }

  void lineBreak(bool hard) {
    std::size_t spaces = 0;
    while (!hard && spaces < position && text[position - spaces - 1] == ' ')
      ++spaces;
    if (plainNode && !nodes.empty()) {
      auto &tail = nodes.back().text;
      tail.resize(tail.size() - std::min(spaces, tail.size()));
    }
    hard = hard || spaces >= 2;
    if (mode == InlineMode::Text) {
      append(" ");
    } else {
      if (hard)
        addNode("<br>");
      append("\n");
    }
    ++position;
    while (position < text.size() && text[position] == ' ')
      ++position;
  }

  void codeSpan() {
    const auto begin =
        std::min(text.find_first_not_of('`', position), text.size());
    const std::size_t length = begin - position;
    const auto runs = codeRuns.find(length);
    if (runs != codeRuns.end()) {
      const auto close =
          std::lower_bound(runs->second.begin(), runs->second.end(), begin);
      if (close != runs->second.end()) {
        std::string content(text.substr(begin, *close - begin));
        std::replace(content.begin(), content.end(), '\n', ' ');
        if (content.size() > 2 && content.front() == ' ' &&
            content.back() == ' ' && !isBlank(content))
          content = content.substr(1, content.size() - 2);
        if (mode == InlineMode::Text) {
          append(content);
        } else {
          std::string html = "<code>";
          appendCode(html, content);
          addNode(html + "</code>");
        }
        position = *close + length;
        return;
      }
    }
    append(text.substr(position, length));
    position = begin;
  }

  // Whitespace and punctuation beside a delimiter run, including the common
  // non-ASCII cases: no-break and typographic spaces, dashes and quotes.
  enum class Side { Space, Punctuation, Other };
  [[nodiscard]] Side sideBefore(std::size_t index) const {
    if (index == 0 || isSpace(text[index - 1]))
      return Side::Space;
    if (isPunctuation(text[index - 1]))
      return Side::Punctuation;
    if (index >= 3 && static_cast<unsigned char>(text[index - 3]) == 0xE2)
      return generalPunctuation(index - 3);
    return index >= 2 && text.substr(index - 2, 2) == "\xC2\xA0" ? Side::Space
                                                                 : Side::Other;
  }
  [[nodiscard]] Side sideAfter(std::size_t index) const {
    if (index >= text.size() || isSpace(text[index]))
      return Side::Space;
    if (isPunctuation(text[index]))
      return Side::Punctuation;
    if (static_cast<unsigned char>(text[index]) == 0xE2)
      return generalPunctuation(index);
    return text.substr(index, 2) == "\xC2\xA0" ? Side::Space : Side::Other;
  }
  [[nodiscard]] Side generalPunctuation(std::size_t index) const {
    if (index + 2 >= text.size() || text[index + 1] != '\x80')
      return Side::Other;
    return static_cast<unsigned char>(text[index + 2]) <= 0x8A
               ? Side::Space
               : Side::Punctuation;
  }

  void delimiterRun(char marker) {
    const auto end =
        std::min(text.find_first_not_of(marker, position), text.size());
    const std::size_t length = end - position;
    if (marker == '~' && length != 2) {
      append(text.substr(position, length));
      position = end;
      return;
    }
    const Side before = sideBefore(position);
    const Side after = sideAfter(end);
    const bool left = after != Side::Space &&
                      (after != Side::Punctuation || before != Side::Other);
    const bool right = before != Side::Space &&
                       (before != Side::Punctuation || after != Side::Other);
    const bool word = marker == '_';
    const std::size_t node = addNode({});
    nodes[node].marker = marker;
    nodes[node].count = length;
    const int index = static_cast<int>(delimiters.size());
    delimiters.push_back(
        {.node = node,
         .length = length,
         .canOpen = left && (!word || !right || before == Side::Punctuation),
         .canClose = right && (!word || !left || after == Side::Punctuation),
         .previous = lastDelimiter,
         .next = -1});
    if (lastDelimiter >= 0)
      delimiters[static_cast<std::size_t>(lastDelimiter)].next = index;
    lastDelimiter = index;
    position = end;
  }

  Delimiter &delimiter(int index) {
    return delimiters[static_cast<std::size_t>(index)];
  }

  void removeDelimiter(int index) {
    const auto [previous, next] =
        std::pair{delimiter(index).previous, delimiter(index).next};
    if (previous >= 0)
      delimiter(previous).next = next;
    if (next >= 0)
      delimiter(next).previous = previous;
    else
      lastDelimiter = previous;
  }

  // Pairs the delimiters after `bottom` and removes them all.
  void processEmphasis(int bottom) {
    // For each kind of closer, no opener at or below this index matches.
    std::array<int, 18> floor;
    floor.fill(bottom);
    int closer = lastDelimiter;
    while (closer > bottom && delimiter(closer).previous > bottom)
      closer = delimiter(closer).previous;
    if (closer <= bottom)
      closer = -1;
    while (closer >= 0) {
      if (!delimiter(closer).canClose) {
        closer = delimiter(closer).next;
        continue;
      }
      Node &closing = nodes[delimiter(closer).node];
      const std::size_t kind = closing.marker == '*'   ? 0
                               : closing.marker == '_' ? 1
                                                       : 2;
      int &limit = floor[kind * 6 + (delimiter(closer).canOpen ? 3 : 0) +
                         delimiter(closer).length % 3];
      int opener = delimiter(closer).previous;
      while (opener > limit && !pairs(opener, closer))
        opener = delimiter(opener).previous;
      if (opener <= limit) {
        limit = delimiter(closer).previous;
        const int next = delimiter(closer).next;
        if (!delimiter(closer).canOpen)
          removeDelimiter(closer);
        closer = next;
        continue;
      }
      Node &opening = nodes[delimiter(opener).node];
      const bool strong = opening.count >= 2 && closing.count >= 2;
      const std::string_view tag = kind == 2 ? "del" : strong ? "strong" : "em";
      opening.opens.push_back(tag);
      if (mode != InlineMode::Text) {
        closing.closes += "</";
        closing.closes += tag;
        closing.closes += '>';
      }
      opening.count -= strong ? 2 : 1;
      closing.count -= strong ? 2 : 1;
      while (delimiter(closer).previous != opener)
        removeDelimiter(delimiter(closer).previous);
      if (opening.count == 0)
        removeDelimiter(opener);
      if (closing.count == 0) {
        const int next = delimiter(closer).next;
        removeDelimiter(closer);
        closer = next;
      }
    }
    while (lastDelimiter > bottom)
      removeDelimiter(lastDelimiter);
  }

  [[nodiscard]] bool pairs(int openerIndex, int closerIndex) {
    const Delimiter &opener = delimiter(openerIndex);
    const Delimiter &closer = delimiter(closerIndex);
    if (!opener.canOpen ||
        nodes[opener.node].marker != nodes[closer.node].marker)
      return false;
    return nodes[opener.node].marker == '~' ||
           !(opener.canClose || closer.canOpen) ||
           (opener.length + closer.length) % 3 != 0 ||
           (opener.length % 3 == 0 && closer.length % 3 == 0);
  }

  void openBracket(bool image) {
    if (!brackets.empty())
      brackets.back().nested = true;
    const bool subscript = position > 0 && (isWord(text[position - 1]) ||
                                            text[position - 1] == ']');
    position += image ? 2 : 1;
    const std::size_t node = addNode(image ? "![" : "[");
    brackets.push_back(
        {node, position, lastDelimiter, image, false, subscript});
  }

  void closeBracket() {
    const std::size_t close = position++;
    if (brackets.empty()) {
      append("]");
      return;
    }
    const Bracket bracket = brackets.back();
    brackets.pop_back();
    const bool insideLink = !bracket.image && brackets.size() < linkedBelow;
    linkedBelow = std::min(linkedBelow, brackets.size());
    Link link;
    std::string replacement;
    const Outcome outcome =
        insideLink ? Outcome::None : target(bracket, close, link, replacement);
    if (outcome == Outcome::None) {
      append("]");
      return;
    }
    processEmphasis(bracket.delimiter);
    if (!replacement.empty()) {
      nodes.resize(bracket.node + 1);
      plainNode = false;
      append(replacement);
    }
    nodes[bracket.node].text.clear();
    if (outcome == Outcome::TextOnly || mode != InlineMode::Html)
      return;
    if (!bracket.image)
      unwrapLinks(bracket.node);
    wrapLink(bracket.node, link, bracket.image);
    if (!bracket.image)
      linkedBelow = brackets.size();
  }

  void wrapLink(std::size_t open, const Link &link, bool replaceable) {
    std::string &html = nodes[open].text;
    html = "<a href=\"";
    appendEscaped(html, link.href);
    if (!link.title.empty()) {
      html += "\" title=\"";
      appendEscaped(html, link.title);
    }
    html += "\">";
    const std::size_t close = addNode("</a>");
    if (replaceable)
      innerLinks.emplace_back(open, close);
  }

  // Links cannot nest: an image or autolink inside a link gives way to it.
  void unwrapLinks(std::size_t from) {
    while (!innerLinks.empty() && innerLinks.back().first > from) {
      nodes[innerLinks.back().first].text.clear();
      nodes[innerLinks.back().second].text.clear();
      innerLinks.pop_back();
    }
  }

  Outcome target(const Bracket &bracket, std::size_t close, Link &link,
                 std::string &replacement) {
    if (inlineTarget(link))
      return destination(link.href, bracket.image, close, link);

    std::size_t next = position;
    auto label = linkLabel(text, next);
    const bool full = label && !isBlank(*label);
    if (!full) {
      if (bracket.nested || close - bracket.content > labelLimit)
        return Outcome::None;
      if (!label)
        next = position;
      label = text.substr(bracket.content, close - bracket.content);
      if (isBlank(*label))
        return Outcome::None;
    }
    if (const auto found = context.references.find(normalizeLabel(*label));
        found != context.references.end()) {
      position = next;
      link.title = found->second.title;
      return destination(found->second.destination, bracket.image, close, link);
    }
    if (bracket.image)
      return Outcome::None;
    const auto path = declarationPath(*label);
    if (!path || (bracket.subscript && !path->explicitPath))
      return Outcome::None;
    const Outcome outcome = declaration(*path, close, path->explicitPath, link);
    if (outcome != Outcome::None) {
      position = next;
      if (!full && path->disambiguated && outcome == Outcome::Link)
        replacement = path->display;
    }
    return outcome;
  }

  // `(destination "title")` after a closing bracket.
  bool inlineTarget(Link &link) {
    if (position >= text.size() || text[position] != '(')
      return false;
    std::size_t i = position + 1;
    const auto skip = [&] {
      const std::size_t before = i;
      while (i < text.size() && isSpace(text[i]))
        ++i;
      return i != before;
    };
    skip();
    auto destination = linkDestination(text, i);
    if (!destination)
      return false;
    std::string title;
    if (skip() && i < text.size() && text[i] != ')') {
      auto written = linkTitle(text, i);
      if (!written)
        return false;
      title = std::move(*written);
      skip();
    }
    if (i >= text.size() || text[i] != ')')
      return false;
    position = i + 1;
    link = {std::move(*destination), std::move(title)};
    return true;
  }

  Outcome destination(const std::string &written, bool image, std::size_t close,
                      Link &link) {
    if (auto url = externalUrl(written)) {
      link.href = std::move(*url);
      return Outcome::Link;
    }
    if (image)
      return Outcome::TextOnly;
    const auto hash = written.find('#');
    const std::string fragment =
        hash == std::string::npos ? "" : written.substr(hash + 1);
    if (hash == 0) {
      if (fragment.empty() || (context.options.resolveFile &&
                               !context.headingIds.contains(fragment)))
        return Outcome::TextOnly;
      link.href = "#" + percentEncode(context.headingIds.contains(fragment)
                                          ? context.options.idPrefix + fragment
                                          : fragment);
      return Outcome::Link;
    }
    const auto path = declarationPath(written.substr(0, hash));
    if (context.options.resolveFile &&
        (!path || (!path->disambiguated &&
                   path->path.find("::") == std::string::npos))) {
      link.href = context.options.resolveFile(written);
      return link.href.empty() ? Outcome::TextOnly : Outcome::Link;
    }
    if (!path)
      return Outcome::TextOnly;
    // `[text](guide.html)` is a file, not a missing module.
    if (declaration(*path, close, !path->dotted || path->disambiguated, link) !=
        Outcome::Link)
      return Outcome::TextOnly;
    if (!fragment.empty() && link.href.find('#') == std::string::npos)
      link.href += "#" + percentEncode(fragment);
    return Outcome::Link;
  }

  Outcome declaration(const DeclarationPath &path, std::size_t close,
                      bool report, Link &link) {
    DocLinkResult result;
    if (context.options.resolve)
      result = context.options.resolve({path.path, path.kind});
    if (result.status == DocLinkResult::Status::Resolved) {
      link.href = std::move(result.target.href);
      if (link.title.empty())
        link.title = std::move(result.target.title);
      return link.href.empty() ? Outcome::TextOnly : Outcome::Link;
    }
    if (isLanguageName(path.path))
      return path.explicitPath ? Outcome::TextOnly : Outcome::None;
    if (report && context.options.resolve && context.problems != nullptr)
      context.problems->push_back({path.display, lineAt(close), result.status,
                                   std::move(result.candidates)});
    return Outcome::None;
  }

  // Positions arrive in ascending order.
  std::size_t lineAt(std::size_t offset) {
    for (; lineOffset < offset; ++lineOffset)
      line += text[lineOffset] == '\n';
    return line;
  }

  bool autolink() {
    std::size_t end = position + 1;
    while (end < text.size() && text[end] != '>' && text[end] != '<' &&
           static_cast<unsigned char>(text[end]) > 0x20)
      ++end;
    if (end >= text.size() || text[end] != '>')
      return false;
    const auto address = text.substr(position + 1, end - position - 1);
    auto url = externalUrl(address);
    if (!url) {
      const auto at = address.find('@');
      const auto part = [](std::string_view value, std::string_view extra) {
        return !value.empty() &&
               std::all_of(value.begin(), value.end(), [&](char c) {
                 return isLetter(c) || isDigit(c) ||
                        extra.find(c) != std::string_view::npos;
               });
      };
      if (at == std::string_view::npos ||
          !part(address.substr(0, at), ".!#$%&'*+/=?^_`{|}~-") ||
          !part(address.substr(at + 1), ".-"))
        return false;
      url = "mailto:" + percentEncode(address);
    }
    if (mode == InlineMode::Html) {
      const std::size_t open = addNode({});
      append(address);
      wrapLink(open, {std::move(*url), {}}, true);
    } else {
      append(address);
    }
    position = end + 1;
    return true;
  }

  const RenderContext &context;
  std::string_view text;
  InlineMode mode;
  std::size_t position = 0;
  std::vector<Node> nodes;
  // The last node is literal text that may grow.
  bool plainNode = false;
  std::unordered_map<std::size_t, std::vector<std::size_t>> codeRuns;
  std::vector<Delimiter> delimiters;
  int lastDelimiter = -1;
  std::vector<Bracket> brackets;
  // Open brackets below this count contain a link already.
  std::size_t linkedBelow = 0;
  std::vector<std::pair<std::size_t, std::size_t>> innerLinks;
  std::size_t line;
  std::size_t lineOffset = 0;
};

// --- Documents -------------------------------------------------------------

std::string slug(std::string_view text) {
  const bool unicode = !source_text::firstInvalidUtf8(text);
  std::string result;
  for (const char c : trim(text)) {
    if (isWord(c) || c == '-' ||
        (unicode && static_cast<unsigned char>(c) >= 0x80))
      result += lower(c);
    else if (isSpace(c))
      result += '-';
  }
  return result.empty() ? "section" : result;
}

class DocumentRenderer {
public:
  DocumentRenderer(std::string_view markdown, const DocMarkdownOptions &options)
      : context{.options = options, .references = {}, .headingIds = {}} {
    blocks = BlockParser::parse(markdown, context.references);
  }

  DocMarkdownResult render() {
    DocMarkdownResult result;
    // Same-page links may point forward, so ids come first.
    nameHeadings(blocks, result.headings);
    context.problems = &result.problems;
    for (const Block &block : blocks)
      renderBlock(block, result.html);
    return result;
  }

  std::string summary(InlineMode mode) {
    const Block *chosen = nullptr;
    for (const Block &block : blocks) {
      if (block.kind == Block::Kind::Paragraph) {
        chosen = &block;
        break;
      }
      if (block.kind == Block::Kind::Heading && chosen == nullptr)
        chosen = &block;
    }
    return chosen == nullptr ? std::string{}
                             : inlines(chosen->text, chosen->line, mode);
  }

private:
  std::string inlines(std::string_view text, std::size_t line,
                      InlineMode mode = InlineMode::Html) {
    return InlineRenderer(context, text, line, mode).render();
  }

  void nameHeadings(std::vector<Block> &within,
                    std::vector<DocHeading> &headings) {
    for (Block &block : within) {
      nameHeadings(block.children, headings);
      if (block.kind != Block::Kind::Heading)
        continue;
      std::string plain = inlines(block.text, block.line, InlineMode::Text);
      const std::string base = slug(plain);
      std::string id = base;
      for (auto &count = repeats[base]; !context.headingIds.insert(id).second;)
        id = base + "-" + std::to_string(++count);
      block.id = context.options.idPrefix + id;
      block.level = std::min(block.level + context.options.headingOffset, 6U);
      headings.push_back({block.level, block.id, std::move(plain)});
    }
  }

  void renderBlock(const Block &block, std::string &out) {
    switch (block.kind) {
    case Block::Kind::Paragraph:
      out += "<p>" + inlines(block.text, block.line) + "</p>\n";
      return;
    case Block::Kind::Heading: {
      const std::string tag = "h" + std::to_string(block.level);
      out += "<" + tag + " id=\"" + escapeHtml(block.id) +
             "\"><a class=\"doc-anchor\" href=\"#" +
             escapeHtml(percentEncode(block.id)) + "\">§</a>" +
             inlines(block.text, block.line) + "</" + tag + ">\n";
      return;
    }
    case Block::Kind::Code:
      renderCode(block, out);
      return;
    case Block::Kind::Quote:
      out += "<blockquote>\n";
      for (const Block &child : block.children)
        renderBlock(child, out);
      out += "</blockquote>\n";
      return;
    case Block::Kind::List:
      renderList(block, out);
      return;
    case Block::Kind::Item:
      return;
    case Block::Kind::Rule:
      out += "<hr>\n";
      return;
    case Block::Kind::Table:
      renderTable(block, out);
      return;
    }
  }

  static void renderCode(const Block &block, std::string &out) {
    std::string_view language = block.info;
    language = language.substr(0, language.find_first_of(" \t,{"));
    const auto attribute = [](std::string_view name) {
      return name == "ignore" || name == "no_run" || name == "compile_fail" ||
             name == "should_panic";
    };
    if (language.empty() || attribute(language))
      language = "gti";
    const bool named =
        std::all_of(language.begin(), language.end(), [](char c) {
          return isWord(c) || c == '-' || c == '+' || c == '#' || c == '.';
        });
    out += "<pre><code";
    if (named)
      out += " class=\"language-" + std::string(language) + "\"";
    out += ">";
    if (language == "gti")
      out += highlightGti(block.text);
    else
      appendCode(out, block.text);
    out += "</code></pre>\n";
  }

  void renderList(const Block &block, std::string &out) {
    const std::string_view tag = block.ordered ? "ol" : "ul";
    out += '<';
    out += tag;
    if (block.ordered) {
      const auto digits =
          std::string_view(block.start)
              .substr(std::min(block.start.find_first_not_of('0'),
                               block.start.size() - 1));
      if (digits != "1") {
        out += " start=\"";
        out += digits;
        out += '"';
      }
    }
    out += ">\n";
    for (const Block &item : block.children) {
      out += "<li>";
      bool first = true;
      for (const Block &child : item.children) {
        if (child.kind != Block::Kind::Paragraph) {
          if (first || !out.ends_with('\n'))
            out += '\n';
          renderBlock(child, out);
          first = false;
          continue;
        }
        std::string_view text = child.text;
        std::string_view box;
        if (first && text.size() > 3 && text[0] == '[' && text[2] == ']' &&
            isSpace(text[3]) &&
            (text[1] == ' ' || text[1] == 'x' || text[1] == 'X')) {
          box = text[1] == ' ' ? "<input type=\"checkbox\" disabled> "
                               : "<input type=\"checkbox\" disabled checked> ";
          text.remove_prefix(4);
        }
        if (block.loose)
          out += "\n<p>";
        out += box;
        out += inlines(text, child.line);
        if (block.loose)
          out += "</p>\n";
        first = false;
      }
      out += "</li>\n";
    }
    out += "</";
    out += tag;
    out += ">\n";
  }

  void renderTable(const Block &block, std::string &out) {
    out += "<table>\n";
    for (std::size_t row = 0; row < block.rows.size(); ++row) {
      const std::string_view tag = row == 0 ? "th" : "td";
      out += row == 0 ? "<thead>\n<tr>" : row == 1 ? "<tbody>\n<tr>" : "<tr>";
      for (std::size_t cell = 0; cell < block.rows[row].size(); ++cell) {
        out += '<';
        out += tag;
        if (!block.alignment[cell].empty()) {
          out += " style=\"text-align:";
          out += block.alignment[cell];
          out += '"';
        }
        out += '>';
        out += inlines(block.rows[row][cell],
                       block.line + row + (row == 0 ? 0 : 1));
        out += "</";
        out += tag;
        out += '>';
      }
      out += row == 0 ? "</tr>\n</thead>\n" : "</tr>\n";
    }
    out += block.rows.size() > 1 ? "</tbody>\n</table>\n" : "</table>\n";
  }

  RenderContext context;
  std::vector<Block> blocks;
  std::map<std::string, std::size_t> repeats;
};

} // namespace

DocMarkdownResult renderDocMarkdown(std::string_view markdown,
                                    const DocMarkdownOptions &options) {
  return DocumentRenderer(markdown, options).render();
}

std::string docSummaryHtml(std::string_view markdown,
                           const DocMarkdownOptions &options) {
  return DocumentRenderer(markdown, options)
      .summary(InlineMode::HtmlWithoutLinks);
}

std::string docSummaryText(std::string_view markdown, std::size_t maxBytes) {
  // Whether a name resolves is unknown here; drop the brackets of anything
  // that reads as a declaration link.
  DocMarkdownOptions options;
  options.resolve = [](const DocLinkRequest &) {
    DocLinkResult result;
    result.status = DocLinkResult::Status::Resolved;
    return result;
  };
  std::string text =
      DocumentRenderer(markdown, options).summary(InlineMode::Text);
  if (text.size() <= maxBytes)
    return text;
  static constexpr std::string_view ellipsis = "…";
  const bool marked = maxBytes >= ellipsis.size();
  std::size_t end = marked ? maxBytes - ellipsis.size() : maxBytes;
  while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U)
    --end;
  text.resize(end);
  if (marked)
    text += ellipsis;
  return text;
}

std::string highlightGti(std::string_view source,
                         std::span<const CodeLink> links) {
  std::string result;
  CodeWriter(source, links, {}).write(result, 0, source.size());
  return result;
}

std::vector<std::string>
highlightGtiLines(std::string_view source, std::span<const CodeLink> links,
                  std::span<const std::pair<std::size_t, std::size_t>> prose) {
  CodeWriter writer(source, links, prose);
  std::vector<std::string> result;
  for (std::size_t begin = 0; begin < source.size();) {
    const auto newline = std::min(source.find('\n', begin), source.size());
    const bool carriage = newline > begin && newline < source.size() &&
                          source[newline - 1] == '\r';
    writer.write(result.emplace_back(), begin, newline - carriage);
    begin = newline + 1;
  }
  return result;
}

std::string escapeHtml(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  appendEscaped(result, value);
  return result;
}

std::string escapeScriptJson(std::string_view json) {
  std::string result;
  result.reserve(json.size());
  for (std::size_t i = 0; i < json.size(); ++i) {
    const auto rest = json.substr(i, 3);
    if (json[i] == '<')
      result += "\\u003c";
    else if (json[i] == '>')
      result += "\\u003e";
    else if (json[i] == '&')
      result += "\\u0026";
    else if (rest == "\xE2\x80\xA8" || rest == "\xE2\x80\xA9") {
      result += rest == "\xE2\x80\xA8" ? "\\u2028" : "\\u2029";
      i += 2;
    } else
      result += json[i];
  }
  return result;
}

} // namespace lang::driver
