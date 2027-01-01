#pragma once

#include "gti/semantic_model.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>

namespace lang {
class Expr;
class Lambda;
class Stmt;
struct Token;
struct SourceSpan;
// Add the tokens and spans to the identity of this process's parsed tree.
// Ordinary compiled templates encode positions relative to one source unit.
struct StagedSyntaxOrigins {
  std::function<void(const Token &)> token;
  std::function<void(const SourceSpan &)> span;
};
std::optional<std::string> stagedSyntaxBytes(const Expr &,
                                             const StagedSyntaxOrigins &);
std::optional<std::string> stagedSyntaxBytes(const Stmt &,
                                             const StagedSyntaxOrigins &);

// Everything that the parser and the macros made of a lambda, wherever it is
// written: a build that finds the same digest has the same lambda, with
// other space or comments between its tokens at most.
struct LambdaSyntax {
  std::string digest;
  // The names in it.
  std::set<std::string> names;
  // The bytes of its file that its parts lie in.
  std::size_t start = 0;
  std::size_t end = 0;
  int line = 0;
  // Its tokens in that file, in the order that the digest has them.
  std::vector<WrittenLambda::Token> tokens;
};
// Says what names mean in a macro's expansion, wherever it is used. Nothing if
// that depends on more than its text.
using ExpansionContext =
    std::function<std::optional<std::string>(std::uint32_t expansion)>;
// Nothing for a lambda with a part that has no such form.
[[nodiscard]] std::optional<LambdaSyntax>
lambdaSyntax(const Lambda &, const ExpansionContext &);
} // namespace lang
