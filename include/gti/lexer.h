#pragma once

#include "gti/compile_limits.h"
#include "gti/diagnostic.h"
#include "gti/token.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lang {

using LexDiagnostic = Diagnostic;

// The longest raw string delimiter, `R"delim(...)delim"`, as in C++.
inline constexpr std::size_t rawStringDelimiterLimit = 16;

// The lexical extent of the raw string literal whose `R` is at `start`.
// `delimiterEnd` is the `(` that ends a valid delimiter, or the first byte
// that makes it malformed. A malformed opening recovers through its matching
// closing sequence when the line has a `(`, otherwise through the end of the
// line; an unterminated body extends to the end of the source. Tooling
// scanners (the formatter, LSP comment classification) skip `[start, end)` so
// a `"` or `//` inside a raw string never ends it early.
struct RawStringScan {
  enum class Problem : std::uint8_t {
    None,
    DelimiterTooLong,
    InvalidDelimiterCharacter,
    MissingOpenParenthesis,
    Unterminated,
  };
  Problem problem = Problem::None;
  std::size_t delimiterEnd = 0;
  std::size_t end = 0;
};

[[nodiscard]] RawStringScan scanRawStringLiteral(std::string_view source,
                                                 std::size_t start);

// Each escape changes the correspondence between decoded and written byte
// boundaries. Offsets exclude the literal delimiters.
struct StringLiteralEscapeEnd {
  std::size_t decoded;
  std::size_t written;
};

struct ProceduralGroupScan;
enum class ProceduralInputKind;

class Lexer {
public:
  Lexer() = default;
  // Called just before a marked brace, with only the already scanned prefix.
  using SourceSelection =
      std::function<bool(const std::vector<Token> &, std::size_t)>;
  void selectProceduralSource(SourceSelection selection,
                              const CompileLimits &limits,
                              std::function<bool()> cancelled = {}) {
    sourceSelection = std::move(selection);
    inputLimits = limits;
    inputCancelled = std::move(cancelled);
  }
  void setErrorLimit(std::size_t limit) { errorLimit = limit; }
  // During a SourceSelection call: the byte offset of the marked brace.
  [[nodiscard]] std::size_t scanOffset() const { return current; }
  Lexer(Lexer &&) = default;
  Lexer(const Lexer &) = delete;
  Lexer &operator=(Lexer &&) = default;
  Lexer &operator=(const Lexer &) = delete;
  ~Lexer() = default;

  std::vector<Token> consume(const std::filesystem::path &path);
  std::vector<Token> scan(std::string sourceText, std::string sourceName = {});
  // Scan one written braced group with an already selected input kind.
  // The suffix beyond its closing delimiter belongs to the caller.
  [[nodiscard]] ProceduralGroupScan
  scanProceduralGroup(std::string unit, std::string name, std::size_t opening,
                      ProceduralInputKind kind, const CompileLimits &limits,
                      const std::function<bool()> &cancelled = {});
  // Project discovery reads only a leading module declaration, not its body.
  std::vector<Token> scanModuleHeader(std::string sourceText,
                                      std::string sourceName = {});
  // Read a bounded lookahead beyond the header, without loading unused bodies.
  std::vector<Token> scanModuleHeader(std::istream &input,
                                      std::string sourceName = {});
  std::vector<Token> scanForCompletion(std::string sourceText,
                                       std::size_t byteOffset,
                                       std::string sourceName = {});

  [[nodiscard]] bool hadError() const;
  [[nodiscard]] const std::vector<LexDiagnostic> &errors() const;
  [[nodiscard]] const std::string &sourceText() const;
  // Replay the ordinary decoder for a single, already-lexed string token.
  // Returns the written offset of its body, or no offset for invalid syntax.
  [[nodiscard]] static std::optional<std::size_t>
  mapStringLiteral(std::string_view spelling,
                   const std::function<void(StringLiteralEscapeEnd)> &onEscape);

private:
  SourceSelection sourceSelection;
  CompileLimits inputLimits;
  std::function<bool()> inputCancelled;
  ProceduralGroupScan scanGroup(std::size_t opening, ProceduralInputKind kind,
                                const CompileLimits &limits,
                                const std::function<bool()> &cancelled,
                                bool clipped, bool inlineGroup);
  void reset(std::string sourceName = {});
  [[nodiscard]] bool isAtEnd() const;
  bool match(char expected);
  void scanToken();
  char advance();
  [[nodiscard]] char peek() const;
  [[nodiscard]] char peekNext() const;
  void addToken(TokenKind token);
  void addToken(TokenKind kind, Literal literal);
  void lineComment();
  void blockComment();
  void directive();
  void string();
  void character();
  void decodeLiteralBody(
      std::string_view body, std::size_t bodyStart, std::string &value,
      const std::function<void(StringLiteralEscapeEnd)> &onEscape = {});
  void decodeEscape(std::string_view body, std::size_t &index,
                    std::size_t bodyStart, std::string &value);
  [[nodiscard]] static bool isNumber(char value);
  [[nodiscard]] static bool isAlpha(char value);
  [[nodiscard]] static bool isAlphaNumeric(char value);
  bool validDigitSeparators(std::size_t runStart, std::size_t runEnd,
                            std::string_view before, bool trailingBeforeSuffix,
                            std::string_view code);
  void number();
  void rawString();
  void identifier();
  [[nodiscard]] int lineAt(std::size_t position) const;
  void report(std::string code, std::string message);
  void report(std::string code, std::string message, std::size_t errorStart,
              std::size_t errorEnd);

  std::size_t errorLimit = 0;
  std::string source;
  TokenSourceName sourceName;
  std::vector<Token> tokens;
  std::vector<LexDiagnostic> diagnostics;
  // Half-open editor exclusion ranges, including unterminated trivia/literals.
  std::vector<std::pair<std::size_t, std::size_t>> completionExclusions;
  bool collectCompletionExclusions = false;
  std::size_t start = 0;
  std::size_t current = 0;
  int line = 1;
  std::optional<std::string> pendingDocumentationMarkdown;
  int pendingDocumentationLastLine = 0;
};

} // namespace lang
