#pragma once
#include "gti/semantic_core.h"
#include <map>
#include <unordered_set>

namespace lang {
class Expr;
class ReturnStmt;
class IfStmt;
struct FunctionInfo;
class SemanticModel;
struct HirBody;
enum class HirValueKind;

// A source-bound view of a portable checked return expression. Edges are
// positions in this function, never identities from the producing compiler.
struct CheckedBodyNode {
  // Slots 0..31 name explicit value parameters.
  static constexpr unsigned receiverInput = 32;
  static constexpr unsigned literalInput = 33;
  const Expr *source;
  HirValueKind kind;
  SemanticType type;
  std::optional<TokenKind> operation;
  std::vector<unsigned> operands;
  std::optional<unsigned> parameter;
};
struct CheckedReturnBody {
  struct Guard {
    const IfStmt *branch;
    const ReturnStmt *taken;
    unsigned lastNode;
  };
  const ReturnStmt *statement;
  std::size_t appliedReturns = 0;
  std::vector<Guard> guards;
  std::vector<CheckedBodyNode> nodes;
  std::string diskKey;
  std::span<const CheckedBodyNode> instructionsFor(const ReturnStmt &) const;
};

class CheckedBodyCache {
public:
  std::optional<CheckedReturnBody> lookup(const FunctionInfo &,
                                          const SemanticModel &) const;
  std::optional<CheckedReturnBody> lookupForLowering(const FunctionInfo &,
                                                     const SemanticModel &);
  void capture(const FunctionInfo &, const SemanticModel &, const HirBody &);
  std::string snapshot() const;
  void restore(std::string_view);
  std::size_t checkedHits = 0;

  std::size_t loweredHits = 0;

private:
  // The lookup key binds declaration dependencies and body-relative syntax.
  std::map<std::string, std::string, std::less<>> previous, used;
  std::unordered_set<std::string> savedNames;
  std::size_t usedBytes = 0;
  void keep(std::string key, std::string payload);
};
} // namespace lang
