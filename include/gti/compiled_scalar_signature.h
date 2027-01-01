#pragma once

#include "gti/semantic_model.h"
#include <span>
#include <string>
#include <string_view>

namespace lang {
// Complete contract for a whole-reference result tied to one formal argument.
// No transfer/drop is attached to the reference itself; the caller owns loans.
struct CompiledBorrowContract {
  BorrowOriginKind origin = BorrowOriginKind::None;
  std::size_t parameter = 0;
  AccessMode access = AccessMode::ReadOnly;
  friend bool operator==(const CompiledBorrowContract &,
                         const CompiledBorrowContract &) = default;
};
// Process-independent callable metadata. Function keys identify overloads;
// the result completes the callable ABI contract without changing identity.
struct CompiledScalarSignature {
  std::string key;
  SemanticType result = SemanticType::Int32;
  std::string typeMetadata;
  std::string resultRecipe;
  CompiledBorrowContract borrow;
  FunctionCodegenAttributes codegenAttributes;
  // Verified across the concrete call graph. Explicit argument loans still
  // apply.
  bool noAmbientStorage = false;
  // `RegionRelations::positions` of a function that the RFC 0021 check accepted
  // and that requires nothing of its callers beyond its signature. Empty if
  // the producer could not tell. One that requires more is not exported.
  std::string relationPositions = {};
  friend bool operator==(const CompiledScalarSignature &,
                         const CompiledScalarSignature &) = default;
};

[[nodiscard]] bool isCompiledScalarValueType(const SemanticType &);
[[nodiscard]] bool isCompiledScalarResultType(const SemanticType &);
// Canonical GTI source spelling for the validated scalar interface profile.
[[nodiscard]] std::string_view compiledScalarTypeSpelling(const SemanticType &);
// Validate the structural borrow contract independently of source emission.
void validateCompiledBorrowContract(const SemanticType &result,
                                    std::span<const SemanticType> parameters,
                                    const CompiledBorrowContract &);
// Emit one validated declaration using ordinary source borrow annotations.
[[nodiscard]] std::string
compiledInterfaceCallableSource(const CompiledScalarSignature &);
} // namespace lang
