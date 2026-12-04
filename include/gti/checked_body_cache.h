#pragma once
#include "gti/semantic_core.h"
#include <map>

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
  std::vector<Guard> guards;
  std::vector<CheckedBodyNode> nodes;
  std::string identity;
  std::span<const CheckedBodyNode> instructionsFor(const ReturnStmt &) const;
};

class CheckedBodyCache {
public:
  std::optional<CheckedReturnBody> lookup(const FunctionInfo &,
                                          const SemanticModel &) const;
  std::optional<CheckedReturnBody>
  lookupForLowering(const FunctionInfo &, const SemanticModel &) const;
  void capture(const FunctionInfo &, const SemanticModel &, const HirBody &);
  std::string snapshot() const;
  void restore(std::string_view);
  std::size_t checkedHits = 0;
  void recordLowered(std::string_view name);
  std::size_t loweredHits = 0;
  std::vector<std::string> loweredNames;

private:
  // The key contains declaration identity, the current concrete signature
  // and the source-bound postfix recipe. The value is the checked HIR
  // recipe independently projected from the previous compilation.
  std::map<std::string, std::string, std::less<>> previous, used;
  std::size_t usedBytes = 0;
};
} // namespace lang
