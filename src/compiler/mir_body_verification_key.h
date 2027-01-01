#pragma once

#include "gti/mir.h"

#include <unordered_map>
#include <vector>

namespace lang {
struct MirCarrierFlow;
struct SourceUnit;
} // namespace lang
namespace lang::mir_detail {
// IDs in these spaces are allocated per program. Only their logical names
// cross a compilation boundary. MIR block, instruction, value, loan and drop
// numbers remain exact and are never translated.
enum class ReceiptSpace {
  Source,
  Site,
  Symbol,
  Class,
  Enum,
  Function,
  ClassInstance,
  FunctionInstance,
  Constructor,
  Destructor,
  Binding,
  Body,
  Raw,
  AggregateIdentity,
  ProjectionSelection,
  Value,
  Statement,
  Values,
  Carrier,
  BodyOwner,
  // These fields remain exact numbers for existing receipts and archives.
  // Only producer evidence normalizes the complete program's external IDs.
  HostSource,
  HostSymbol,
  HostClass,
  HostEnum,
  HostFunction,
  HostAlias,
  HostExpansion,
  HostParameter,
  HostLambda,
  HostSelection
};

struct FunctionReceiptIdentities;
inline constexpr char structureReceiptTag = 'S', loanReceiptTag = 'L';
inline constexpr std::size_t functionReceiptBytes = 33;
std::string stagedSourceKey(const SourceUnit &, std::string_view);
void stagedMacroDefinitions(SourceUnit &, std::string_view,
                            const std::vector<Token> &, const StmtList &);
// How many bodies were analysed first decides the number of a local, and of a
// function that none of them used. The key and the archive of a staged program
// number both by where the HIR first uses them.
struct StagedLocals {
  static bool local(SymbolKind kind) {
    return kind == SymbolKind::LocalVariable || kind == SymbolKind::Parameter ||
           kind == SymbolKind::LambdaCapture;
  }
  static bool function(SymbolKind kind) {
    return kind == SymbolKind::Function || kind == SymbolKind::Method ||
           kind == SymbolKind::Operator;
  }
  std::unordered_map<SymbolId, std::size_t> numbers;
  std::vector<SymbolId> symbols;
};
std::string stagedInputKey(const HirProgram &hir,
                           const FailureMetadata &metadata,
                           const SourceGraph &graph, const SemanticModel &model,
                           StagedLocals &locals);
std::string
functionBodyVerificationKey(const MirBody &body, const MirProgram *program,
                            const FunctionReceiptIdentities *identities);
// The same body contents, compared across a saved proof instead of a receipt.
// A restored proof uses one snapshot for the program and its place domain.
std::string functionBodyBindingKey(const MirBody &body,
                                   const MirProgram &program);
std::string
functionLoanVerificationKey(std::string_view structuralKey, const MirBody &body,
                            const MirProgram *program,
                            const MirCarrierFlow &carried,
                            const FunctionReceiptIdentities *identities);
bool immutableStaticLoan(const MirBody &body, MirLoanId id,
                         const MirProgram *program);
bool isStaticTextSymbol(const MirProgram *program, SymbolId symbol);
bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program);
} // namespace lang::mir_detail
