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
  BodyOwner
};

struct FunctionReceiptIdentities;
inline constexpr char structureReceiptTag = 'S', loanReceiptTag = 'L';
std::string stagedSourceKey(const SourceUnit &, std::string_view);
// How many bodies were analysed first decides the number of a local. The key
// and the archive of a staged program number its locals by where the HIR first
// uses them.
struct StagedLocals {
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
