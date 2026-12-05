#pragma once
#include "gti/semantic_core.h"
#include <array>
#include <map>
#include <unordered_set>

namespace lang {
class Expr;
class Get;
class FunctionDecl;
class ReturnStmt;
class SourceGraph;
enum class HirValueKind;
struct ProjectionInstruction {
  HirValueKind kind;
  ValueCategory category;
  AccessMode access;
  std::uint32_t traits;
};
struct InstanceProjectionProgram {
  std::array<ProjectionInstruction, 2> values;
  unsigned fieldInput;
  unsigned returnedValue;
};
// A checked, concrete receiver projection. References in this view belong only
// to the current parse, semantic database and lowering.
struct CheckedInstanceField {
  const FunctionDecl *function;
  const ReturnStmt *statement;
  const Get *member;
  SemanticType receiver;
  SemanticType type;
  SymbolId field;
  std::string key;
  std::optional<InstanceProjectionProgram> program;
};
class IfStmt;
struct FunctionInfo;
class SemanticModel;
struct HirBody;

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
  void bindSources(const SourceGraph &);
  static std::uint32_t traitIdentity(const SemanticTypeTraits &);
  static const Get *instanceFieldSource(const FunctionInfo &);
  std::optional<CheckedInstanceField>
  instanceField(const FunctionInfo &, const SemanticModel &,
                const SemanticType &receiver, bool restoring) const;
  bool matchesInstanceField(const CheckedInstanceField &,
                            const SemanticModel &) const;
  void captureInstanceField(const CheckedInstanceField &, const SemanticModel &,
                            const HirBody &);
  void keepInstanceField(const CheckedInstanceField &);
  std::size_t checkedInstanceFields = 0;
  std::size_t loweredInstanceFields = 0;
  std::size_t checkedHits = 0;

  std::size_t loweredHits = 0;

private:
  // The lookup key binds declaration dependencies and body-relative syntax.
  std::map<std::string, std::string, std::less<>> previous, used;
  std::unordered_set<std::string> savedNames;
  struct UnitIdentity {
    std::uint64_t source, syntax;
    bool trusted;
  };
  std::unordered_map<std::string, UnitIdentity> units;
  std::size_t usedBytes = 0;
  void keep(std::string key, std::string payload);
};
} // namespace lang
