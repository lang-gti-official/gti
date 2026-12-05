#pragma once

#include <functional>
#include <optional>
#include <string>

namespace lang {
class Expr;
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
} // namespace lang
