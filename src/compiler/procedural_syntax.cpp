#include "gti/procedural_syntax.h"

#include "gti/lexer.h"
#include "gti/parser.h"
#include "source_text.h"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <limits>

namespace lang {
namespace {
// A delimiter stream's maximum nonnegative walk is its largest subarray sum.
// This composable summary checks every intermediate join without flattening it.
struct SyntaxDepth {
  std::int64_t delta = 0, prefix = 0, suffix = 0, maximum = 0;
  void append(const SyntaxDepth &next) {
    maximum = std::max({maximum, next.maximum, suffix + next.prefix});
    prefix = std::max(prefix, delta + next.prefix);
    suffix = std::max(next.suffix, next.delta + suffix);
    delta += next.delta;
  }
};

struct LiteralSourceMap {
  std::size_t bodyStart = 0;
  std::vector<StringLiteralEscapeEnd> escapes;
  std::vector<std::size_t> lineBreaks;
};

struct DecodedLiteral {
  std::shared_ptr<const SyntaxCapture> capture;
  std::size_t index;
  std::optional<LiteralSourceMap> map;

  const Token &token() const { return capture->tokens[index]; }
  const std::string &value() const {
    return std::get<std::string>(token().literal);
  }
};
} // namespace
struct SyntaxArena::Node {
  SyntaxCategory category = SyntaxCategory::Tokens;
  mutable std::shared_ptr<const SyntaxCapture> syntax;
  std::shared_ptr<const Expr> expression;
  SourceSpan sourceSpan;
  std::unique_ptr<DecodedLiteral> decodedLiteral;
  // Arena-local backwards edges form an immutable DAG, never a raw exported
  // capability. Captures and parsed/sealed expressions own flat source tables.
  std::vector<std::size_t> parts;
  std::size_t tokenCount = 0, textBytes = 0;
  SyntaxDepth depth;
};
namespace {
std::atomic<std::uint64_t> nextSession{1};
bool literalKind(TokenKind kind) {
  return kind == TokenKind::INT_LITERAL || kind == TokenKind::FLOAT_LITERAL ||
         kind == TokenKind::STRING_LITERAL ||
         kind == TokenKind::CHARACTER_LITERAL || kind == TokenKind::TRUE ||
         kind == TokenKind::FALSE || kind == TokenKind::NULLPTR;
}
} // namespace

SyntaxArena::SyntaxArena(std::uint32_t definitionContext,
                         std::uint32_t callerContext,
                         std::function<std::uint32_t()> freshContext,
                         SyntaxLimits limits, std::function<bool()> cancelled,
                         std::vector<RelatedDiagnostic> expansionTrace,
                         std::shared_ptr<SyntaxBudget> budget,
                         std::function<void(std::size_t)> workCharge)
    : session_(nextSession.fetch_add(1)), definitionContext_(definitionContext),
      callerContext_(callerContext), freshContext_(std::move(freshContext)),
      limits_(limits), cancelled_(std::move(cancelled)),
      budget_(budget ? std::move(budget) : std::make_shared<SyntaxBudget>()),
      charge_(std::move(workCharge)),
      expansionTrace_(std::move(expansionTrace)) {
  if (!session_ || !definitionContext_ || !callerContext_ || !freshContext_)
    throw SyntaxError("Syntax requires valid frontend context identities.");
  if (expansionTrace_.size() > 128)
    throw SyntaxError("Syntax expansion trace limit exceeded.");
}
SyntaxArena::~SyntaxArena() = default;
void SyntaxArena::charge(std::size_t work) const {
  check();
  if (charge_)
    charge_(work);
}
std::function<void(std::size_t)>
SyntaxArena::exchangeWorkCharge(std::function<void(std::size_t)> next) {
  return std::exchange(charge_, std::move(next));
}
void SyntaxArena::check() const {
  if (cancelled_ && cancelled_())
    throw SyntaxError("Syntax request cancelled.");
}
const SyntaxArena::Node &SyntaxArena::get(std::uint64_t session,
                                          std::size_t generation,
                                          std::size_t node,
                                          SyntaxCategory category) const {
  check();
  if (session != session_ || generation != generation_ ||
      node >= nodes_.size() || nodes_[node].category != category)
    throw SyntaxError("Stale, foreign or invalid syntax handle.");
  return nodes_[node];
}
std::size_t SyntaxArena::put(Node node) {
  check();
  const auto bytes = node.syntax ? node.syntax->text.size() : 0;
  const auto tokens = node.syntax ? node.syntax->tokens.size() : 0;
  if (budget_->nodes >= limits_.nodes)
    throw SyntaxLimitError(&CompileLimits::syntaxNodes,
                           "Procedural syntax-nodes limit exceeded.");
  if (bytes > limits_.bytes - budget_->bytes)
    throw SyntaxLimitError(&CompileLimits::syntaxBytes,
                           "Procedural syntax-bytes limit exceeded.");
  if (tokens > limits_.tokens - budget_->tokens)
    throw SyntaxLimitError(&CompileLimits::syntaxTokens,
                           "Procedural syntax-tokens limit exceeded.");
  if (node.syntax) {
    node.tokenCount = tokens;
    node.textBytes = bytes;
    for (const auto &token : node.syntax->tokens) {
      check();
      if (token.kind == TokenKind::LEFT_BRACE ||
          token.kind == TokenKind::LEFT_PAREN ||
          token.kind == TokenKind::LEFT_BRACKET)
        node.depth.append({1, 1, 1, 1});
      else if (token.kind == TokenKind::RIGHT_BRACE ||
               token.kind == TokenKind::RIGHT_PAREN ||
               token.kind == TokenKind::RIGHT_BRACKET)
        node.depth.append({-1, 0, 0, 0});
    }
  }
  if (node.depth.maximum > static_cast<std::int64_t>(limits_.depth))
    throw SyntaxLimitError(&CompileLimits::syntaxDepth,
                           "Procedural syntax-depth limit exceeded.");
  // Charge DAG edges as nodes so a variadic join cannot hide unbounded storage.
  if (node.parts.size() >= limits_.nodes - budget_->nodes)
    throw SyntaxLimitError(&CompileLimits::syntaxNodes,
                           "Procedural syntax-nodes limit exceeded.");
  charge(1 + node.parts.size() + bytes + tokens);
  budget_->nodes += 1 + node.parts.size();
  budget_->bytes += bytes;
  budget_->tokens += tokens;
  nodes_.push_back(std::move(node));
  return nodes_.size() - 1;
}
SyntaxTokens SyntaxArena::capture(SyntaxCapture input) {
  if (input.origins.empty())
    for (const auto &token : input.tokens)
      input.origins.push_back(tokenSpan(token));
  if (input.origins.size() != input.tokens.size() ||
      input.textRanges.size() != input.tokens.size())
    throw SyntaxError("Invalid syntax origin table.");
  for (auto &token : input.tokens) {
    check();
    if (syntaxDirective(token.kind))
      throw SyntaxError("Directives are forbidden in syntax input.");
    if (token.kind == TokenKind::END_OF_FILE)
      throw SyntaxError("Unexpected end token in syntax input.");
    if (!token.expansion)
      token.expansion = callerContext_;
  }
  return {session_, generation_,
          put({.syntax = std::make_shared<SyntaxCapture>(std::move(input))})};
}
// Half-open byte offsets are relative to the written interior of the braces.
SyntaxSpan SyntaxArena::rawSpan(SyntaxTokens input, std::size_t first,
                                std::size_t end) {
  const auto captured = materialize(get(input));
  const auto &text = captured->text;
  if (captured->tokens.size() < 2 || captured->tokens.front().generated ||
      captured->tokens.back().generated || text.size() < 2 ||
      text.front() != '{' || text.back() != '}' || first > end ||
      end > text.size() - 2 ||
      (static_cast<unsigned char>(text[first + 1]) & 0xc0) == 0x80 ||
      (static_cast<unsigned char>(text[end + 1]) & 0xc0) == 0x80)
    throw SyntaxError("Invalid raw source byte range.");
  const auto &open = captured->origins.front();
  charge(first + 1);
  const int line =
      open.line + static_cast<int>(
                      std::count(text.begin(), text.begin() + first + 1, '\n'));
  return {session_, generation_,
          put({.category = SyntaxCategory::Span,
               .sourceSpan = {open.source, open.start + first + 1,
                              open.start + end + 1, line}})};
}

SyntaxTokens SyntaxArena::lex(SyntaxTokens input, std::size_t first,
                              std::size_t end) {
  const auto at = get(rawSpan(input, first, end)).sourceSpan;
  charge(end - first);
  const auto captured = materialize(get(input));
  Lexer lexer;
  const auto source = captured->text.substr(first + 1, end - first);
  auto tokens = lexer.scan(source, at.source);
  if (lexer.hadError())
    throw SyntaxError("Unable to lex GTI expression in source range.");
  tokens.pop_back();
  auto piece = captureSyntax(tokens, source);
  piece.start += at.start;
  for (std::size_t i = 0; i < piece.tokens.size(); ++i) {
    auto &token = piece.tokens[i];
    token.position += at.start;
    token.line += at.line - 1;
    piece.origins[i] = tokenSpan(token);
  }
  return capture(std::move(piece));
}
std::size_t SyntaxArena::size(SyntaxTokens input) const {
  return get(input).tokenCount;
}
Token SyntaxArena::token(SyntaxTokens input, std::size_t index) const {
  const auto &tokens = materialize(get(input))->tokens;
  if (index >= tokens.size())
    throw SyntaxError("Syntax token index is out of range.");
  return tokens[index];
}
std::string SyntaxArena::text(SyntaxTokens input) const {
  return materialize(get(input))->text;
}
SyntaxTokens SyntaxArena::slice(SyntaxTokens input, std::size_t begin,
                                std::size_t end) {
  const auto syntax = materialize(get(input));
  if (begin > end || end > syntax->tokens.size())
    throw SyntaxError("Syntax slice is out of range.");
  SyntaxCapture result;
  result.tokens.assign(syntax->tokens.begin() + begin,
                       syntax->tokens.begin() + end);
  result.origins.assign(syntax->origins.begin() + begin,
                        syntax->origins.begin() + end);
  if (!result.tokens.empty()) {
    result.start = result.tokens.front().position;
    const auto first = syntax->textRanges[begin].first;
    const auto last = syntax->textRanges[end - 1].second;
    result.text = syntax->text.substr(first, last - first);
    for (std::size_t i = begin; i < end; ++i)
      result.textRanges.emplace_back(syntax->textRanges[i].first - first,
                                     syntax->textRanges[i].second - first);
  }
  return {session_, generation_,
          put({.syntax = std::make_shared<SyntaxCapture>(std::move(result))})};
}
SyntaxTokens SyntaxArena::group(SyntaxTokens input, std::size_t opening) {
  const auto &syntax = *materialize(get(input));
  const auto found = balancedSyntax(syntax.tokens, opening);
  if (!found.complete)
    throw SyntaxError("Expected a balanced syntax group.");
  return slice(input, opening, found.end + 1);
}
bool SyntaxArena::adjacent(SyntaxTokens input, std::size_t left) const {
  const auto &syntax = *materialize(get(input));
  if (left >= syntax.tokens.size() || syntax.tokens.size() - left < 2)
    throw SyntaxError("Syntax adjacency index is out of range.");
  return syntax.textRanges[left].second == syntax.textRanges[left + 1].first;
}
SyntaxSpan SyntaxArena::span(SyntaxTokens input, std::size_t begin,
                             std::size_t end) {
  const auto &tokens = materialize(get(input))->origins;
  if (begin >= tokens.size() || end <= begin || end > tokens.size())
    throw SyntaxError("Syntax span is out of range.");
  const auto &first = tokens[begin];
  const auto &last = tokens[end - 1];
  if (first.source != last.source || first.start > last.start)
    throw SyntaxError("A diagnostic span must belong to one source interval.");
  return {
      session_, generation_,
      put({.category = SyntaxCategory::Span,
           .sourceSpan = {first.source, first.start, last.end, first.line}})};
}
SyntaxDecodedString SyntaxArena::readStringLiteral(SyntaxTokens input,
                                                   std::size_t index) {
  auto capture = materialize(get(input));
  if (index >= capture->tokens.size())
    throw SyntaxError("Syntax token index is out of range.");
  const auto &token = capture->tokens[index];
  if (token.kind != TokenKind::STRING_LITERAL ||
      !std::holds_alternative<std::string>(token.literal))
    throw SyntaxError("Expected a string literal syntax token.");
  return {
      session_, generation_,
      put({.category = SyntaxCategory::DecodedString,
           .decodedLiteral = std::make_unique<DecodedLiteral>(DecodedLiteral{
               .capture = std::move(capture), .index = index})})};
}

std::string_view SyntaxArena::stringValue(SyntaxDecodedString input) const {
  return get(input).decodedLiteral->value();
}

SyntaxSpan SyntaxArena::sourceSpan(SyntaxDecodedString input, std::size_t begin,
                                   std::size_t end) {
  auto &literal = *get(input).decodedLiteral;
  const auto &value = literal.value();
  if (begin > end || end > value.size())
    throw SyntaxError("Decoded string literal range is out of bounds.");
  const auto &token = literal.token();
  const auto &origin = literal.capture->origins[literal.index];
  if (token.generated || origin.source != token.source.text() ||
      origin.start != token.position || origin.end < origin.start ||
      origin.end - origin.start != token.lexeme.size())
    throw SyntaxError("String literal has no written source for a subspan.");

  if (!literal.map) {
    charge(token.lexeme.size() + value.size());
    if (source_text::firstInvalidUtf8(value))
      throw SyntaxError("Decoded string literal is not valid UTF-8.");
    LiteralSourceMap map;
    const auto reserveEntry = [&](std::size_t bytes) {
      if (bytes > limits_.bytes - budget_->bytes)
        throw SyntaxLimitError(&CompileLimits::syntaxBytes,
                               "Procedural syntax-bytes limit exceeded.");
      charge(1);
      budget_->bytes += bytes;
    };
    const auto body = Lexer::mapStringLiteral(token.lexeme, [&](auto escape) {
      reserveEntry(sizeof(escape));
      map.escapes.push_back(escape);
    });
    if (!body)
      throw SyntaxError("String literal has no written source for a subspan.");
    map.bodyStart = *body;
    for (auto offset = token.lexeme.find('\n'); offset != std::string::npos;
         offset = token.lexeme.find('\n', offset + 1)) {
      reserveEntry(sizeof(offset));
      map.lineBreaks.push_back(offset);
    }
    literal.map = std::move(map);
  }

  const auto boundary = [&](std::size_t offset) {
    return offset == value.size() ||
           (static_cast<unsigned char>(value[offset]) & 0xc0) != 0x80;
  };
  if (!boundary(begin) || !boundary(end))
    throw SyntaxError(
        "Decoded string literal range splits a UTF-8 code point.");

  const auto &map = *literal.map;
  const auto writtenOffset = [&](std::size_t offset) {
    auto next =
        std::upper_bound(map.escapes.begin(), map.escapes.end(), offset,
                         [](std::size_t byte, StringLiteralEscapeEnd point) {
                           return byte < point.decoded;
                         });
    if (next != map.escapes.begin()) {
      const auto &previous = *std::prev(next);
      offset += previous.written - previous.decoded;
    }
    return map.bodyStart + offset;
  };
  const auto start = writtenOffset(begin);
  const auto finish = writtenOffset(end);
  // The lexer records raw literals on their opening line and ordinary quoted
  // literals on their closing line. This span starts on the mapped line.
  const auto before =
      std::lower_bound(map.lineBreaks.begin(), map.lineBreaks.end(), start);
  const auto base =
      map.bodyStart == 1 ? map.lineBreaks.end() : map.lineBreaks.begin();
  const auto line = origin.line + static_cast<int>(before - base);
  return {session_, generation_,
          put({.category = SyntaxCategory::Span,
               .sourceSpan = {origin.source, origin.start + start,
                              origin.start + finish, line}})};
}

SyntaxSpan SyntaxArena::fileSpan(std::string source, std::size_t begin,
                                 std::size_t end, int line) {
  check();
  charge(1);
  return {session_, generation_,
          put({.category = SyntaxCategory::Span,
               .sourceSpan = {std::move(source), begin, end, line}})};
}

SyntaxTokens SyntaxArena::constructed(std::string spelling, SyntaxSpan origin,
                                      SyntaxCategory category,
                                      std::uint32_t context) {
  const SourceSpan where = get(origin).sourceSpan;
  if (spelling.size() > limits_.bytes - budget_->bytes)
    throw SyntaxLimitError(&CompileLimits::syntaxBytes,
                           "Procedural syntax-bytes limit exceeded.");
  Lexer lexer;
  auto tokens = lexer.scan(spelling, where.source);
  if (tokens.size() != 2 || lexer.hadError())
    throw SyntaxError("Expected exactly one lexical token.");
  Token value = tokens.front();
  bool valid = false;
  if (category == SyntaxCategory::Binding)
    valid = value.kind == TokenKind::IDENTIFIER;
  else if (category == SyntaxCategory::Expression)
    valid = literalKind(value.kind);
  else if (category == SyntaxCategory::Span)
    valid = (isKeywordToken(value.kind) || isTypeKeywordToken(value.kind)) &&
            value.kind != TokenKind::UNSAFE && !syntaxDirective(value.kind) &&
            value.kind != TokenKind::HASH_MACRO;
  else
    valid = isOperatorToken(value.kind) ||
            value.kind == TokenKind::LEFT_PAREN ||
            value.kind == TokenKind::RIGHT_PAREN ||
            value.kind == TokenKind::LEFT_BRACE ||
            value.kind == TokenKind::RIGHT_BRACE ||
            value.kind == TokenKind::LEFT_BRACKET ||
            value.kind == TokenKind::RIGHT_BRACKET ||
            value.kind == TokenKind::SCOPE || value.kind == TokenKind::COMMA ||
            value.kind == TokenKind::SEMICOLON || value.kind == TokenKind::DOT;
  if (!valid)
    throw SyntaxError("Token does not match the requested syntax category.");
  if (where.end < where.start ||
      where.end - where.start > std::numeric_limits<std::uint32_t>::max())
    throw SyntaxError("Syntax diagnostic origin is out of range.");
  value.sourceLength = static_cast<std::uint32_t>(where.end - where.start);
  value.position = where.start;
  value.line = where.line;
  value.generated = true;
  value.expansion = context; // Span attribution NEVER changes lookup authority.
  auto syntax = std::make_shared<SyntaxCapture>();
  syntax->tokens.push_back(std::move(value));
  syntax->origins.push_back(where);
  syntax->text = std::move(spelling);
  syntax->textRanges.emplace_back(0, syntax->text.size());
  syntax->start = where.start;
  return {session_, generation_, put({.syntax = std::move(syntax)})};
}
SyntaxTokens SyntaxArena::literal(std::string spelling, SyntaxSpan origin) {
  return constructed(std::move(spelling), origin, SyntaxCategory::Expression,
                     definitionContext_);
}
SyntaxTokens SyntaxArena::stringLiteral(std::string_view value,
                                        SyntaxSpan origin) {
  // Bound escaped storage before allocating, and poll during large operations.
  // Spelling and diagnostic attribution are separate from lookup authority.
  std::size_t length = 2;
  for (char ch : value) {
    check();
    const bool escaped = ch == '\n' || ch == '\r' || ch == '\t' || ch == '\0' ||
                         ch == '\\' || ch == '"';
    const std::size_t width = escaped ? 2 : 1;
    if (length > limits_.bytes - budget_->bytes ||
        width > limits_.bytes - budget_->bytes - length)
      throw SyntaxLimitError(&CompileLimits::syntaxBytes,
                             "Procedural syntax-bytes limit exceeded.");
    length += width;
  }
  std::string spelling;
  spelling.reserve(length);
  spelling += '"';
  for (char ch : value) {
    check();
    switch (ch) {
    case '\n':
      spelling += "\\n";
      break;
    case '\r':
      spelling += "\\r";
      break;
    case '\t':
      spelling += "\\t";
      break;
    case '\0':
      spelling += "\\0";
      break;
    case '\\':
      spelling += "\\\\";
      break;
    case '"':
      spelling += "\\\"";
      break;
    default:
      spelling += ch;
      break;
    }
  }
  spelling += '"';
  return literal(std::move(spelling), origin);
}
SyntaxTokens SyntaxArena::punctuation(std::string spelling, SyntaxSpan origin) {
  return constructed(std::move(spelling), origin, SyntaxCategory::Tokens,
                     definitionContext_);
}
SyntaxTokens SyntaxArena::identifier(std::string spelling, SyntaxSpan origin) {
  return constructed(std::move(spelling), origin, SyntaxCategory::Binding,
                     definitionContext_);
}
SyntaxTokens SyntaxArena::keyword(std::string spelling, SyntaxSpan origin) {
  return constructed(std::move(spelling), origin, SyntaxCategory::Span,
                     definitionContext_);
}
SyntaxBinding SyntaxArena::freshBinding(std::string spelling,
                                        SyntaxSpan origin) {
  const auto identity = freshContext_();
  if (!identity || identity == definitionContext_ ||
      identity == callerContext_ || !freshIdentities_.insert(identity).second)
    throw SyntaxError("Fresh binding requires a new frontend identity.");
  const auto value = constructed(std::move(spelling), origin,
                                 SyntaxCategory::Binding, identity);
  const auto syntax = materialize(get(value));
  return {session_, generation_,
          put({.category = SyntaxCategory::Binding, .syntax = syntax})};
}
SyntaxTokens SyntaxArena::reference(SyntaxBinding binding) {
  const auto syntax = materialize(get(binding));
  return {session_, generation_, put({.syntax = syntax})};
}
SyntaxTokens SyntaxArena::join(std::span<const SyntaxTokens> parts) {
  Node node;
  if (parts.size() >= limits_.nodes - budget_->nodes)
    throw SyntaxLimitError(&CompileLimits::syntaxNodes,
                           "Procedural syntax-nodes limit exceeded.");
  node.parts.reserve(parts.size());
  for (auto part : parts) {
    const auto &child = get(part);
    if (child.tokenCount > limits_.tokens - node.tokenCount)
      throw SyntaxLimitError(&CompileLimits::syntaxTokens,
                             "Procedural syntax-tokens limit exceeded.");
    const auto separator = node.textBytes ? 1u : 0u;
    if (separator > limits_.bytes - node.textBytes ||
        child.textBytes > limits_.bytes - node.textBytes - separator)
      throw SyntaxLimitError(&CompileLimits::syntaxBytes,
                             "Procedural syntax-bytes limit exceeded.");
    node.tokenCount += child.tokenCount;
    node.textBytes += separator + child.textBytes;
    node.depth.append(child.depth);
    node.parts.push_back(part.node_);
  }
  return {session_, generation_, put(std::move(node))};
}
std::shared_ptr<const SyntaxCapture>
SyntaxArena::materialize(const Node &node) const {
  check();
  if (node.syntax)
    return node.syntax;
  if (node.tokenCount > limits_.tokens - budget_->tokens)
    throw SyntaxLimitError(&CompileLimits::syntaxTokens,
                           "Procedural syntax-tokens limit exceeded.");
  if (node.textBytes > limits_.bytes - budget_->bytes)
    throw SyntaxLimitError(&CompileLimits::syntaxBytes,
                           "Procedural syntax-bytes limit exceeded.");
  charge(1 + node.tokenCount + node.textBytes);
  // Reserve before allocation, including any materialization later cancelled.
  budget_->tokens += node.tokenCount;
  budget_->bytes += node.textBytes;
  auto result = std::make_shared<SyntaxCapture>();
  result->tokens.reserve(node.tokenCount);
  result->origins.reserve(node.tokenCount);
  result->textRanges.reserve(node.tokenCount);
  result->text.reserve(node.textBytes);
  struct Piece {
    const Node *node;
    bool separator;
  };
  std::vector<Piece> pending{{&node, false}};
  while (!pending.empty()) {
    charge(1);
    const auto piece = pending.back();
    pending.pop_back();
    if (piece.separator)
      result->text += ' ';
    if (piece.node->tokenCount == 0 && piece.node->textBytes == 0)
      continue;
    if (piece.node->syntax) {
      const auto &syntax = *piece.node->syntax;
      const auto offset = result->text.size();
      result->text += syntax.text;
      result->tokens.insert(result->tokens.end(), syntax.tokens.begin(),
                            syntax.tokens.end());
      result->origins.insert(result->origins.end(), syntax.origins.begin(),
                             syntax.origins.end());
      for (const auto &[begin, end] : syntax.textRanges) {
        check();
        result->textRanges.emplace_back(offset + begin, offset + end);
      }
    } else {
      const auto start = pending.size();
      bool nonempty = false;
      for (auto index : piece.node->parts) {
        const auto &child = nodes_[index];
        pending.push_back({&child, nonempty});
        nonempty = nonempty || child.textBytes != 0;
      }
      std::reverse(pending.begin() + start, pending.end());
    }
  }
  if (!result->tokens.empty())
    result->start = result->tokens.front().position;
  node.syntax = result;
  return result;
}
SyntaxExpression SyntaxArena::parse(SyntaxTokens input) {
  const auto syntax = materialize(get(input));
  if (syntax->tokens.empty() ||
      syntax->tokens.back().kind == TokenKind::SEMICOLON)
    throw SyntaxError(
        "Expected exactly one expression without trailing tokens.");
  charge(1 + syntax->text.size() + syntax->tokens.size());
  Parser parser(syntax);
  std::shared_ptr<const Expr> expression = parser.parseExpression();
  check();
  if (!expression || parser.hadError())
    throw SyntaxError("Syntax does not parse as one complete expression.");
  return {session_, generation_,
          put({.category = SyntaxCategory::Expression,
               .syntax = syntax,
               .expression = std::move(expression)})};
}
SyntaxTokens SyntaxArena::splice(SyntaxExpression expression) {
  const auto syntax = materialize(get(expression));
  return {session_, generation_, put({.syntax = syntax})};
}
SealedSyntaxExpression SyntaxArena::seal(SyntaxExpression expression) const {
  const auto &node = get(expression);
  return {node.expression, node.syntax, expansionTrace_};
}
Diagnostic SyntaxArena::failure(SyntaxSpan primary, std::string message,
                                std::span<const SyntaxSpan> related) const {
  if (message.size() > 4096 || related.size() > 16)
    throw SyntaxError("Syntax diagnostic limit exceeded.");
  Diagnostic result =
      makeDiagnostic("GTI-S2124", DiagnosticPhase::Semantics,
                     get(primary).sourceSpan, std::move(message));
  for (auto location : related)
    result.related.push_back(
        {get(location).sourceSpan, "Related macro input."});
  result.related.insert(result.related.end(), expansionTrace_.begin(),
                        expansionTrace_.end());
  return result;
}
void SyntaxArena::reset() {
  nodes_.clear();
  // Reset invalidates handles, but never refunds the outer request budget.
  freshIdentities_.clear();
  if (generation_ == std::numeric_limits<std::size_t>::max())
    throw SyntaxError("Syntax session generation exhausted.");
  ++generation_;
}
} // namespace lang
