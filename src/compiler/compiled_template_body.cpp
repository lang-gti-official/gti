#include "gti/compiled_template_body.h"
#include "gti/lexer.h"
#include "gti/parser.h"
#include "gti/source_graph.h"
#include "staged_syntax_identity.h"
#include <algorithm>
#include <climits>
#include <filesystem>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <type_traits>

namespace lang {
namespace {
[[noreturn]] void invalid(std::string_view message) {
  throw std::invalid_argument("compiled template: " + std::string(message));
}
constexpr std::size_t byteLimit = compiledTemplateSyntaxLimit;
constexpr std::string_view installedTemplateMagic = "gti.template-unit.6\n";
constexpr unsigned itemLimit = 65536;
// Syntax by its distance from one of its tokens.
struct Placed {
  const Token &from;
  LambdaSyntax &result;
  const ExpansionContext &context;
  // Each macro's expansion has a number that depends on all before it.
  std::map<std::uint32_t, std::size_t> expansions;
  // So does each place in its own file.
  std::map<std::size_t, std::size_t> starts = {}, ends = {};
  static std::size_t number(std::map<std::size_t, std::size_t> &known,
                            std::size_t at) {
    return known.try_emplace(at, known.size()).first->second;
  }
};
struct Output {
  std::string bytes;
  std::size_t limit = byteLimit;
  const StagedSyntaxOrigins *origins = nullptr;
  Placed *placed = nullptr;
  // Whether this is only to compare, and never to be read back.
  [[nodiscard]] bool compares() const { return origins || placed; }
  void number(std::size_t value) {
    if (value > UINT32_MAX || bytes.size() > limit - 4)
      invalid("field exceeds limit");
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
  }
  void text(std::string_view s, std::size_t maximum = byteLimit) {
    if (s.size() > maximum)
      invalid("field exceeds limit");
    number(s.size());
    if (s.size() > limit - bytes.size())
      invalid("payload exceeds limit");
    bytes.append(s);
  }
};
struct MacroSource {
  const std::string &declarations;
  std::optional<std::string> spelling;
  void restore(std::size_t start, std::string_view text) {
    if (!spelling)
      spelling = declarations;
    spelling->replace(start, text.size(), text);
  }
};
struct Input {
  std::string_view bytes;
  std::string path;
  std::size_t extent = byteLimit;
  unsigned nodes = 0;
  unsigned depth = 0;
  MacroSource *macroSource = nullptr;
  unsigned number() {
    if (bytes.size() < 4)
      invalid("truncated field");
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
      value |= static_cast<unsigned>(static_cast<unsigned char>(bytes[i]))
               << (8 * i);
    bytes.remove_prefix(4);
    return value;
  }
  std::string_view text(std::size_t maximum = byteLimit) {
    auto n = number();
    if (n > maximum || n > bytes.size())
      invalid("invalid field length");
    auto s = bytes.substr(0, n);
    bytes.remove_prefix(n);
    return s;
  }
  unsigned count() {
    auto n = number();
    if (n > itemLimit || n > bytes.size() / 4)
      invalid("invalid collection size");
    return n;
  }
  bool flag() {
    const auto n = number();
    if (n > 1)
      invalid("invalid optional field");
    return n != 0;
  }
  struct Level {
    Input &in;
    explicit Level(Input &in) : in(in) {
      if (++in.depth > 128 || ++in.nodes > itemLimit)
        invalid("body exceeds structural limits");
    }
    ~Level() { --in.depth; }
  };
};
template <class T> struct Optional : std::false_type {};
template <class T> struct Optional<std::optional<T>> : std::true_type {
  using Element = T;
};
template <class T> struct List : std::false_type {};
template <class T> struct List<std::vector<T>> : std::true_type {
  using Element = T;
};
void writeExpr(Output &, const Expr &);
void writeStmt(Output &, const Stmt &);
ExprPtr readExpr(Input &);
StmtPtr readStmt(Input &);
template <class T> void put(Output &, const T &);
template <class T> T get(Input &);
template <class... T> void fields(Output &out, const T &...values) {
  (put(out, values), ...);
}

void putType(Output &out, const TypeRef &t) {
  fields(out, t.name, t.arguments);
  out.number(bool(t.qualifiedOwner));
  if (t.qualifiedOwner)
    putType(out, *t.qualifiedOwner);
  fields(out, t.lifetimeArguments, t.referenceLifetime, t.lifetimeBinder,
         t.functionSignatureQualifier, t.packExpansion);
  out.number(t.nativeFunctionParameterCount      ? 1
             : t.functionSignatureParameterCount ? 2
                                                 : 0);
  if (t.nativeFunctionParameterCount || t.functionSignatureParameterCount)
    out.number(t.nativeFunctionParameterCount.value_or(
        t.functionSignatureParameterCount.value_or(0)));
  out.number(t.pointers.size());
  for (const auto &p : t.pointers)
    fields(out, p.star, p.pointeeConst);
  fields(out, t.arrayExtents, t.reference, t.referenceMutability);
  out.number(static_cast<unsigned>(t.genericArgumentSyntax));
  put(out, t.genericValueExpression);
}
TypeRef getType(Input &in) {
  Input::Level level(in);
  TypeRef t(get<NamePath>(in));
  t.arguments = get<std::vector<TypeRef>>(in);
  if (in.flag())
    t.qualifiedOwner = std::make_shared<TypeRef>(getType(in));
  t.lifetimeArguments = get<std::vector<TypeRef>>(in);
  t.referenceLifetime = get<std::optional<LifetimeArgument>>(in);
  t.lifetimeBinder = get<std::optional<LifetimeBinder>>(in);
  t.functionSignatureQualifier = get<std::optional<Token>>(in);
  t.packExpansion = get<std::optional<Token>>(in);
  const auto functionKind = in.number();
  if (functionKind) {
    const auto arity = in.number();
    if (functionKind > 2 || t.arguments.empty() ||
        arity != t.arguments.size() - 1)
      invalid("invalid function type arity");
    if (functionKind == 1)
      t.nativeFunctionParameterCount = arity;
    else
      t.functionSignatureParameterCount = arity;
  }
  for (unsigned n = in.count(); n; --n)
    t.pointers.push_back({get<Token>(in), get<std::optional<Token>>(in)});
  t.arrayExtents = get<std::vector<ArrayExtentExprPtr>>(in);
  t.reference = get<std::optional<Token>>(in);
  t.referenceMutability = get<std::optional<Token>>(in);
  const auto kind = in.number();
  if (kind > static_cast<unsigned>(GenericArgumentSyntax::UnresolvedIdentifier))
    invalid("invalid type argument kind");
  t.genericArgumentSyntax = static_cast<GenericArgumentSyntax>(kind);
  t.genericValueExpression = get<ArrayExtentExprPtr>(in);
  return t;
}
Token implicitToken(TokenKind kind, std::string spelling, const Token &anchor) {
  return {kind,        std::move(spelling), {},    anchor.position,
          anchor.line, anchor.source,       false, true};
}

void putPlace(Output &out, std::string_view source, std::size_t start,
              std::size_t end, int line) {
  auto &placed = *out.placed;
  auto &result = placed.result;
  const bool own = source == placed.from.source.text();
  out.number(own);
  if (own) {
    result.start = std::min(result.start, start);
    result.end = std::max(result.end, end);
    out.number(Placed::number(placed.starts, start));
    out.number(Placed::number(placed.ends, end));
  } else {
    out.text(source);
    out.number(start);
    out.number(static_cast<std::uint32_t>(line));
    out.number(end - start);
  }
}
void putPlaced(Output &out, const Token &token) {
  auto &expansions = out.placed->expansions;
  out.number(static_cast<unsigned>(token.kind));
  out.text(token.lexeme);
  const std::size_t size =
      token.sourceLength ? token.sourceLength : token.lexeme.size();
  if (token.source.text() == out.placed->from.source.text())
    out.placed->result.tokens.push_back({token.position, size, token.line});
  putPlace(out, token.source.text(), token.position, token.position + size,
           token.line);
  out.number(unsigned(token.generated) | unsigned(token.completion) << 1 |
             unsigned(token.proceduralSource) << 2 |
             unsigned(token.configurationFlagReference) << 3 |
             unsigned(token.configurationFlagDefined.value_or(false)) << 4 |
             unsigned(token.numericSuffix) << 8);
  if (token.expansion == 0) {
    out.number(0);
  } else {
    const auto [known, first] =
        expansions.try_emplace(token.expansion, expansions.size() + 1);
    out.number(known->second);
    if (first) {
      const auto context = out.placed->context(token.expansion);
      if (!context)
        invalid("an expansion with a context of its own");
      out.text(*context);
    }
  }
  out.number(token.literal.index());
  if (const auto *text = std::get_if<std::string>(&token.literal))
    out.text(*text);
  else if (const auto *number = std::get_if<std::uint64_t>(&token.literal))
    out.text(std::to_string(*number));
  if (token.kind == TokenKind::IDENTIFIER)
    out.placed->result.names.insert(token.lexeme);
}
template <class T> void put(Output &out, const T &value) {
  if constexpr (std::is_same_v<T, Token>) {
    if (out.placed)
      return putPlaced(out, value);
    if (out.origins)
      out.origins->token(value);
    else if (value.generated || value.completion || value.expansion ||
             value.configurationFlagReference)
      invalid("unsupported generated token");
    out.number(static_cast<unsigned>(value.kind));
    out.number(value.position);
    out.number(value.line);
    out.text(value.lexeme);
  } else if constexpr (std::is_same_v<T, NamePath>)
    put(out, value.segments);
  else if constexpr (std::is_same_v<T, LifetimeArgument>)
    fields(out, value.open, value.name, value.close);
  else if constexpr (std::is_same_v<T, LifetimeParameterSyntax>)
    fields(out, value.keyword, value.name);
  else if constexpr (std::is_same_v<T, LifetimeBinder>)
    fields(out, value.keyword, value.open, value.parameters, value.close);
  else if constexpr (std::is_same_v<T, TypeRef>)
    putType(out, value);
  else if constexpr (std::is_same_v<T, ArrayExtentExprPtr>) {
    out.number(value != nullptr);
    if (value)
      fields(out, value->token, value->left, value->right);
  } else if constexpr (std::is_same_v<T, ExprPtr> ||
                       std::is_same_v<T, StmtPtr>) {
    if (!value)
      invalid("missing required body operand");
    if constexpr (std::is_same_v<T, ExprPtr>)
      writeExpr(out, *value);
    else
      writeStmt(out, *value);
  } else if constexpr (std::is_same_v<T, LambdaCapture>) {
    fields(out, value.name, value.equal, value.borrow, value.mutKeyword);
    if (value.equal)
      put(out, value.initializer);
  } else if constexpr (std::is_same_v<T, Parameter>) {
    fields(out, value.type, value.name, value.pack);
    out.number(value.mutability == Mutability::Mutable);
    out.number(bool(value.defaultArgument));
    if (value.defaultArgument)
      fields(out, value.defaultArgument->equal,
             value.defaultArgument->expression);
  } else if constexpr (Optional<T>::value) {
    out.number(value.has_value());
    if (value)
      put(out, *value);
  } else if constexpr (List<T>::value) {
    out.number(value.size());
    for (const auto &item : value)
      put(out, item);
  } else
    static_assert(sizeof(T) == 0);
}
template <class T> T get(Input &in) {
  if constexpr (std::is_same_v<T, Token>) {
    const auto k = in.number(), pos = in.number(), line = in.number();
    auto spelling = in.text();
    if (k > static_cast<unsigned>(TokenKind::END_OF_FILE) || !line ||
        line > INT_MAX || pos > in.extent || spelling.size() > in.extent - pos)
      invalid("invalid token");
    Token token{static_cast<TokenKind>(k),
                std::string(spelling),
                {},
                pos,
                static_cast<int>(line),
                in.path};
    if (token.kind == TokenKind::INT_LITERAL ||
        token.kind == TokenKind::FLOAT_LITERAL ||
        token.kind == TokenKind::STRING_LITERAL ||
        token.kind == TokenKind::CHARACTER_LITERAL) {
      Lexer lexer;
      auto tokens = lexer.scan(token.lexeme);
      if (lexer.hadError() || tokens.size() != 2 ||
          tokens.front().kind != token.kind ||
          tokens.front().lexeme != spelling)
        invalid("invalid literal");
      token.literal = std::move(tokens.front().literal);
      token.numericSuffix = tokens.front().numericSuffix;
    }
    return token;
  } else if constexpr (std::is_same_v<T, NamePath>) {
    auto parts = get<std::vector<Token>>(in);
    if (parts.empty())
      invalid("empty name");
    return NamePath(std::move(parts));
  } else if constexpr (std::is_same_v<T, LifetimeArgument>)
    return {get<Token>(in), get<Token>(in), get<Token>(in)};
  else if constexpr (std::is_same_v<T, LifetimeParameterSyntax>)
    return {get<Token>(in), get<Token>(in)};
  else if constexpr (std::is_same_v<T, LifetimeBinder>)
    return {get<Token>(in), get<Token>(in),
            get<std::vector<LifetimeParameterSyntax>>(in), get<Token>(in)};
  else if constexpr (std::is_same_v<T, TypeRef>)
    return getType(in);
  else if constexpr (std::is_same_v<T, ArrayExtentExprPtr>) {
    if (!in.flag())
      return {};
    Input::Level level(in);
    auto tok = get<Token>(in);
    auto l = get<T>(in);
    auto r = get<T>(in);
    if (bool(l) != bool(r))
      invalid("incomplete array extent");
    return std::make_shared<ArrayExtentExpr>(std::move(l), std::move(tok),
                                             std::move(r));
  } else if constexpr (std::is_same_v<T, ExprPtr>)
    return readExpr(in);
  else if constexpr (std::is_same_v<T, StmtPtr>)
    return readStmt(in);
  else if constexpr (std::is_same_v<T, LambdaCapture>) {
    auto name = get<Token>(in);
    auto equal = get<std::optional<Token>>(in);
    auto borrow = get<std::optional<Token>>(in);
    auto mut = get<std::optional<Token>>(in);
    if ((equal && (equal->kind != TokenKind::EQUAL || borrow)) ||
        (borrow && borrow->kind != TokenKind::AMPERSAND) ||
        (mut && mut->kind != TokenKind::MUT) ||
        (name.kind != TokenKind::THIS && name.kind != TokenKind::IDENTIFIER) ||
        (name.kind == TokenKind::THIS && !borrow))
      invalid("invalid lambda capture");
    ExprPtr initializer;
    if (equal)
      initializer = get<ExprPtr>(in);
    else if (name.kind == TokenKind::THIS)
      initializer = std::make_unique<This>(name);
    else
      initializer = std::make_unique<Variable>(
          implicitToken(TokenKind::IDENTIFIER, name.lexeme, name));
    return {std::move(name), std::move(equal), std::move(initializer),
            std::move(borrow), std::move(mut)};
  } else if constexpr (std::is_same_v<T, Parameter>) {
    auto type = get<TypeRef>(in);
    auto name = get<Token>(in);
    auto pack = get<std::optional<Token>>(in);
    auto mutability = in.flag() ? Mutability::Mutable : Mutability::Immutable;
    std::optional<ParameterDefault> argument;
    if (in.flag()) {
      auto equal = get<Token>(in);
      if (equal.kind != TokenKind::EQUAL)
        invalid("invalid lambda parameter default");
      argument.emplace(std::move(equal), get<ExprPtr>(in));
    }
    return {std::move(type), std::move(name), mutability, std::move(pack),
            std::move(argument)};
  } else if constexpr (Optional<T>::value) {
    if (!in.flag())
      return {};
    return get<typename Optional<T>::Element>(in);
  } else if constexpr (List<T>::value) {
    T items;
    for (unsigned n = in.count(); n; --n)
      items.push_back(get<typename List<T>::Element>(in));
    return items;
  } else
    static_assert(sizeof(T) == 0);
}

// Constructor arguments are sequenced in the same order as the corresponding
// getters. This single schema is shared by the writer and reader.
template <class Node, auto... Getter> struct Shape {
  static void write(Output &out, const Node &node) {
    fields(out, (node.*Getter)()...);
  }
  static auto read(Input &in) {
    using Parts = std::tuple<std::remove_cvref_t<
        std::invoke_result_t<decltype(Getter), const Node &>>...>;
    Parts parts{get<std::remove_cvref_t<
        std::invoke_result_t<decltype(Getter), const Node &>>>(in)...};
    return std::apply(
        [](auto &&...fields) {
          return std::make_unique<Node>(std::move(fields)...);
        },
        std::move(parts));
  }
};
void writeOrigin(Output &out, const SourceSpan *s) {
  if (s && out.origins)
    out.origins->span(*s);
  out.number(s != nullptr);
  if (s && out.placed) {
    putPlace(out, s->source, s->start, s->end, s->line);
  } else if (s) {
    out.number(s->start);
    out.number(s->end);
    out.number(s->line);
  }
}
std::optional<SourceSpan> readOrigin(Input &in) {
  if (!in.flag())
    return {};
  auto start = in.number(), end = in.number(), line = in.number();
  if (start > end || end > in.extent || line == 0 || line > INT_MAX)
    invalid("invalid source span");
  return SourceSpan{in.path, start, end, static_cast<int>(line)};
}
// Only contiguous parser captures can be represented by a single lexical
// interval. Preserve trivia as well as tokens: it is observable to a macro.
SyntaxCapture lexicalCapture(std::string_view text, std::size_t start,
                             int firstLine, std::string_view path,
                             std::optional<std::size_t> sourceOpening) {
  Lexer lexer;
  std::string code(text);
  std::optional<ProceduralGroupScan> source;
  if (sourceOpening) {
    source =
        lexer.scanProceduralGroup(code, std::string(path), *sourceOpening,
                                  ProceduralInputKind::Source, CompileLimits{});
    if (source->problem != ProceduralGroupScan::Problem::None)
      invalid("invalid source macro syntax");
    // Validate the wrapper and its trivia independently of the chosen group.
    for (auto i = *sourceOpening + 1; i + 1 < source->offset; ++i)
      if (code[i] != '\n' && code[i] != '\r')
        code[i] = ' ';
  }
  auto tokens = lexer.scan(std::move(code), std::string(path));
  if (source) {
    const std::size_t first = *sourceOpening ? 1 : 0;
    if (tokens.size() != 3 + 2 * first ||
        (first && tokens.front().kind != TokenKind::LEFT_PAREN) ||
        tokens[first].kind != TokenKind::LEFT_BRACE ||
        tokens[first].position != *sourceOpening ||
        tokens[first + 1].kind != TokenKind::RIGHT_BRACE ||
        tokens[first + 1].position + 1 != source->offset)
      invalid("invalid source macro wrapper");
    auto &group = source->capture.tokens;
    auto where =
        tokens.erase(tokens.begin() + first, tokens.begin() + first + 2);
    tokens.insert(where, group.begin(), group.end());
  }
  if (lexer.hadError() || tokens.size() < 3 || tokens.size() > itemLimit)
    invalid("invalid captured macro syntax");
  tokens.pop_back();
  auto balanced = balancedSyntax(tokens, 0);
  if (!balanced.complete || balanced.end + 1 != tokens.size() ||
      (tokens.front().kind != TokenKind::LEFT_PAREN &&
       tokens.front().kind != TokenKind::LEFT_BRACE) ||
      tokens.front().position != 0 ||
      tokens.back().position + tokens.back().lexeme.size() != text.size())
    invalid("invalid macro argument delimiters");
  auto capture = captureSyntax(tokens, text);
  capture.start = start;
  for (std::size_t i = 0; i < capture.tokens.size(); ++i) {
    auto &token = capture.tokens[i];
    if (token.line - 1 > INT_MAX - firstLine)
      invalid("invalid macro line");
    token.position += start;
    token.line += firstLine - 1;
    capture.origins[i] = tokenSpan(token);
  }
  return capture;
}
void writeMacroCapture(Output &out, const Call &call) {
  put(out, call.macroBang());
  if (!call.macroBang()) {
    if (call.capturedArguments())
      invalid("unexpected call capture");
    return;
  }
  if (!call.capturedArguments() || !call.macroArgumentErrors().empty())
    invalid("unsupported macro capture with speculative argument diagnostics");
  const auto &capture = *call.capturedArguments();
  if (out.placed) {
    put(out, capture.tokens);
    out.text(capture.text);
    out.number(Placed::number(out.placed->starts, capture.start));
    out.number(capture.origins.size());
    for (const auto &origin : capture.origins)
      writeOrigin(out, &origin);
    out.number(capture.textRanges.size());
    for (const auto &[start, end] : capture.textRanges) {
      out.number(start);
      out.number(end);
    }
    return;
  }
  if (capture.tokens.empty())
    invalid("empty macro capture");
  const auto &start = capture.tokens.front();
  const std::size_t first = start.kind == TokenKind::LEFT_PAREN ? 1 : 0;
  std::optional<std::size_t> opening;
  if (capture.tokens.size() > first && capture.tokens[first].proceduralSource)
    opening = capture.tokens[first].position - capture.start;
  auto expected = lexicalCapture(capture.text, capture.start, start.line,
                                 start.source.text(), opening);
  if (expected.origins != capture.origins ||
      expected.textRanges != capture.textRanges ||
      expected.tokens.size() != capture.tokens.size())
    invalid("unsupported spliced macro capture");
  for (std::size_t i = 0; i < capture.tokens.size(); ++i) {
    const auto &token = capture.tokens[i];
    if (token.kind != expected.tokens[i].kind ||
        token.lexeme != expected.tokens[i].lexeme || token.generated ||
        token.proceduralSource != expected.tokens[i].proceduralSource ||
        token.expansion || token.configurationFlagReference || token.completion)
      invalid("unsupported transformed macro capture");
  }
  out.number(capture.start);
  // Zero is never a valid source line. It introduces an explicit source
  // group offset while retaining the existing token-only encoding.
  if (opening) {
    out.number(0);
    out.number(*opening);
  }
  out.number(start.line);
  out.text(capture.text);
}
void readMacroCapture(Input &in, Call &call) {
  auto bang = get<std::optional<Token>>(in);
  if (!bang)
    return;
  const auto start = in.number();
  auto line = in.number();
  std::optional<std::size_t> opening;
  if (!line) {
    opening = in.number();
    line = in.number();
  }
  auto text = in.text();
  if (bang->kind != TokenKind::BANG || !line || line > INT_MAX ||
      start > in.extent || text.size() > in.extent - start ||
      !call.leftParen() || call.leftParen()->position != start)
    invalid("invalid macro argument location");
  auto capture =
      lexicalCapture(text, start, static_cast<int>(line), in.path, opening);
  if (capture.tokens.front().kind != call.leftParen()->kind ||
      capture.tokens.back().kind != call.paren().kind ||
      capture.tokens.back().position != call.paren().position)
    invalid("invalid macro argument delimiters");
  if (in.macroSource)
    in.macroSource->restore(start, text);
  // The opening delimiter is one token of both.
  auto delimiter = *call.leftParen();
  delimiter.proceduralSource = capture.tokens.front().proceduralSource;
  call.setArgumentGeometry(std::move(delimiter), call.argumentCommas());
  call.setCapturedArguments(
      std::make_shared<SyntaxCapture>(std::move(capture)));
  call.setMacroBang(std::move(*bang));
}
void writeExpr(Output &out, const Expr &e) {
  out.number(static_cast<unsigned>(e.exprKind()));
  writeOrigin(out, e.writtenOrigin().get());
  if (const auto *u = exprAs<Unary>(&e)) {
    // A staged key also visits the synthetic dereference in a lowered
    // range binding. Its range owner is separate from the iterator operand.
    if (out.compares()) {
      out.number(bool(u->rangeObject()));
      if (u->rangeObject())
        put(out, u->rangeObject());
    } else if (u->rangeObject()) {
      invalid("unsupported range operand");
    }
  }
  switch (e.exprKind()) {
#define GTI_TEMPLATE_EXPR(N, ...)                                              \
  case ExprKind::N:                                                            \
    return Shape<N, __VA_ARGS__>::write(out, static_cast<const N &>(e));
#include "compiled_template_nodes.def"
#undef GTI_TEMPLATE_EXPR
  case ExprKind::Variable: {
    const auto &var = static_cast<const Variable &>(e);
    put(out, var.name());
    out.number(var.isReferencePattern());
    if (var.isReferencePattern())
      fields(out, *var.patternAuto(), *var.patternReference(),
             var.patternMutability());
    return;
  }
  case ExprKind::ConceptTest: {
    const auto &test = static_cast<const ConceptTest &>(e);
    const auto &application = test.application();
    if (application.memberRequirement || application.predicate)
      invalid("unsupported compound concept-test expression");
    fields(out, application.name, application.arguments,
           application.lifetimeArguments, test.close());
    return;
  }
  case ExprKind::MemberRequirement: {
    const auto &requirement = static_cast<const MemberRequirement &>(e);
    out.number(requirement.isExpressionRequirement());
    put(out, requirement.keyword());
    if (requirement.isExpressionRequirement()) {
      out.number(bool(requirement.iteration()));
      if (requirement.iteration())
        put(out, requirement.iteration());
      put(out, requirement.expression());
      out.number(requirement.inferredResult());
      const auto *iteration =
          stmtAs<RangeForStmt>(requirement.iteration().get());
      if (!requirement.inferredResult() &&
          !(iteration &&
            iteration->bindingType().name.last().kind == TokenKind::AUTO))
        put(out, requirement.result());
      fields(out, requirement.parameters(), requirement.bindings(),
             requirement.unsafeKeyword(), requirement.borrowedFrom());
    } else {
      fields(out, requirement.receiver(), requirement.binding(),
             requirement.receiverUse(), requirement.member(),
             requirement.result(), requirement.parameters(),
             requirement.bindings(), requirement.arguments(),
             requirement.unsafeKeyword());
    }
    return;
  }
  case ExprKind::Call: {
    const auto &call = static_cast<const Call &>(e);
    fields(out, call.callee(), call.typeArguments(), call.paren(),
           call.arguments(), call.leftParen(), call.argumentCommas(),
           call.lifetimeArguments());
    writeMacroCapture(out, call);
    return;
  }
  case ExprKind::LiteralExpr:
    return put(out, static_cast<const LiteralExpr &>(e).token());
    // No default: a new expression kind must be encoded here (and in
    // compiled_template_nodes.def or readExpr), or a package that uses it
    // silently falls back to source. -Wswitch makes the omission an error.
  }
  invalid("unsupported expression in compiled body");
}
ExprPtr readExpr(Input &in) {
  Input::Level level(in);
  const auto kind = in.number();
  auto span = readOrigin(in);
  ExprPtr expr;
  switch (kind) {
#define GTI_TEMPLATE_EXPR(N, ...)                                              \
  case static_cast<unsigned>(ExprKind::N):                                     \
    expr = Shape<N, __VA_ARGS__>::read(in);                                    \
    break;
#include "compiled_template_nodes.def"
#undef GTI_TEMPLATE_EXPR
  case static_cast<unsigned>(ExprKind::Variable): {
    auto name = get<Token>(in);
    if (!in.flag()) {
      expr = std::make_unique<Variable>(std::move(name));
      break;
    }
    auto pattern = get<Token>(in);
    auto ref = get<Token>(in);
    auto mut = get<std::optional<Token>>(in);
    if (pattern.kind != TokenKind::AUTO || ref.kind != TokenKind::AMPERSAND ||
        (mut && mut->kind != TokenKind::MUT))
      invalid("invalid reference binding pattern");
    expr = std::make_unique<Variable>(std::move(name), std::move(pattern),
                                      std::move(ref), std::move(mut));
    break;
  }
  case static_cast<unsigned>(ExprKind::ConceptTest): {
    ConceptApplication application{get<NamePath>(in),
                                   get<std::vector<TypeRef>>(in)};
    application.lifetimeArguments = get<std::vector<TypeRef>>(in);
    expr =
        std::make_unique<ConceptTest>(std::move(application), get<Token>(in));
    break;
  }
  case static_cast<unsigned>(ExprKind::MemberRequirement): {
    if (!in.flag()) {
      expr = Shape<MemberRequirement, &MemberRequirement::keyword,
                   &MemberRequirement::receiver, &MemberRequirement::binding,
                   &MemberRequirement::receiverUse, &MemberRequirement::member,
                   &MemberRequirement::result, &MemberRequirement::parameters,
                   &MemberRequirement::bindings, &MemberRequirement::arguments,
                   &MemberRequirement::unsafeKeyword>::read(in);
      break;
    }
    auto keyword = get<Token>(in);
    StmtPtr iteration = in.flag() ? get<StmtPtr>(in) : nullptr;
    auto *loop = stmtAs<RangeForStmt>(iteration.get());
    if (iteration && !loop)
      invalid("invalid iteration requirement");
    auto operand = get<ExprPtr>(in);
    bool inferred = in.flag();
    TypeRef result =
        inferred ? TypeRef(implicitToken(TokenKind::AUTO, "auto", keyword))
        : (loop && loop->bindingType().name.last().kind == TokenKind::AUTO)
            ? TypeRef(implicitToken(TokenKind::VOID, "void", loop->keyword()))
            : get<TypeRef>(in);
    auto parameters = get<std::vector<TypeRef>>(in);
    auto bindings = get<std::vector<Token>>(in);
    if (parameters.size() != bindings.size())
      invalid("invalid requirement binding count");
    auto unsafe = get<std::optional<Token>>(in);
    expr = std::make_unique<MemberRequirement>(
        std::move(keyword), std::move(operand), std::move(result),
        std::move(parameters), std::move(bindings), std::move(unsafe),
        get<std::optional<Token>>(in), std::move(iteration), inferred);
    break;
  }
  case static_cast<unsigned>(ExprKind::Call): {
    auto call = Shape<Call, &Call::callee, &Call::typeArguments, &Call::paren,
                      &Call::arguments>::read(in);
    auto open = get<std::optional<Token>>(in);
    auto commas = get<std::vector<Token>>(in);
    if ((!open && !commas.empty()) || commas.size() > call->arguments().size())
      invalid("invalid call geometry");
    if (open)
      call->setArgumentGeometry(std::move(*open), std::move(commas));
    call->setLifetimeArguments(get<std::vector<TypeRef>>(in));
    readMacroCapture(in, *call);
    expr = std::move(call);
    break;
  }
  case static_cast<unsigned>(ExprKind::LiteralExpr): {
    auto tok = get<Token>(in);
    Literal value = tok.literal;
    if (tok.kind == TokenKind::TRUE)
      value = true;
    else if (tok.kind == TokenKind::FALSE)
      value = false;
    else if (tok.kind == TokenKind::NULLPTR)
      value = nullptr;
    else if (std::holds_alternative<std::monostate>(value))
      invalid("expected literal");
    expr = std::make_unique<LiteralExpr>(std::move(tok), std::move(value));
    break;
  }
  default:
    invalid("unknown expression opcode");
  }
  if (auto *init = exprAs<DirectInitializer>(expr.get());
      init && !init->designators().empty() &&
      init->designators().size() != init->arguments().size())
    invalid("invalid designated initializer");
  if (span)
    expr->setWrittenOrigin(std::move(*span));
  return expr;
}
template <class Ptr> void putMaybe(Output &out, const Ptr &p) {
  out.number(bool(p));
  if (p)
    put(out, p);
}
template <class Ptr> Ptr getMaybe(Input &in) {
  return in.flag() ? get<Ptr>(in) : nullptr;
}
void writeCondition(Output &out, const CompileCondition &condition) {
  using Kind = CompileCondition::Kind;
  out.number(static_cast<unsigned>(condition.kind));
  switch (condition.kind) {
  case Kind::TargetComparison:
    fields(out, condition.token, condition.oper, condition.valueToken);
    return;
  case Kind::Build:
    put(out, condition.token);
    if (!BuildFacts{}.boolean(condition.token.lexeme).has_value())
      fields(out, condition.oper, condition.valueToken);
    return;
  case Kind::Defined:
    // A compiled template cannot resolve the flag at its original textual
    // position. A staging key only fingerprints already resolved syntax:
    // the origin callback includes the full token and its resolution.
    if (!out.origins || !condition.resolved ||
        condition.resolved != condition.token.configurationFlagDefined ||
        condition.flag != condition.token.lexeme)
      invalid("unsupported configuration flag inside compiled body");
    put(out, condition.token);
    return;
  case Kind::Not:
    put(out, condition.token);
    writeCondition(out, *condition.left);
    return;
  case Kind::And:
  case Kind::Or:
    put(out, condition.token);
    writeCondition(out, *condition.left);
    writeCondition(out, *condition.right);
    return;
  }
}
CompileCondition readCondition(Input &in) {
  Input::Level level(in);
  using Kind = CompileCondition::Kind;
  const auto kind = in.number();
  auto token = get<Token>(in);
  switch (kind) {
  case static_cast<unsigned>(Kind::Build): {
    if (token.kind != TokenKind::IDENTIFIER)
      invalid("invalid build property");
    if (BuildFacts{}.boolean(token.lexeme).has_value())
      return CompileCondition::build(std::move(token));
    auto op = get<Token>(in);
    auto value = get<Token>(in);
    if ((op.kind != TokenKind::EQUAL_EQUAL &&
         op.kind != TokenKind::BANG_EQUAL) ||
        !((token.lexeme == "profile" &&
           value.kind == TokenKind::STRING_LITERAL &&
           std::holds_alternative<std::string>(value.literal)) ||
          (token.lexeme == "optimization" &&
           value.kind == TokenKind::INT_LITERAL && value.lexeme.size() == 1 &&
           value.lexeme[0] >= '0' && value.lexeme[0] <= '3')))
      invalid("invalid build comparison");
    return CompileCondition::build(std::move(token), std::move(op),
                                   std::move(value));
  }
  case static_cast<unsigned>(Kind::TargetComparison): {
    auto prop = parseTargetProperty(token.lexeme);
    auto oper = get<Token>(in);
    auto value = get<Token>(in);
    const auto *literal = std::get_if<std::string>(&value.literal);
    if (!prop ||
        (oper.kind != TokenKind::EQUAL_EQUAL &&
         oper.kind != TokenKind::BANG_EQUAL) ||
        value.kind != TokenKind::STRING_LITERAL || !literal)
      invalid("invalid target condition");
    std::string expected = *literal;
    return CompileCondition::targetComparison(std::move(token), *prop,
                                              std::move(oper), std::move(value),
                                              std::move(expected));
  }
  case static_cast<unsigned>(Kind::Not):
    if (token.kind != TokenKind::BANG)
      invalid("invalid target negation");
    return CompileCondition::unary(Kind::Not, std::move(token),
                                   readCondition(in));
  case static_cast<unsigned>(Kind::And):
  case static_cast<unsigned>(Kind::Or): {
    const bool conjunction = kind == static_cast<unsigned>(Kind::And);
    if (token.kind != (conjunction ? TokenKind::AND : TokenKind::OR))
      invalid("invalid target condition operator");
    auto left = readCondition(in);
    return CompileCondition::binary(conjunction ? Kind::And : Kind::Or,
                                    std::move(left), std::move(token),
                                    readCondition(in));
  }
  default:
    invalid("invalid target condition kind");
  }
}
void writeStmt(Output &out, const Stmt &s) {
  // No default: a new statement kind is either encoded below or named here
  // as one a compiled body never holds. -Wswitch makes the omission an error,
  // instead of a package that silently falls back to source.
  switch (s.stmtKind()) {
  case StmtKind::BlockStmt:
  case StmtKind::ConditionalStmt:
  case StmtKind::ConstexprForStmt:
  case StmtKind::DoWhileStmt:
  case StmtKind::EmptyStmt:
  case StmtKind::ExpressionStmt:
  case StmtKind::ForStmt:
  case StmtKind::IfStmt:
  case StmtKind::LoopControlStmt:
  case StmtKind::RangeForStmt:
  case StmtKind::ReturnStmt:
  case StmtKind::StaticAssertDecl:
  case StmtKind::SwitchStmt:
  case StmtKind::UsingDecl:
  case StmtKind::VariableDecl:
  case StmtKind::WhileStmt:
    break;
  case StmtKind::StructuredBindingDecl:
    if (out.placed)
      break;
    invalid("unsupported structured binding in compiled body");
  case StmtKind::CompileErrorDirective:
    invalid("unsupported #error directive in compiled body");
  case StmtKind::AccessSpecifierDecl:
  case StmtKind::ClassDecl:
  case StmtKind::ConceptDecl:
  case StmtKind::ConformanceDecl:
  case StmtKind::ConstructorDecl:
  case StmtKind::DestructorDecl:
  case StmtKind::EnumDecl:
  case StmtKind::ExternCDecl:
  case StmtKind::FunctionDecl:
  case StmtKind::MutableFieldGroupDecl:
  case StmtKind::NamespaceAliasDecl:
  case StmtKind::NamespaceDecl:
  case StmtKind::TypeAliasDecl:
    invalid("unsupported declaration inside compiled body");
  }
  out.number(static_cast<unsigned>(s.stmtKind()));
  writeOrigin(out, s.extent() ? &*s.extent() : nullptr);
  if (auto *b = stmtAs<BlockStmt>(&s)) {
    fields(out, b->statements(), b->unsafeKeyword());
    return;
  }
  if (auto *r = stmtAs<ReturnStmt>(&s)) {
    put(out, r->keyword());
    putMaybe(out, r->value());
    return;
  }
  if (auto *e = stmtAs<ExpressionStmt>(&s)) {
    fields(out, e->expressionStart(), e->expression(), e->discardAttribute());
    return;
  }
  if (auto *v = stmtAs<VariableDecl>(&s)) {
    if (v->isStatic() || v->isThreadLocal() ||
        v->linkage() != LanguageLinkage::Gti ||
        !v->declarationAttributes().empty())
      invalid("unsupported local declaration");
    if (out.compares()) {
      if (v->nativeLinkName())
        invalid("unsupported staged local linkage");
      // Generated declarations can also occur inside the lowered loop body.
      out.number(v->isRangeBinding());
      out.number(v->isRangeOwner());
      out.number(v->isRangeIterator());
      out.number(v->isRangeElementOwner());
    } else if (v->isRangeBinding() || v->isRangeOwner() ||
               v->isRangeIterator() || v->isRangeElementOwner()) {
      invalid("unsupported local declaration");
    }
    out.number(v->isMutable());
    fields(out, v->type(), v->name());
    putMaybe(out, v->initializer());
    fields(out, v->constexprKeyword(), v->mutKeyword());
    return;
  }
  if (auto *f = stmtAs<IfStmt>(&s)) {
    fields(out, f->condition(), f->thenBranch());
    putMaybe(out, f->elseBranch());
    put(out, f->constexprKeyword());
    putMaybe(out, f->initializer());
    return;
  }
  if (auto *f = stmtAs<ForStmt>(&s)) {
    putMaybe(out, f->initializer());
    putMaybe(out, f->condition());
    putMaybe(out, f->increment());
    put(out, f->body());
    return;
  }
  if (auto *conditional = stmtAs<ConditionalStmt>(&s)) {
    put(out, conditional->directive());
    out.number(conditional->branches().size());
    for (const auto &branch : conditional->branches()) {
      out.number(branch.condition.has_value());
      if (branch.condition)
        writeCondition(out, *branch.condition);
      put(out, branch.statements);
    }
    return;
  }
  if (auto *loop = stmtAs<RangeForStmt>(&s)) {
    if (!loop->sourceBody() || !loop->ownerBinding() ||
        !loop->ownerBinding()->initializer())
      invalid("range loop lacks written operands");
    // It counts the loops of the whole file.
    if (!out.placed) {
      if (!loop->syntaxOrdinal())
        invalid("range loop lacks a parser identity");
      out.number(loop->syntaxOrdinal());
    }
    put(out, loop->keyword());
    out.number(loop->bindingMutability() == Mutability::Mutable);
    fields(out, loop->bindingType(), loop->bindingName(), loop->colon(),
           loop->ownerBinding()->initializer());
    writeStmt(out, *loop->sourceBody());
    putMaybe(out, loop->initializer());
    return;
  }
  if (auto *loop = stmtAs<ConstexprForStmt>(&s)) {
    fields(out, loop->constexprKeyword(), loop->forKeyword());
    out.number(loop->bindingMutability() == Mutability::Mutable);
    fields(out, loop->bindingType(), loop->bindingName(), loop->colon(),
           loop->sequence(), loop->body());
    return;
  }
  if (auto *loop = stmtAs<WhileStmt>(&s)) {
    fields(out, loop->condition(), loop->body());
    return;
  }
  if (auto *loop = stmtAs<DoWhileStmt>(&s)) {
    fields(out, loop->body(), loop->condition());
    return;
  }
  if (auto *control = stmtAs<LoopControlStmt>(&s))
    return put(out, control->keyword());
  if (auto *usingDecl = stmtAs<UsingDecl>(&s)) {
    fields(out, usingDecl->keyword(), usingDecl->target());
    out.number(usingDecl->opensNamespace());
    return;
  }
  if (auto *empty = stmtAs<EmptyStmt>(&s))
    return put(out, empty->semicolon());
  if (auto *parts = stmtAs<StructuredBindingDecl>(&s)) {
    fields(out, parts->autoKeyword(), parts->leftBracket());
    out.number(parts->bindings().size());
    for (const auto &binding : parts->bindings())
      writeStmt(out, binding);
    fields(out, parts->rightBracket(), parts->equal());
    putMaybe(out, parts->initializer());
    out.number(parts->isRangeProjection());
    return;
  }
  if (auto *choice = stmtAs<SwitchStmt>(&s)) {
    fields(out, choice->keyword(), choice->expression(),
           choice->closingBrace());
    putMaybe(out, choice->initializer());
    out.number(choice->arms().size());
    for (const auto &arm : choice->arms()) {
      out.number(arm.labels.size());
      for (const auto &label : arm.labels) {
        fields(out, label.keyword, label.colon);
        putMaybe(out, label.value);
      }
      put(out, arm.statements);
    }
    return;
  }
  if (auto *assertion = stmtAs<StaticAssertDecl>(&s)) {
    fields(out, assertion->keyword(), assertion->leftParen(),
           assertion->conditionStart(), assertion->condition(),
           assertion->comma(), assertion->messageToken(),
           assertion->rightParen(), assertion->semicolon());
    return;
  }
  invalid("unsupported statement inside compiled body");
}
StmtPtr readStmt(Input &in) {
  Input::Level level(in);
  const auto kind = in.number();
  auto span = readOrigin(in);
  StmtPtr stmt;
  switch (kind) {
  case static_cast<unsigned>(StmtKind::ConditionalStmt): {
    auto directive = get<Token>(in);
    std::vector<ConditionalBranch> branches;
    for (unsigned n = in.count(); n; --n) {
      std::optional<CompileCondition> condition;
      if (in.flag())
        condition = readCondition(in);
      else if (branches.empty() || n != 1)
        invalid("misplaced unconditional target branch");
      branches.push_back({std::move(condition), get<StmtList>(in)});
    }
    if (branches.empty())
      invalid("empty target conditional");
    stmt = std::make_shared<ConditionalStmt>(std::move(directive),
                                             std::move(branches));
    break;
  }
  case static_cast<unsigned>(StmtKind::RangeForStmt):
  case static_cast<unsigned>(StmtKind::ConstexprForStmt): {
    const bool compileTime =
        kind == static_cast<unsigned>(StmtKind::ConstexprForStmt);
    std::optional<Token> constexprKeyword;
    unsigned ordinal = 0;
    if (compileTime)
      constexprKeyword = get<Token>(in);
    else if (!(ordinal = in.number()))
      invalid("invalid range ordinal");
    auto keyword = get<Token>(in);
    const auto mutability =
        in.flag() ? Mutability::Mutable : Mutability::Immutable;
    auto type = get<TypeRef>(in);
    auto name = get<Token>(in);
    auto colon = get<Token>(in);
    if (keyword.kind != TokenKind::FOR || colon.kind != TokenKind::COLON ||
        name.kind != TokenKind::IDENTIFIER ||
        (constexprKeyword && constexprKeyword->kind != TokenKind::CONSTEXPR))
      invalid("invalid range syntax");
    auto range = get<ExprPtr>(in);
    auto body = get<StmtPtr>(in);
    if (compileTime)
      stmt = makeParsedConstexprFor(
          std::move(*constexprKeyword), std::move(keyword), mutability,
          std::move(type), std::move(name), std::move(colon), std::move(range),
          std::move(body));
    else
      stmt = makeParsedRangeFor(ordinal, std::move(keyword), mutability,
                                std::move(type), std::move(name),
                                std::move(colon), std::move(range),
                                std::move(body), getMaybe<StmtPtr>(in));
    break;
  }
  case static_cast<unsigned>(StmtKind::WhileStmt):
    stmt = Shape<WhileStmt, &WhileStmt::condition, &WhileStmt::body>::read(in);
    break;
  case static_cast<unsigned>(StmtKind::DoWhileStmt):
    stmt =
        Shape<DoWhileStmt, &DoWhileStmt::body, &DoWhileStmt::condition>::read(
            in);
    break;
  case static_cast<unsigned>(StmtKind::LoopControlStmt): {
    auto keyword = get<Token>(in);
    if (keyword.kind != TokenKind::BREAK && keyword.kind != TokenKind::CONTINUE)
      invalid("invalid loop control");
    stmt = std::make_shared<LoopControlStmt>(std::move(keyword));
    break;
  }
  case static_cast<unsigned>(StmtKind::UsingDecl): {
    auto keyword = get<Token>(in);
    auto target = get<NamePath>(in);
    const auto opens = in.flag();
    if (keyword.kind != TokenKind::USING || target.segments.empty() ||
        (!opens && target.segments.size() < 2))
      invalid("invalid using declaration");
    stmt = std::make_shared<UsingDecl>(std::move(keyword), std::move(target),
                                       opens);
    break;
  }
  case static_cast<unsigned>(StmtKind::EmptyStmt):
    stmt = Shape<EmptyStmt, &EmptyStmt::semicolon>::read(in);
    break;
  case static_cast<unsigned>(StmtKind::SwitchStmt): {
    auto keyword = get<Token>(in);
    auto subject = get<ExprPtr>(in);
    auto close = get<Token>(in);
    auto init = getMaybe<StmtPtr>(in);
    std::vector<SwitchArm> arms;
    for (unsigned n = in.count(); n; --n) {
      SwitchArm arm;
      for (unsigned m = in.count(); m; --m) {
        auto label = get<Token>(in);
        auto colon = get<Token>(in);
        auto value = getMaybe<ExprPtr>(in);
        if (keyword.kind == TokenKind::IF && !value) {
          if ((label.kind != TokenKind::ELSE &&
               label.kind != TokenKind::RIGHT_PAREN) ||
              colon.kind != TokenKind::RIGHT_PAREN)
            invalid("invalid if case fallback");
        } else {
          const auto separator = keyword.kind == TokenKind::IF
                                     ? TokenKind::EQUAL
                                     : TokenKind::COLON;
          const auto expectedLabel =
              value ? TokenKind::CASE : TokenKind::DEFAULT;
          if (label.kind != expectedLabel || colon.kind != separator)
            invalid("invalid switch label");
        }
        arm.labels.push_back(
            {std::move(label), std::move(value), std::move(colon)});
      }
      if (arm.labels.empty())
        invalid("missing switch label");
      arm.statements = get<StmtList>(in);
      arms.push_back(std::move(arm));
    }
    stmt = std::make_shared<SwitchStmt>(std::move(keyword), std::move(subject),
                                        std::move(arms), std::move(close),
                                        std::move(init));
    break;
  }
  case static_cast<unsigned>(StmtKind::StaticAssertDecl):
    stmt =
        Shape<StaticAssertDecl, &StaticAssertDecl::keyword,
              &StaticAssertDecl::leftParen, &StaticAssertDecl::conditionStart,
              &StaticAssertDecl::condition, &StaticAssertDecl::comma,
              &StaticAssertDecl::messageToken, &StaticAssertDecl::rightParen,
              &StaticAssertDecl::semicolon>::read(in);
    break;
  case static_cast<unsigned>(StmtKind::BlockStmt):
    stmt = Shape<BlockStmt, &BlockStmt::statements,
                 &BlockStmt::unsafeKeyword>::read(in);
    break;
  case static_cast<unsigned>(StmtKind::ExpressionStmt):
    stmt = Shape<ExpressionStmt, &ExpressionStmt::expressionStart,
                 &ExpressionStmt::expression,
                 &ExpressionStmt::discardAttribute>::read(in);
    break;
  case static_cast<unsigned>(StmtKind::ReturnStmt): {
    auto kw = get<Token>(in);
    stmt = std::make_shared<ReturnStmt>(std::move(kw), getMaybe<ExprPtr>(in));
    break;
  }
  case static_cast<unsigned>(StmtKind::IfStmt): {
    auto c = get<ExprPtr>(in);
    auto then = get<StmtPtr>(in);
    auto other = getMaybe<StmtPtr>(in);
    auto kw = get<std::optional<Token>>(in);
    stmt = std::make_shared<IfStmt>(std::move(c), std::move(then),
                                    std::move(other), std::move(kw),
                                    getMaybe<StmtPtr>(in));
    break;
  }
  case static_cast<unsigned>(StmtKind::ForStmt): {
    auto init = getMaybe<StmtPtr>(in);
    auto c = getMaybe<ExprPtr>(in);
    auto inc = getMaybe<ExprPtr>(in);
    stmt = std::make_shared<ForStmt>(std::move(init), std::move(c),
                                     std::move(inc), get<StmtPtr>(in));
    break;
  }
  case static_cast<unsigned>(StmtKind::VariableDecl): {
    const bool mut = in.flag();
    auto t = get<TypeRef>(in);
    auto name = get<Token>(in);
    auto init = getMaybe<ExprPtr>(in);
    auto kw = get<std::optional<Token>>(in);
    stmt = std::make_shared<VariableDecl>(
        mut ? Mutability::Mutable : Mutability::Immutable, std::move(t),
        std::move(name), std::move(init), std::nullopt, false, std::move(kw),
        false, false, get<std::optional<Token>>(in));
    break;
  }
  default:
    invalid("unknown statement opcode");
  }
  if (span)
    stmt->setExtent(std::move(*span));
  return stmt;
}
// Walk expression operands in the same schema as the codec. Lambda bodies
// have their own recipe, so only their capture/default expressions belong in
// the enclosing declaration. Any remaining interface lambdas cause rejection.
struct InterfaceLambdas {
  std::vector<Lambda *> nodes;
  void scan(const ExprPtr &expression) {
    if (!expression)
      return;
    if (auto lambda = exprAs<Lambda>(expression.get()))
      nodes.push_back(lambda);
    switch (expression->exprKind()) {
#define GTI_TEMPLATE_EXPR(N, ...)                                              \
  case ExprKind::N:                                                            \
    return scanShape<__VA_ARGS__>(static_cast<const N &>(*expression));
#include "compiled_template_nodes.def"
#undef GTI_TEMPLATE_EXPR
    case ExprKind::Call:
      return scanShape<&Call::callee, &Call::arguments>(
          static_cast<const Call &>(*expression));
    case ExprKind::MemberRequirement:
      scan(static_cast<const MemberRequirement &>(*expression).expression());
      break;
    case ExprKind::ConceptTest:
    case ExprKind::LiteralExpr:
    case ExprKind::Variable:
      break;
    }
  }
  template <class T> void scan(const T &) {}
  template <class T> void scan(const std::vector<T> &values) {
    for (const auto &value : values)
      scan(value);
  }
  void scan(const Parameter &parameter) {
    if (parameter.defaultArgument)
      scan(parameter.defaultArgument->expression);
  }
  void scan(const LambdaCapture &capture) { scan(capture.initializer); }
  template <auto... Field, class Node> void scanShape(const Node &node) {
    (scan((node.*Field)()), ...);
  }
};

// The parser deliberately gives both a conformance and its carrier namespace
// the same operation. Callers deduplicate those shared body pointers.
template <class Visit>
void walkDeclarations(std::span<const StmtPtr> declarations, Visit &visit,
                      InterfaceLambdas *lambdas) {
  for (const auto &decl : declarations) {
    auto block = [&](const auto &body) {
      if (body)
        visit(*body, body->extent() ? &*body->extent() : nullptr,
              body->statements());
    };
    if (auto *ns = stmtAs<NamespaceDecl>(decl.get()))
      walkDeclarations(ns->declarations(), visit, lambdas);
    else if (auto *cls = stmtAs<ClassDecl>(decl.get()))
      walkDeclarations(cls->members(), visit, lambdas);
    else if (auto *ext = stmtAs<ExternCDecl>(decl.get()))
      walkDeclarations(ext->declarations(), visit, lambdas);
    else if (auto *conf = stmtAs<ConformanceDecl>(decl.get()))
      walkDeclarations(conf->members(), visit, lambdas);
    else if (auto *group = stmtAs<MutableFieldGroupDecl>(decl.get()))
      walkDeclarations(group->members(), visit, lambdas);
    else if (auto *cfg = stmtAs<ConditionalStmt>(decl.get())) {
      for (const auto &arm : cfg->branches())
        walkDeclarations(arm.statements, visit, lambdas);
    } else if (auto *fn = stmtAs<FunctionDecl>(decl.get())) {
      // The parser generates an async entry's synchronous one again.
      if (fn->asyncProgramEntry())
        continue;
      block(fn->body());
      if (lambdas)
        lambdas->scan(fn->parameters());
    } else if (auto *ctor = stmtAs<ConstructorDecl>(decl.get())) {
      block(ctor->body());
      if (lambdas) {
        lambdas->scan(ctor->parameters());
        for (const auto &initializer : ctor->initializers())
          lambdas->scan(initializer.arguments);
      }
    } else if (auto *dtor = stmtAs<DestructorDecl>(decl.get()))
      block(dtor->body());
    else if (auto *var = stmtAs<VariableDecl>(decl.get())) {
      if (lambdas)
        lambdas->scan(var->initializer());
    } else {
      // No default: a new declaration kind must say whether it holds a body
      // (walked above) or has none to compile. -Wswitch enforces the choice.
      switch (decl->stmtKind()) {
      case StmtKind::AccessSpecifierDecl:
      case StmtKind::CompileErrorDirective:
      case StmtKind::ConceptDecl:
      case StmtKind::EmptyStmt:
      case StmtKind::EnumDecl:
      case StmtKind::NamespaceAliasDecl:
      case StmtKind::StaticAssertDecl:
      case StmtKind::TypeAliasDecl:
      case StmtKind::UsingDecl:
        break;
      case StmtKind::ClassDecl:
      case StmtKind::ConditionalStmt:
      case StmtKind::ConformanceDecl:
      case StmtKind::ConstructorDecl:
      case StmtKind::DestructorDecl:
      case StmtKind::ExternCDecl:
      case StmtKind::FunctionDecl:
      case StmtKind::MutableFieldGroupDecl:
      case StmtKind::NamespaceDecl:
      case StmtKind::VariableDecl:
        // Walked above.
        break;
      case StmtKind::BlockStmt:
      case StmtKind::ConstexprForStmt:
      case StmtKind::DoWhileStmt:
      case StmtKind::ExpressionStmt:
      case StmtKind::ForStmt:
      case StmtKind::IfStmt:
      case StmtKind::LoopControlStmt:
      case StmtKind::RangeForStmt:
      case StmtKind::ReturnStmt:
      case StmtKind::StructuredBindingDecl:
      case StmtKind::SwitchStmt:
      case StmtKind::WhileStmt:
        invalid("unsupported declaration in module interface");
      }
    }
  }
}
template <class Visit>
void forEachBody(std::span<const StmtPtr> declarations, Visit &visit) {
  for (auto &root : declarations) {
    InterfaceLambdas lambdas;
    walkDeclarations(std::span(&root, 1), visit,
                     root->interfaceLambdaCount() ? &lambdas : nullptr);
    std::set<std::size_t> locations;
    for (auto *lambda : lambdas.nodes) {
      auto span = lambda->interfaceBodySpan();
      if (!span)
        invalid("lambda lacks an interface body extent");
      locations.insert(span->start);
      visit(*lambda, span.get(), lambda->body());
    }
    if (locations.size() != root->interfaceLambdaCount())
      invalid("unsupported lambda in declaration context");
  }
}
} // namespace
CompiledTemplateModule
compileTemplateModule(std::span<const StmtPtr> declarations,
                      std::string_view source, const LifetimeNames &names,
                      std::span<const EmbeddedFile> embedded) {
  if (source.size() > byteLimit)
    invalid("module exceeds limit");
  if (names.completion)
    invalid("completion token in module lifetime metadata");
  CompiledTemplateModule module{std::string(source), {}, std::nullopt, names};
  // Conformance operations appear in both the conformance and its carrier
  // namespace. Those two declarations share exactly the same parsed body.
  std::set<const void *> visited;
  auto save = [&](const auto &body, const SourceSpan *extent,
                  const StmtList &statements) {
    if (!visited.insert(&body).second)
      return;
    if (!extent)
      invalid("body lacks a parsed extent");
    const auto &span = *extent;
    if (span.end > source.size() || span.end < span.start + 2 ||
        source[span.start] != '{' || source[span.end - 1] != '}')
      invalid("invalid method extent");
    Output out;
    put(out, statements);
    auto [entry, inserted] =
        module.bodies.try_emplace(span.start, std::move(out.bytes));
    if (!inserted && entry->second != out.bytes)
      invalid("inconsistent bodies at the same location");
    for (std::size_t i = span.start + 1; i < span.end - 1; ++i)
      if (module.declarations[i] != '\n')
        module.declarations[i] = ' ';
  };
  forEachBody(declarations, save);
  for (const auto &file : embedded) {
    if (!file.bytes || !file.error.empty())
      invalid("unavailable embedded input");
    module.embeddedFiles.push_back(
        {file.keyword, file.storageOffset, file.spelling, file.bytes});
  }
  verifyCompiledEmbeddedFiles(module, source);
  return module;
}
std::optional<std::string>
restoreTemplateBodies(std::span<const StmtPtr> declarations,
                      const CompiledTemplateModule &module,
                      std::string_view path) {
  std::set<const void *> visited;
  std::set<std::size_t> locations;
  MacroSource source{module.declarations, std::nullopt};
  auto load = [&](auto &body, const SourceSpan *extent,
                  const StmtList &original) {
    if (!visited.insert(&body).second)
      return;
    if (!extent || !original.empty())
      invalid("expected declaration-only method");
    locations.insert(extent->start);
    const auto found = module.bodies.find(extent->start);
    if (found == module.bodies.end())
      invalid("missing method recipe");
    Input in{found->second, std::string(path), module.declarations.size()};
    in.macroSource = &source;
    auto statements = get<StmtList>(in);
    if (!in.bytes.empty())
      invalid("trailing method data");
    body.restoreCompiledStatements(std::move(statements));
  };
  forEachBody(declarations, load);
  if (locations.size() != module.bodies.size())
    invalid("template declaration mismatch");
  return std::move(source.spelling);
}
void verifyCompiledEmbeddedFiles(const CompiledTemplateModule &module,
                                 std::string_view source) {
  if (module.embeddedFiles.empty())
    return;
  Lexer lexer;
  const auto tokens = lexer.scan(std::string(source));
  if (lexer.hadError())
    invalid("invalid embedded input lexical evidence");
  for (const auto &file : module.embeddedFiles) {
    const auto at =
        std::lower_bound(tokens.begin(), tokens.end(), file.keyword.position,
                         [](const Token &token, std::size_t position) {
                           return token.position < position;
                         });
    if (at == tokens.end() || std::distance(at, tokens.end()) < 4 ||
        at->position != file.keyword.position ||
        at->kind != TokenKind::EMBED_BYTES ||
        at->lexeme != file.keyword.lexeme || at->line != file.keyword.line ||
        (at != tokens.begin() && ((at - 1)->kind == TokenKind::DOT ||
                                  (at - 1)->kind == TokenKind::ARROW ||
                                  (at - 1)->kind == TokenKind::SCOPE)) ||
        (at + 1)->kind != TokenKind::LEFT_PAREN ||
        (at + 2)->kind != TokenKind::STRING_LITERAL ||
        (at + 3)->kind != TokenKind::RIGHT_PAREN)
      invalid("embedded input lacks a literal source site");
    const auto *spelling = std::get_if<std::string>(&(at + 2)->literal);
    if (!spelling || *spelling != file.spelling)
      invalid("embedded input path differs from lexical evidence");
  }
}

std::string encodeTemplateModule(const CompiledTemplateModule &module) {
  Output out{std::string(compiledTemplateMagic), compiledTemplateArchiveLimit};
  if (!module.installedSourceDigest.empty()) {
    if (module.installedSourceDigest.size() != 64 ||
        module.installedSourceDigest.find_first_not_of("0123456789abcdef") !=
            std::string::npos)
      invalid("invalid installed source identity");
    out.bytes = installedTemplateMagic;
    out.text(module.installedSourceDigest);
  }
  out.text(module.declarations);
  out.number(module.bodies.size());
  for (const auto &[position, body] : module.bodies) {
    out.number(position);
    out.text(body);
  }
  put(out, module.lifetimeNames.binders);
  out.number(module.lifetimeNames.uses.size());
  for (const auto &use : module.lifetimeNames.uses)
    fields(out, use.name, use.binder);
  put(out, module.lifetimeNames.unknown);
  if (out.bytes.size() > byteLimit)
    invalid("syntax metadata exceeds limit");
  if (module.embeddedFiles.size() > itemLimit)
    invalid("too many embedded input sites");
  out.number(module.embeddedFiles.size());
  std::map<std::size_t, const std::string *> storage;
  std::size_t total = 0;
  std::size_t previous = 0;
  std::map<std::string, std::size_t> spellings;
  bool first = true;
  for (const auto &file : module.embeddedFiles) {
    if (!file.bytes || file.keyword.kind != TokenKind::EMBED_BYTES ||
        file.keyword.lexeme != "embed_bytes" ||
        file.keyword.position >= module.declarations.size() ||
        (!first && file.keyword.position <= previous) ||
        file.storageOffset > file.keyword.position || file.spelling.empty() ||
        file.spelling.find('\0') != std::string::npos ||
        std::filesystem::path(file.spelling).has_root_path())
      invalid("invalid embedded input record");
    const auto [seen, inserted] =
        spellings.emplace(file.spelling, file.storageOffset);
    if (!inserted && seen->second != file.storageOffset)
      invalid("inconsistent embedded input snapshot");
    first = false;
    previous = file.keyword.position;
    put(out, file.keyword);
    out.number(file.storageOffset);
    out.text(file.spelling);
    if (file.storageOffset == file.keyword.position) {
      if (file.bytes->size() > compiledEmbeddedFileLimit ||
          file.bytes->size() > compiledEmbeddedTotalLimit - total)
        invalid("embedded inputs exceed limit");
      total += file.bytes->size();
      storage.emplace(file.storageOffset, file.bytes.get());
      out.text(*file.bytes, compiledEmbeddedFileLimit);
    } else {
      const auto found = storage.find(file.storageOffset);
      if (found == storage.end() || *found->second != *file.bytes)
        invalid("invalid embedded input storage alias");
    }
  }
  return std::move(out.bytes);
}
LifetimeNames
compiledTemplateLifetimeNames(const CompiledTemplateModule &module,
                              std::string_view path) {
  auto names = module.lifetimeNames;
  const TokenSourceName source{std::string(path)};
  for (auto &binder : names.binders)
    binder.source = source;
  for (auto &use : names.uses) {
    use.name.source = source;
    use.binder.source = source;
  }
  for (auto &unknown : names.unknown)
    unknown.source = source;
  return names;
}
CompiledTemplateModule decodeTemplateModule(std::string_view bytes) {
  const bool installed = bytes.starts_with(installedTemplateMagic);
  if (bytes.size() > compiledTemplateArchiveLimit ||
      (!installed && !bytes.starts_with(compiledTemplateMagic)))
    invalid("unsupported module recipe");
  const auto magic = installed ? installedTemplateMagic : compiledTemplateMagic;
  Input in{bytes.substr(magic.size()), {}};
  std::string digest;
  if (installed) {
    digest = in.text();
    if (digest.size() != 64 ||
        digest.find_first_not_of("0123456789abcdef") != std::string::npos)
      invalid("invalid installed source identity");
  }
  CompiledTemplateModule module{std::string(in.text()), {}};
  module.installedSourceDigest = std::move(digest);
  for (unsigned n = in.count(); n; --n) {
    auto pos = in.number();
    auto body = in.text();
    if (pos >= module.declarations.size() || module.declarations[pos] != '{' ||
        !module.bodies.emplace(pos, body).second)
      invalid("invalid method location");
  }
  in.extent = module.declarations.size();
  module.lifetimeNames.binders = get<std::vector<Token>>(in);
  for (unsigned n = in.count(); n; --n)
    module.lifetimeNames.uses.push_back({get<Token>(in), get<Token>(in)});
  module.lifetimeNames.unknown = get<std::vector<Token>>(in);
  if (bytes.size() - in.bytes.size() > byteLimit)
    invalid("syntax metadata exceeds limit");
  std::map<std::size_t, std::shared_ptr<const std::string>> storage;
  std::size_t total = 0;
  std::size_t previous = 0;
  std::map<std::string, std::size_t> spellings;
  bool first = true;
  for (unsigned n = in.count(); n; --n) {
    auto keyword = get<Token>(in);
    const auto offset = in.number();
    const auto spelling = in.text();
    if (keyword.kind != TokenKind::EMBED_BYTES ||
        keyword.lexeme != "embed_bytes" ||
        (!first && keyword.position <= previous) || offset > keyword.position ||
        spelling.empty() || spelling.find('\0') != std::string::npos ||
        std::filesystem::path(spelling).has_root_path())
      invalid("invalid embedded input record");
    const auto [seen, inserted] =
        spellings.emplace(std::string(spelling), offset);
    if (!inserted && seen->second != offset)
      invalid("inconsistent embedded input snapshot");
    first = false;
    previous = keyword.position;
    std::shared_ptr<const std::string> contents;
    if (offset == keyword.position) {
      const auto payload = in.text(compiledEmbeddedFileLimit);
      if (payload.size() > compiledEmbeddedTotalLimit - total)
        invalid("embedded inputs exceed limit");
      total += payload.size();
      contents = std::make_shared<const std::string>(payload);
      storage.emplace(offset, contents);
    } else {
      const auto found = storage.find(offset);
      if (found == storage.end())
        invalid("invalid embedded input storage alias");
      contents = found->second;
    }
    module.embeddedFiles.push_back({std::move(keyword), offset,
                                    std::string(spelling),
                                    std::move(contents)});
  }
  if (!in.bytes.empty())
    invalid("invalid method inventory");
  return module;
}
std::optional<std::string>
stagedSyntaxBytes(const Expr &expression, const StagedSyntaxOrigins &origins) {
  try {
    Output out;
    out.origins = &origins;
    writeExpr(out, expression);
    return std::move(out.bytes);
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
}
std::optional<std::string>
stagedSyntaxBytes(const Stmt &statement, const StagedSyntaxOrigins &origins) {
  try {
    Output out;
    out.origins = &origins;
    writeStmt(out, statement);
    return std::move(out.bytes);
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
}
std::optional<LambdaSyntax> lambdaSyntax(const Lambda &lambda,
                                         const ExpansionContext &context) {
  const auto &from = lambda.bracket();
  LambdaSyntax result{
      .start = from.position, .end = from.position, .line = from.line};
  Placed placed{
      .from = from, .result = result, .context = context, .expansions = {}};
  Output out;
  out.placed = &placed;
  try {
    writeExpr(out, lambda);
  } catch (const std::invalid_argument &) {
    return std::nullopt;
  }
  result.digest = llvm::toHex(
      llvm::BLAKE3::hash(llvm::arrayRefFromStringRef(out.bytes)), true);
  return result;
}
} // namespace lang
