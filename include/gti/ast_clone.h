#pragma once

#include "gti/ast.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>

namespace lang {

[[nodiscard]] CompileCondition
cloneCompileCondition(const CompileCondition &condition);

// Deep copies of body-level AST. Semantic analysis records facts by node
// identity, so a construct whose body is analysed more than once with
// different meaning (`constexpr for`) gives every analysis its own copy.
//
// Tokens, spans, and type references are copied as they are, so diagnostics
// on a copy point at the source the user wrote. Declaration kinds that only
// make sense at namespace or class scope (functions, classes, enums,
// concepts, aliases, namespaces, extern blocks) are not cloned: `cloneStmt`
// returns nullptr for them and the caller reports the limitation.
struct AstCloneResult {
  StmtPtr statement;
  // Maps original nodes to their copies for constructs that hold raw
  // cross-references (range-for bindings, constexpr-for element bindings).
  std::unordered_map<const Stmt *, const Stmt *> statements;
  std::unordered_map<const Expr *, const Expr *> expressions;
};

// Compiler-owned hygienic expansions may replace an expression (or a final
// pack expansion in an argument list) before cloning its children. Returning
// no replacement preserves the ordinary deep-copy path. The token callback
// retains a separate expansion identity and source provenance for each copy.
struct AstCloneOptions {
  std::function<ExprPtr(const Expr &)> expression;
  std::function<std::optional<ExprList>(const PackExpansion &)> pack;
  std::function<Token(const Token &)> token;
  // Sees each type that the copy contains, as it is written. This and `token`
  // get the original's own nodes, the names and arguments of its types, too.
  std::function<void(const TypeRef &)> type;
  // Whether to leave out a branch of an `if constexpr`.
  std::function<bool(const Stmt &)> discarded;
  // Copies only the branch of each `#if` that this target compiles.
  const TargetInfo *target = nullptr;
  // Applied to each copied macro-argument capture after its tokens, for the
  // source facts a capture keeps beside them (origins and start).
  std::function<void(SyntaxCapture &)> capture;
  // Applied to the extent of each copied statement and to where each copied
  // expression was written.
  std::function<void(SourceSpan &)> span;
};

// `expansion`, when nonzero, is stamped on every copied token
// (Token::expansion) so the copy's declarations get identities of their own.
[[nodiscard]] AstCloneResult cloneStmt(const Stmt &statement,
                                       std::uint32_t expansion = 0);
[[nodiscard]] AstCloneResult cloneStmt(const Stmt &statement,
                                       std::uint32_t expansion,
                                       const AstCloneOptions &options);
[[nodiscard]] ExprPtr cloneExpr(const Expr &expression,
                                std::uint32_t expansion = 0);
[[nodiscard]] ExprPtr cloneExpr(const Expr &expression, std::uint32_t expansion,
                                const AstCloneOptions &options);

} // namespace lang
