#pragma once

#include "gti/binary_float.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>

namespace lang {

enum class TokenKind : std::uint8_t {
  // Single-character tokens.
  AMPERSAND,
  AT,
  CARET,
  LEFT_PAREN,
  RIGHT_PAREN,
  LEFT_BRACE,
  RIGHT_BRACE,
  LEFT_BRACKET,
  RIGHT_BRACKET,
  COLON,
  COMMA,
  DOT,
  MINUS,
  PERCENT,
  PIPE,
  PLUS,
  QUESTION,
  SEMICOLON,
  SLASH,
  STAR,
  TILDE,

  // One or two character tokens.
  ARROW,
  BANG,
  BANG_EQUAL,
  EQUAL,
  EQUAL_EQUAL,
  GREATER,
  GREATER_EQUAL,
  LESS,
  LESS_EQUAL,
  MINUS_MINUS,
  MINUS_EQUAL,
  PERCENT_EQUAL,
  PLUS_PLUS,
  PLUS_EQUAL,
  SLASH_EQUAL,
  STAR_EQUAL,
  AMPERSAND_EQUAL,
  CARET_EQUAL,
  PIPE_EQUAL,
  SCOPE,

  // Three-character tokens.
  ELLIPSIS,
  SHIFT_LEFT_EQUAL,
  SHIFT_RIGHT_EQUAL,

  // Parser-combined operators. Angle tokens remain separate for generics.
  SHIFT_LEFT,
  SHIFT_RIGHT,

  // Compile-time directives.
  HASH_IF,
  HASH_ELIF,
  HASH_ELSE,
  HASH_ENDIF,
  HASH_ERROR,
  HASH_INCLUDE,
  HASH_DEFINE,
  HASH_MACRO,
  HASH_UNDEF,
  HASH_IFDEF,
  HASH_IFNDEF,

  // Literals.
  IDENTIFIER,
  STRING_LITERAL,
  CHARACTER_LITERAL,
  INT_LITERAL,
  FLOAT_LITERAL,

  // Keywords. AND and OR also represent their symbolic aliases.
  AND,
  ALIGNOF,
  ASYNC,
  AWAIT,
  BREAK,
  CASE,
  CLASS,
  CONCEPT,
  CONST,
  CONSTEXPR,
  CONSTEVAL,
  CONTINUE,
  CPP_RESERVED,
  DEFAULT,
  DELETE,
  DO,
  ELSE,
  EMBED_BYTES,
  ENUM,
  EXPORT,
  EXTERN,
  FALSE,
  FOR,
  IF,
  IMPORT,
  INTERFACE,
  MODULE,
  MUT,
  NAMESPACE,
  OPERATOR,
  OR,
  OVERRIDE,
  PRIVATE,
  PROTECTED,
  PUBLIC,
  REQUIRES,
  RETURN,
  STATIC,
  STATIC_ASSERT,
  THREAD_LOCAL,
  STRUCT,
  SIZEOF,
  SWITCH,
  TRUE,
  TYPENAME,
  UNION,
  UNSAFE,
  USING,
  VIRTUAL,
  WHILE,

  // Type keywords.
  AUTO,
  INT,
  INT8,
  INT16,
  INT32,
  INT64,
  UINT,
  UINT8,
  UINT16,
  UINT32,
  UINT64,
  FLOAT,
  DOUBLE,
  BOOL,
  CHAR,
  NULLPTR_TYPE,
  VOID,

  // Special keywords.
  THIS,
  NULLPTR,

  END_OF_FILE,
};

inline constexpr bool isOperatorToken(TokenKind kind) {
  using enum TokenKind;
  switch (kind) {
  case ALIGNOF:
  case AMPERSAND:
  case ARROW:
  case AT:
  case CARET:
  case LEFT_BRACKET:
  case RIGHT_BRACKET:
  case AND:
  case OR:
  case MINUS:
  case PERCENT:
  case PIPE:
  case PLUS:
  case QUESTION:
  case SLASH:
  case STAR:
  case TILDE:
  case BANG:
  case BANG_EQUAL:
  case EQUAL:
  case EQUAL_EQUAL:
  case GREATER:
  case GREATER_EQUAL:
  case LESS:
  case LESS_EQUAL:
  case MINUS_MINUS:
  case MINUS_EQUAL:
  case PERCENT_EQUAL:
  case PLUS_PLUS:
  case PLUS_EQUAL:
  case SLASH_EQUAL:
  case STAR_EQUAL:
  case AMPERSAND_EQUAL:
  case CARET_EQUAL:
  case PIPE_EQUAL:
  case ELLIPSIS:
  case SHIFT_LEFT:
  case SHIFT_LEFT_EQUAL:
  case SHIFT_RIGHT:
  case SHIFT_RIGHT_EQUAL:
  case SIZEOF:
  case COLON:
    return true;
  default:
    return false;
  }
}

inline constexpr bool isDirectiveToken(TokenKind kind) {
  return kind >= TokenKind::HASH_IF && kind <= TokenKind::HASH_IFNDEF &&
         kind != TokenKind::HASH_MACRO;
}

inline constexpr bool isKeywordToken(TokenKind kind) {
  const bool ordinaryKeyword =
      kind >= TokenKind::AND && kind <= TokenKind::WHILE &&
      kind != TokenKind::AND && kind != TokenKind::ALIGNOF &&
      kind != TokenKind::OR && kind != TokenKind::SIZEOF;
  const bool specialKeyword =
      kind >= TokenKind::THIS && kind <= TokenKind::NULLPTR;
  return ordinaryKeyword || specialKeyword || kind == TokenKind::HASH_MACRO;
}

inline constexpr bool isTypeKeywordToken(TokenKind kind) {
  return kind >= TokenKind::AUTO && kind <= TokenKind::VOID;
}

struct CharacterLiteral {
  std::uint8_t value = 0;

  friend bool operator==(CharacterLiteral, CharacterLiteral) = default;
};

// A Rust-style numeric literal suffix written directly after the digits
// (`10u8`, `2.5f32`). It is lexical syntax: the lexer validates and records
// it, and semantic analysis gives a suffixed integer literal exactly the
// named fixed-width type. Floating suffixes are already decoded into the
// literal's BinaryFloat format.
enum class NumericSuffix : std::uint8_t {
  None,
  U8,
  U16,
  U32,
  U64,
  I8,
  I16,
  I32,
  I64,
  F32,
  F64,
};

inline constexpr bool isIntegerSuffix(NumericSuffix suffix) {
  return suffix >= NumericSuffix::U8 && suffix <= NumericSuffix::I64;
}

inline constexpr bool isFloatingSuffix(NumericSuffix suffix) {
  return suffix == NumericSuffix::F32 || suffix == NumericSuffix::F64;
}

inline constexpr std::string_view to_string(NumericSuffix suffix) {
  switch (suffix) {
  case NumericSuffix::None:
    return "";
  case NumericSuffix::U8:
    return "u8";
  case NumericSuffix::U16:
    return "u16";
  case NumericSuffix::U32:
    return "u32";
  case NumericSuffix::U64:
    return "u64";
  case NumericSuffix::I8:
    return "i8";
  case NumericSuffix::I16:
    return "i16";
  case NumericSuffix::I32:
    return "i32";
  case NumericSuffix::I64:
    return "i64";
  case NumericSuffix::F32:
    return "f32";
  case NumericSuffix::F64:
    return "f64";
  }
  return "";
}

inline constexpr std::optional<NumericSuffix>
numericSuffixFromSpelling(std::string_view spelling) {
  for (const NumericSuffix suffix :
       {NumericSuffix::U8, NumericSuffix::U16, NumericSuffix::U32,
        NumericSuffix::U64, NumericSuffix::I8, NumericSuffix::I16,
        NumericSuffix::I32, NumericSuffix::I64, NumericSuffix::F32,
        NumericSuffix::F64}) {
    if (to_string(suffix) == spelling) {
      return suffix;
    }
  }
  return std::nullopt;
}

using Literal = std::variant<std::monostate, std::nullptr_t, std::uint64_t,
                             BinaryFloat, CharacterLiteral, std::string, bool>;

// Tokens from one scan share their immutable source name. Copies in parsed
// syntax and editor caches keep that name alive independently of the lexer.
class TokenSourceName {
public:
  TokenSourceName() = default;
  TokenSourceName(std::string name) {
    if (!name.empty())
      storage = std::make_shared<const std::string>(std::move(name));
  }
  TokenSourceName(const char *name) : TokenSourceName(std::string(name)) {}

  [[nodiscard]] const std::string &text() const {
    static const std::string empty;
    return storage ? *storage : empty;
  }

  friend bool operator==(const TokenSourceName &left,
                         const TokenSourceName &right) {
    return left.storage == right.storage || left.text() == right.text();
  }

private:
  std::shared_ptr<const std::string> storage;
};

struct Token {
  Token() = default;

  Token(TokenKind kind, std::string lexeme, Literal literal,
        std::size_t position, int line, TokenSourceName source = {},
        bool completion = false, bool generated = false)
      : kind(kind), lexeme(std::move(lexeme)), literal(std::move(literal)),
        position(position), line(line), source(std::move(source)),
        completion(completion), generated(generated) {}

  TokenKind kind{};
  // The written suffix of an INT_LITERAL or FLOAT_LITERAL. Kept in padding.
  NumericSuffix numericSuffix = NumericSuffix::None;
  // Generated spelling may be longer than its validated diagnostic origin.
  // Zero means the written lexeme length. Kept beside kind in its padding.
  std::uint32_t sourceLength = 0;
  std::string lexeme;
  Literal literal{};
  std::size_t position{};
  int line{};
  TokenSourceName source;
  bool completion = false;
  bool generated = false;
  // Only set on an opening brace scanned with the source grammar.
  bool proceduralSource = false;
  // Nonzero on tokens of an AST copy made by compile-time expansion
  // (`constexpr for`); together with the source span it distinguishes the
  // declarations of one copy from those of another and of the original.
  std::uint32_t expansion = 0;
  // A contiguous `///` block immediately preceding this token. The lexer
  // keeps documentation as leading trivia instead of emitting comment tokens
  // into the grammar; the parser transfers it to the declaration whose first
  // token owns the trivia.
  std::shared_ptr<const std::string> leadingDocumentationMarkdown;
  // The loader resolves each flag reference in source order before parsing.
  // Target comparisons and boolean composition remain semantic authority.
  std::optional<bool> configurationFlagDefined;
  bool configurationFlagReference = false;
};

extern const std::unordered_map<std::string_view, TokenKind> keywords;

// A keyword that is an ordinary identifier as a later segment of a path: a
// module-name component after the first, and a name directly after an
// `IDENTIFIER ::` pair. Only `async` qualifies, so `std.async` and
// `lib::async::run` are names while `await` stays reserved everywhere.
[[nodiscard]] inline bool isPathSegmentKeyword(TokenKind kind) {
  return kind == TokenKind::ASYNC;
}

// GTI emits C++ directly, so a C++ core keyword cannot safely name a GTI
// declaration. Spellings that are already GTI keywords live in `keywords`;
// this list owns the remaining C++20/C++23 core keywords.
inline constexpr std::string_view cppReservedIdentifiers[]{
    "alignas",  "and_eq",       "asm",
    "bitand",   "bitor",        "catch",
    "char8_t",  "char16_t",     "char32_t",
    "compl",    "const_cast",   "constinit",
    "co_await", "co_return",    "co_yield",
    "decltype", "dynamic_cast", "explicit",
    "friend",   "goto",         "inline",
    "long",     "mutable",      "new",
    "noexcept", "not",          "not_eq",
    "or_eq",    "register",     "reinterpret_cast",
    "short",    "signed",       "static_cast",
    "template", "throw",        "try",
    "typedef",  "typeid",       "unsigned",
    "volatile", "wchar_t",      "xor",
    "xor_eq",
};

inline constexpr bool isCppReservedIdentifier(std::string_view spelling) {
  for (const std::string_view reserved : cppReservedIdentifiers) {
    if (reserved == spelling) {
      return true;
    }
  }
  return false;
}

inline constexpr std::string_view to_string(TokenKind kind) {
  switch (kind) {
  case TokenKind::AMPERSAND:
    return "AMPERSAND";
  case TokenKind::ARROW:
    return "ARROW";
  case TokenKind::AT:
    return "AT";
  case TokenKind::CARET:
    return "CARET";
  case TokenKind::LEFT_PAREN:
    return "LEFT_PAREN";
  case TokenKind::RIGHT_PAREN:
    return "RIGHT_PAREN";
  case TokenKind::LEFT_BRACE:
    return "LEFT_BRACE";
  case TokenKind::RIGHT_BRACE:
    return "RIGHT_BRACE";
  case TokenKind::LEFT_BRACKET:
    return "LEFT_BRACKET";
  case TokenKind::RIGHT_BRACKET:
    return "RIGHT_BRACKET";
  case TokenKind::COLON:
    return "COLON";
  case TokenKind::COMMA:
    return "COMMA";
  case TokenKind::DOT:
    return "DOT";
  case TokenKind::MINUS:
    return "MINUS";
  case TokenKind::PERCENT:
    return "PERCENT";
  case TokenKind::PIPE:
    return "PIPE";
  case TokenKind::PLUS:
    return "PLUS";
  case TokenKind::QUESTION:
    return "QUESTION";
  case TokenKind::SEMICOLON:
    return "SEMICOLON";
  case TokenKind::SLASH:
    return "SLASH";
  case TokenKind::STAR:
    return "STAR";
  case TokenKind::TILDE:
    return "TILDE";

  case TokenKind::BANG:
    return "BANG";
  case TokenKind::BANG_EQUAL:
    return "BANG_EQUAL";
  case TokenKind::EQUAL:
    return "EQUAL";
  case TokenKind::EQUAL_EQUAL:
    return "EQUAL_EQUAL";
  case TokenKind::GREATER:
    return "GREATER";
  case TokenKind::GREATER_EQUAL:
    return "GREATER_EQUAL";
  case TokenKind::LESS:
    return "LESS";
  case TokenKind::LESS_EQUAL:
    return "LESS_EQUAL";
  case TokenKind::MINUS_MINUS:
    return "MINUS_MINUS";
  case TokenKind::MINUS_EQUAL:
    return "MINUS_EQUAL";
  case TokenKind::PERCENT_EQUAL:
    return "PERCENT_EQUAL";
  case TokenKind::PLUS_PLUS:
    return "PLUS_PLUS";
  case TokenKind::PLUS_EQUAL:
    return "PLUS_EQUAL";
  case TokenKind::SLASH_EQUAL:
    return "SLASH_EQUAL";
  case TokenKind::STAR_EQUAL:
    return "STAR_EQUAL";
  case TokenKind::AMPERSAND_EQUAL:
    return "AMPERSAND_EQUAL";
  case TokenKind::CARET_EQUAL:
    return "CARET_EQUAL";
  case TokenKind::PIPE_EQUAL:
    return "PIPE_EQUAL";
  case TokenKind::SCOPE:
    return "SCOPE";
  case TokenKind::ELLIPSIS:
    return "ELLIPSIS";
  case TokenKind::SHIFT_LEFT_EQUAL:
    return "SHIFT_LEFT_EQUAL";
  case TokenKind::SHIFT_RIGHT_EQUAL:
    return "SHIFT_RIGHT_EQUAL";
  case TokenKind::SHIFT_LEFT:
    return "SHIFT_LEFT";
  case TokenKind::SHIFT_RIGHT:
    return "SHIFT_RIGHT";

  case TokenKind::HASH_IF:
    return "HASH_IF";
  case TokenKind::HASH_ELIF:
    return "HASH_ELIF";
  case TokenKind::HASH_ELSE:
    return "HASH_ELSE";
  case TokenKind::HASH_ENDIF:
    return "HASH_ENDIF";
  case TokenKind::HASH_ERROR:
    return "HASH_ERROR";
  case TokenKind::HASH_INCLUDE:
    return "HASH_INCLUDE";
  case TokenKind::HASH_DEFINE:
    return "HASH_DEFINE";
  case TokenKind::HASH_MACRO:
    return "HASH_MACRO";
  case TokenKind::HASH_UNDEF:
    return "HASH_UNDEF";
  case TokenKind::HASH_IFDEF:
    return "HASH_IFDEF";
  case TokenKind::HASH_IFNDEF:
    return "HASH_IFNDEF";

  case TokenKind::IDENTIFIER:
    return "IDENTIFIER";
  case TokenKind::STRING_LITERAL:
    return "STRING_LITERAL";
  case TokenKind::CHARACTER_LITERAL:
    return "CHARACTER_LITERAL";
  case TokenKind::INT_LITERAL:
    return "INT_LITERAL";
  case TokenKind::FLOAT_LITERAL:
    return "FLOAT_LITERAL";

  case TokenKind::AND:
    return "AND";
  case TokenKind::ALIGNOF:
    return "ALIGNOF";
  case TokenKind::ASYNC:
    return "ASYNC";
  case TokenKind::AWAIT:
    return "AWAIT";
  case TokenKind::BREAK:
    return "BREAK";
  case TokenKind::CASE:
    return "CASE";
  case TokenKind::CLASS:
    return "CLASS";
  case TokenKind::CONCEPT:
    return "CONCEPT";
  case TokenKind::CONST:
    return "CONST";
  case TokenKind::CONSTEVAL:
    return "CONSTEVAL";
  case TokenKind::CONSTEXPR:
    return "CONSTEXPR";
  case TokenKind::CONTINUE:
    return "CONTINUE";
  case TokenKind::CPP_RESERVED:
    return "CPP_RESERVED";
  case TokenKind::DEFAULT:
    return "DEFAULT";
  case TokenKind::DELETE:
    return "DELETE";
  case TokenKind::DO:
    return "DO";
  case TokenKind::ELSE:
    return "ELSE";
  case TokenKind::EMBED_BYTES:
    return "EMBED_BYTES";
  case TokenKind::ENUM:
    return "ENUM";
  case TokenKind::EXPORT:
    return "EXPORT";
  case TokenKind::EXTERN:
    return "EXTERN";
  case TokenKind::FALSE:
    return "FALSE";
  case TokenKind::FOR:
    return "FOR";
  case TokenKind::IF:
    return "IF";
  case TokenKind::IMPORT:
    return "IMPORT";
  case TokenKind::INTERFACE:
    return "INTERFACE";
  case TokenKind::MODULE:
    return "MODULE";
  case TokenKind::MUT:
    return "MUT";
  case TokenKind::NAMESPACE:
    return "NAMESPACE";
  case TokenKind::OPERATOR:
    return "OPERATOR";
  case TokenKind::OR:
    return "OR";
  case TokenKind::OVERRIDE:
    return "OVERRIDE";
  case TokenKind::PRIVATE:
    return "PRIVATE";
  case TokenKind::PROTECTED:
    return "PROTECTED";
  case TokenKind::PUBLIC:
    return "PUBLIC";
  case TokenKind::REQUIRES:
    return "REQUIRES";
  case TokenKind::RETURN:
    return "RETURN";
  case TokenKind::STATIC:
    return "STATIC";
  case TokenKind::STATIC_ASSERT:
    return "STATIC_ASSERT";
  case TokenKind::THREAD_LOCAL:
    return "THREAD_LOCAL";
  case TokenKind::STRUCT:
    return "STRUCT";
  case TokenKind::SIZEOF:
    return "SIZEOF";
  case TokenKind::SWITCH:
    return "SWITCH";
  case TokenKind::TRUE:
    return "TRUE";
  case TokenKind::TYPENAME:
    return "TYPENAME";
  case TokenKind::UNION:
    return "UNION";
  case TokenKind::UNSAFE:
    return "UNSAFE";
  case TokenKind::USING:
    return "USING";
  case TokenKind::VIRTUAL:
    return "VIRTUAL";
  case TokenKind::WHILE:
    return "WHILE";

  case TokenKind::AUTO:
    return "AUTO";
  case TokenKind::INT:
    return "INT";
  case TokenKind::INT8:
    return "INT8";
  case TokenKind::INT16:
    return "INT16";
  case TokenKind::INT32:
    return "INT32";
  case TokenKind::INT64:
    return "INT64";
  case TokenKind::UINT:
    return "UINT";
  case TokenKind::UINT8:
    return "UINT8";
  case TokenKind::UINT16:
    return "UINT16";
  case TokenKind::UINT32:
    return "UINT32";
  case TokenKind::UINT64:
    return "UINT64";
  case TokenKind::FLOAT:
    return "FLOAT";
  case TokenKind::DOUBLE:
    return "DOUBLE";
  case TokenKind::BOOL:
    return "BOOL";
  case TokenKind::CHAR:
    return "CHAR";
  case TokenKind::NULLPTR_TYPE:
    return "NULLPTR_TYPE";
  case TokenKind::VOID:
    return "VOID";

  case TokenKind::THIS:
    return "THIS";
  case TokenKind::NULLPTR:
    return "NULLPTR";

  case TokenKind::END_OF_FILE:
    return "END_OF_FILE";
  }

  return "UNKNOWN";
}

inline std::ostream &operator<<(std::ostream &os, TokenKind kind) {
  return os << to_string(kind);
}

} // namespace lang
