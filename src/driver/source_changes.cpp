#include "source_changes.h"

#include "gti/ast.h"
#include "gti/lexer.h"
#include "gti/parser.h"
#include "gti/syntax_capture.h"

#include <algorithm>
#include <set>

namespace lang::driver::detail {
namespace {

class Reader {
public:
  explicit Reader(SourceText &source) : source(source) {
    for (const auto &token : source.tokens)
      if (isDirectiveToken(token.kind))
        directiveLines.insert(token.line);
  }

  void read(const StmtList &items, const std::string &scope, bool member,
            bool generic) {
    for (const auto &item : items) {
      if (!item)
        continue;
      if (const auto *function = stmtAs<FunctionDecl>(item.get())) {
        if (function->body())
          add({.unnamed = function->operatorName().has_value(),
               .method = member || function->definitionOwner(),
               .dispatched = function->isVirtual() || function->isOverride() ||
                             function->isPure(),
               .generic = generic || !function->genericParameters().empty() ||
                          (function->definitionOwner() &&
                           !function->definitionOwner()->arguments.empty()),
               .constant = function->isConstexpr(),
               .macro = function->isMacro() || function->isProceduralMacro(),
               .foreign = function->linkage() == LanguageLinkage::C},
              function->name(), *function->body(), scope);
      } else if (const auto *constructor =
                     stmtAs<ConstructorDecl>(item.get())) {
        if (constructor->body())
          add({.initializers = initializers(*constructor, items),
               .initializerUses = initializerUses(*constructor),
               .method = true,
               .constructor = true,
               .generic = generic || !constructor->genericParameters().empty(),
               .constant = constructor->isConstexpr()},
              constructor->name(), *constructor->body(), scope);
      } else if (const auto *destructor = stmtAs<DestructorDecl>(item.get())) {
        if (destructor->body())
          add({.method = true, .destructor = true, .generic = generic},
              destructor->name(), *destructor->body(), scope);
      } else if (const auto *space = stmtAs<NamespaceDecl>(item.get())) {
        read(space->declarations(), scope + space->name().lexeme + "::", false,
             generic);
      } else if (const auto *owner = stmtAs<ClassDecl>(item.get())) {
        read(owner->members(), scope + owner->name().lexeme + "::", true,
             generic || !owner->genericParameters().empty() ||
                 !owner->genericArgumentPatterns().empty() ||
                 owner->isExactSpecialization());
      } else if (const auto *choice = stmtAs<ConditionalStmt>(item.get())) {
        // Two branches can write the same function.
        const auto outer = branch;
        const auto name = " #if " + std::to_string(++choices) + ".";
        for (std::size_t at = 0; at < choice->branches().size(); ++at) {
          branch = outer + name + std::to_string(at);
          read(choice->branches()[at].statements, scope, member, generic);
        }
        branch = outer;
      }
    }
  }

private:
  static bool literal(TokenKind kind) {
    return kind == TokenKind::STRING_LITERAL ||
           kind == TokenKind::CHARACTER_LITERAL ||
           kind == TokenKind::INT_LITERAL || kind == TokenKind::FLOAT_LITERAL;
  }

  // Numbers and what computes with them.
  static bool plain(TokenKind kind) {
    using enum TokenKind;
    switch (kind) {
    case INT_LITERAL:
    case FLOAT_LITERAL:
    case CHARACTER_LITERAL:
    case TRUE:
    case FALSE:
    case LEFT_PAREN:
    case RIGHT_PAREN:
    case LEFT_BRACE:
    case RIGHT_BRACE:
    case COMMA:
    case PLUS:
    case MINUS:
    case STAR:
    case SLASH:
    case PERCENT:
    case EQUAL_EQUAL:
    case BANG_EQUAL:
    case LESS:
    case LESS_EQUAL:
    case GREATER:
    case GREATER_EQUAL:
    case AND:
    case OR:
    case QUESTION:
    case COLON:
      return true;
    default:
      return false;
    }
  }

  // Whether a variable is declared as one, not as a pointer or a reference.
  bool number(const Token &name) const {
    const auto at = std::ranges::lower_bound(source.tokens, name.position, {},
                                             &Token::position);
    if (at == source.tokens.begin() || at == source.tokens.end())
      return false;
    const auto type = std::prev(at)->kind;
    return type >= TokenKind::INT && type <= TokenKind::CHAR;
  }

  std::string initializers(const ConstructorDecl &constructor,
                           const auto &members) const {
    std::string text;
    if (!constructor.body()->extent())
      return text;
    const auto &tokens = source.tokens;
    const auto at = [&](std::size_t position) {
      return std::ranges::lower_bound(tokens, position, {}, &Token::position);
    };
    std::set<std::string_view> numbers, fields;
    for (const auto &parameter : constructor.parameters())
      if (!parameter.pack && number(parameter.name))
        numbers.insert(parameter.name.lexeme);
    for (const auto &member : members)
      if (const auto *field =
              member ? stmtAs<VariableDecl>(member.get()) : nullptr;
          field && number(field->name()))
        fields.insert(field->name().lexeme);
    const auto block = at(constructor.body()->extent()->start);
    const auto &rows = constructor.initializers();
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto &target = rows[i].target.name.segments;
      const auto first = at(target.front().position);
      const auto value = std::next(at(target.back().position));
      const auto last =
          i + 1 < rows.size()
              ? at(rows[i + 1].target.name.segments.front().position)
              : block;
      const bool computes =
          (target.size() == 1 && fields.contains(target.front().lexeme)) ||
          std::all_of(value, last, [&](const Token &token) {
            return plain(token.kind) || numbers.contains(token.lexeme);
          });
      for (auto token = first; token != last; ++token)
        if (computes && token >= value &&
            (plain(token->kind) || literal(token->kind) ||
             numbers.contains(token->lexeme)))
          continue;
        else
          text += (literal(token->kind)
                       ? "#" + std::to_string(unsigned(token->kind)) + ":" +
                             std::to_string(unsigned(token->numericSuffix))
                       : token->lexeme) +
                  " ";
      if (computes)
        text += "# ";
    }
    if (block != tokens.end() && std::next(block) != tokens.end() &&
        std::next(block)->kind == TokenKind::RIGHT_BRACE)
      text += "}";
    return text;
  }

  std::set<std::string, std::less<>>
  initializerUses(const ConstructorDecl &constructor) const {
    std::set<std::string, std::less<>> uses;
    const auto &initializers = constructor.initializers();
    if (initializers.empty() || !constructor.body()->extent())
      return uses;
    std::set<std::string_view> parameters;
    for (const auto &parameter : constructor.parameters())
      parameters.insert(parameter.name.lexeme);
    std::set<std::size_t> targets;
    for (const auto &initializer : initializers)
      for (const auto &segment : initializer.target.name.segments)
        targets.insert(segment.position);
    const auto &tokens = source.tokens;
    const auto first = std::ranges::lower_bound(tokens, *targets.begin(), {},
                                                &Token::position);
    const auto last = std::ranges::lower_bound(
        tokens, constructor.body()->extent()->start, {}, &Token::position);
    // What a macro makes of its input is not known here.
    const bool expands = std::any_of(first, last, [](const Token &token) {
      return token.kind == TokenKind::BANG;
    });
    for (auto token = first; token != last; ++token) {
      if (token->kind != TokenKind::IDENTIFIER)
        continue;
      if (!expands) {
        if (targets.contains(token->position))
          continue;
        const auto before =
            token == first ? TokenKind::COLON : std::prev(token)->kind;
        if (parameters.contains(token->lexeme) && before != TokenKind::DOT &&
            before != TokenKind::ARROW && before != TokenKind::SCOPE)
          continue;
      }
      uses.insert(token->lexeme);
    }
    return uses;
  }

  void add(SourceFunction function, const Token &name, const BlockStmt &body,
           const std::string &scope) {
    if (!body.extent())
      return;
    const auto &tokens = source.tokens;
    const auto at =
        std::ranges::lower_bound(tokens, name.position, {}, &Token::position);
    if (at == tokens.end() || at->position != name.position)
      return;
    function.name = name.lexeme;
    function.position = name.position;
    function.body = function.block = body.extent()->start;
    function.end = body.extent()->end;
    auto first = at;
    for (; first != tokens.begin(); --first) {
      const auto &before = *std::prev(first);
      if (before.kind == TokenKind::SEMICOLON ||
          before.kind == TokenKind::LEFT_BRACE ||
          before.kind == TokenKind::RIGHT_BRACE ||
          directiveLines.contains(before.line))
        break;
      if (before.kind == TokenKind::COLON &&
          std::prev(first) != tokens.begin()) {
        const auto kind = std::prev(first, 2)->kind;
        if (kind == TokenKind::PUBLIC || kind == TokenKind::PRIVATE ||
            kind == TokenKind::PROTECTED)
          break;
      }
    }
    function.start = first->position;
    if (function.constructor) {
      int depth = 0;
      for (auto token = at; token != tokens.end(); ++token) {
        if (token->kind == TokenKind::LEFT_PAREN)
          ++depth;
        else if (token->kind == TokenKind::RIGHT_PAREN)
          --depth;
        else if (depth == 0 && token->position >= function.body)
          break;
        else if (depth == 0 && token->kind == TokenKind::COLON) {
          function.body = token->position;
          break;
        }
      }
    }
    function.signature = scope;
    for (auto token = first;
         token != tokens.end() && token->position < function.body; ++token)
      function.signature += " " + token->lexeme;
    function.signature += branch;
    source.functions.push_back(std::move(function));
  }

  SourceText &source;
  std::set<int> directiveLines;
  std::string branch;
  std::size_t choices = 0;
};

// A token outside function bodies, or a whole body.
struct Piece {
  const Token *token = nullptr;
  const SourceFunction *body = nullptr;
};

std::vector<Piece> piecesOf(const SourceText &source,
                            const std::set<const SourceFunction *> &without) {
  std::vector<Piece> result;
  auto function = source.functions.begin();
  for (const auto &token : source.tokens) {
    if (token.kind == TokenKind::END_OF_FILE)
      break;
    while (function != source.functions.end() &&
           token.position >= function->end)
      ++function;
    if (function == source.functions.end() ||
        token.position < function->start) {
      result.push_back({.token = &token});
    } else if (!without.contains(&*function)) {
      if (token.position < function->body)
        result.push_back({.token = &token});
      else if (token.position == function->body)
        result.push_back({.body = &*function});
    }
  }
  return result;
}

// An empty spelling means there is no argument group. Failure to recover a
// written group instead makes the edit ineligible.
std::optional<std::string_view> macroArgument(std::span<const Token> tokens,
                                              std::size_t bang,
                                              std::string_view text) {
  if (bang + 1 >= tokens.size() ||
      (tokens[bang + 1].kind != TokenKind::LEFT_PAREN &&
       tokens[bang + 1].kind != TokenKind::LEFT_BRACE))
    return std::string_view{};
  const auto group = balancedSyntax(tokens, bang + 1);
  if (!group.complete)
    return std::nullopt;
  const auto start = tokens[bang + 1].position;
  const auto &close = tokens[group.end];
  if (start > close.position || close.position > text.size() ||
      close.lexeme.size() > text.size() - close.position)
    return std::nullopt;
  return text.substr(start, close.position + close.lexeme.size() - start);
}

bool sameMacroArgument(std::span<const Token> before, std::size_t oldBang,
                       std::string_view beforeText,
                       std::span<const Token> after, std::size_t newBang,
                       std::string_view afterText) {
  const auto oldArgument = macroArgument(before, oldBang, beforeText);
  const auto newArgument = macroArgument(after, newBang, afterText);
  return oldArgument && newArgument && *oldArgument == *newArgument;
}

// Constructor initializers are grouped with their constructor's body by
// piecesOf, but callers can depend on what the initializer does.
std::span<const Token> initializerTokens(std::span<const Token> tokens,
                                         const SourceFunction &function) {
  const auto begin =
      std::ranges::lower_bound(tokens, function.body, {}, &Token::position);
  const auto end =
      std::ranges::lower_bound(tokens, function.block, {}, &Token::position);
  return {begin, end};
}

bool sameInitializerMacros(std::span<const Token> before,
                           std::string_view beforeText,
                           std::span<const Token> after,
                           std::string_view afterText) {
  const auto fixed = [](const Token &token) {
    return token.kind == TokenKind::BANG || token.proceduralSource;
  };
  if (std::ranges::none_of(before, fixed) && std::ranges::none_of(after, fixed))
    return true;
  if (before.size() != after.size())
    return false;
  for (std::size_t i = 0; i < before.size(); ++i) {
    if (before[i].kind != after[i].kind ||
        before[i].proceduralSource != after[i].proceduralSource)
      return false;
    if (before[i].kind == TokenKind::BANG &&
        !sameMacroArgument(before, i, beforeText, after, i, afterText))
      return false;
  }
  return true;
}

std::span<const Token> bodyTokens(const SourceText &source,
                                  const SourceFunction &function) {
  const auto begin = std::ranges::lower_bound(source.tokens, function.body, {},
                                              &Token::position);
  const auto end = std::ranges::lower_bound(source.tokens, function.end, {},
                                            &Token::position);
  return {begin, end};
}

// Space and comments between tokens are not code. A macro sees those in its
// argument.
bool sameCode(const SourceText &before, const SourceFunction &function,
              std::string_view beforeText, const SourceText &after,
              const SourceFunction &now, std::string_view afterText) {
  return std::ranges::equal(
      bodyTokens(before, function), bodyTokens(after, now),
      [&](const Token &left, const Token &right) {
        return left.kind == right.kind && left.lexeme == right.lexeme &&
               left.numericSuffix == right.numericSuffix &&
               left.proceduralSource == right.proceduralSource &&
               (left.kind != TokenKind::BANG ||
                sameMacroArgument(before.tokens, &left - before.tokens.data(),
                                  beforeText, after.tokens,
                                  &right - after.tokens.data(), afterText));
      });
}

int linesBefore(std::string_view text, std::size_t end) {
  return static_cast<int>(std::ranges::count(text.substr(0, end), '\n'));
}

} // namespace

const SourceFunction *SourceText::find(std::size_t position) const {
  const auto found =
      std::ranges::find(functions, position, &SourceFunction::position);
  return found == functions.end() ? nullptr : &*found;
}

const SourceFunction *SourceText::around(std::size_t position) const {
  const auto next =
      std::ranges::upper_bound(functions, position, {}, &SourceFunction::start);
  if (next == functions.begin())
    return nullptr;
  const auto &function = *std::prev(next);
  return position == function.position ||
                 (function.body <= position && position < function.end)
             ? &function
             : nullptr;
}

std::optional<SourceText>
readSource(const std::string &text, const std::string &path,
           std::span<const std::size_t> proceduralSourceGroups) {
  SourceText result;
  std::size_t previous = 0;
  for (std::size_t i = 0; i < proceduralSourceGroups.size(); ++i) {
    const auto position = proceduralSourceGroups[i];
    if (position >= text.size() || text[position] != '{' ||
        (i != 0 && position <= previous))
      return std::nullopt;
    previous = position;
  }
  Lexer lexer;
  lexer.setErrorLimit(1);
  std::vector<std::size_t> selected;
  lexer.selectProceduralSource(
      [&](const std::vector<Token> &, std::size_t) {
        const auto position = lexer.scanOffset();
        if (!std::ranges::binary_search(proceduralSourceGroups, position))
          return false;
        selected.push_back(position);
        return true;
      },
      CompileLimits{});
  result.tokens = lexer.scan(text, path);
  if (lexer.hadError() || !std::ranges::equal(selected, proceduralSourceGroups))
    return std::nullopt;
  result.proceduralSourceGroups.assign(proceduralSourceGroups.begin(),
                                       proceduralSourceGroups.end());
  // The loader takes a module's header.
  auto parsed = result.tokens;
  const std::size_t exported = parsed.front().kind == TokenKind::EXPORT;
  if (exported < parsed.size() && parsed[exported].kind == TokenKind::MODULE) {
    const auto end =
        std::ranges::find(parsed, TokenKind::SEMICOLON, &Token::kind);
    if (end == parsed.end())
      return std::nullopt;
    result.moduleEnd = end->position + 1;
    parsed.erase(parsed.begin(), std::next(end));
  }
  // And its flags. Both branches of a condition are read.
  std::set<int> flagLines;
  for (const auto &token : parsed)
    if (token.kind == TokenKind::HASH_DEFINE ||
        token.kind == TokenKind::HASH_UNDEF)
      flagLines.insert(token.line);
  std::erase_if(parsed, [&](const Token &token) {
    return token.kind != TokenKind::END_OF_FILE &&
           flagLines.contains(token.line);
  });
  Parser parser(std::move(parsed), text);
  const auto program = parser.parse();
  if (parser.hadError())
    return std::nullopt;
  Reader(result).read(program.declarations(), "", false, false);
  std::ranges::sort(result.functions, {}, &SourceFunction::start);
  for (std::size_t i = 1; i < result.functions.size(); ++i)
    if (result.functions[i].start < result.functions[i - 1].end)
      return std::nullopt;
  return result;
}

int lineAt(std::string_view text, std::size_t position) {
  return linesBefore(text, position) + 1;
}

std::optional<std::size_t> endOfLine(std::string_view text, std::size_t line) {
  std::size_t at = 0;
  for (; line > 1; --line) {
    at = text.find('\n', at);
    if (at == std::string_view::npos)
      return std::nullopt;
    ++at;
  }
  const auto end = std::min(text.find('\n', at), text.size() - 1);
  return at < text.size() ? std::optional(end) : std::nullopt;
}

std::optional<SourceChange> compareSources(const SourceText &before,
                                           std::string_view beforeText,
                                           const SourceText &after,
                                           std::string_view afterText) {
  SourceChange result;
  std::map<std::string_view, const SourceFunction *> old;
  for (const auto &function : before.functions)
    if (!old.emplace(function.signature, &function).second)
      return std::nullopt;
  std::set<const SourceFunction *> added, removed;
  std::set<std::string_view> seen;
  for (const auto &function : after.functions) {
    if (!seen.insert(function.signature).second)
      return std::nullopt;
    if (old.erase(function.signature) == 0) {
      added.insert(&function);
      result.added.push_back(function);
    }
  }
  for (const auto &[signature, function] : old) {
    removed.insert(function);
    result.removed.push_back(*function);
  }
  const auto oldPieces = piecesOf(before, removed);
  const auto newPieces = piecesOf(after, added);
  if (oldPieces.size() != newPieces.size())
    return std::nullopt;
  bool continues = false;
  const auto move = [&](std::size_t start, std::size_t end, std::size_t now,
                        int lines) {
    const auto bytes =
        static_cast<std::ptrdiff_t>(now) - static_cast<std::ptrdiff_t>(start);
    if (continues && result.moved.back().bytes == bytes &&
        result.moved.back().lines == lines)
      result.moved.back().end = end;
    else
      result.moved.push_back(
          {.start = start, .end = end, .lines = lines, .bytes = bytes});
    continues = true;
  };
  for (std::size_t i = 0; i < oldPieces.size(); ++i) {
    const auto &[token, body] = oldPieces[i];
    const auto &[newToken, newBody] = newPieces[i];
    if ((token == nullptr) != (newToken == nullptr))
      return std::nullopt;
    if (token) {
      if (token->kind != newToken->kind || token->lexeme != newToken->lexeme ||
          token->numericSuffix != newToken->numericSuffix ||
          token->proceduralSource != newToken->proceduralSource)
        return std::nullopt;
      // Compare surviving calls at their matched token positions. Removed
      // declarations cannot supply arguments for a different declaration.
      if (token->kind == TokenKind::BANG &&
          !sameMacroArgument(before.tokens, token - before.tokens.data(),
                             beforeText, after.tokens,
                             newToken - after.tokens.data(), afterText))
        return std::nullopt;
      move(token->position, token->position + token->lexeme.size(),
           newToken->position, newToken->line - token->line);
      continue;
    }
    if (body->signature != newBody->signature)
      return std::nullopt;
    result.kept.emplace(body->position, newBody->position);
    if (beforeText.substr(body->body, body->end - body->body) ==
        afterText.substr(newBody->body, newBody->end - newBody->body)) {
      // Text equality alone does not prove that an imported macro still
      // selects the same input grammar for a call inside this body.
      const auto groups = [](const SourceText &source,
                             const SourceFunction &function) {
        std::vector<std::size_t> offsets;
        auto at = std::ranges::lower_bound(source.proceduralSourceGroups,
                                           function.body);
        for (; at != source.proceduralSourceGroups.end() && *at < function.end;
             ++at)
          offsets.push_back(*at - function.body);
        return offsets;
      };
      if (groups(before, *body) != groups(after, *newBody))
        return std::nullopt;
      move(body->body, body->end, newBody->body,
           linesBefore(afterText, newBody->body) -
               linesBefore(beforeText, body->body));
    } else if (sameCode(before, *body, beforeText, after, *newBody,
                        afterText)) {
      result.respaced.insert(body->position);
      // What follows a token moves with it.
      const auto tokens = bodyTokens(before, *body);
      const auto newTokens = bodyTokens(after, *newBody);
      for (std::size_t at = 0; at < tokens.size(); ++at)
        move(tokens[at].position,
             at + 1 < tokens.size() ? tokens[at + 1].position : body->end,
             newTokens[at].position, newTokens[at].line - tokens[at].line);
    } else {
      result.edited.push_back(newBody->position);
      if (body->initializers != newBody->initializers ||
          (body->constructor &&
           !sameInitializerMacros(
               initializerTokens(before.tokens, *body), beforeText,
               initializerTokens(after.tokens, *newBody), afterText)))
        result.initializers.push_back(newBody->position);
      continues = false;
    }
  }
  return result;
}

} // namespace lang::driver::detail
