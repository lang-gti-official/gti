#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lang {
class SemanticModel;
struct FunctionInfo;
[[nodiscard]] std::string packageBorrowContract(const FunctionInfo &);
struct SymbolRecord;
class SourceGraph;
[[nodiscard]] std::string packageStorageKey(const SourceGraph &,
                                            const SymbolRecord &);
class HirProgram;

// Dense indexes are snapshot-local lookup handles only. A nonempty entry is a
// versioned structural digest. Missing or ambiguous identities must never
// select a cross-build record or alias a different executable body.
struct PersistentInstanceIdentities {
  std::vector<std::string> classes, functions, constructors, destructors,
      lambdas, enums;
};

[[nodiscard]] PersistentInstanceIdentities
persistentInstanceIdentities(const SemanticModel &, const HirProgram &);

// For an edit's class inventory only. Unlike a symbol identity, this also
// distinguishes the stored environments of closures at the same position.
[[nodiscard]] std::vector<std::string>
applicationClassShapes(const SemanticModel &, const HirProgram &);
// The same for each payload enum: its variants and what they hold. Empty for
// an integral enum and for one that cannot be named.
[[nodiscard]] std::vector<std::string>
applicationEnumShapes(const SemanticModel &, const HirProgram &);

// Lookup before body demand and again at the lowering boundary. Only concrete
// identities whose call contract can be reconstructed without a body qualify.
class PackageInstanceKeys {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  PackageInstanceKeys(const SemanticModel &, const HirProgram &);
  ~PackageInstanceKeys();
  [[nodiscard]] std::string symbol(std::string_view package, std::size_t id);
  // A constructor with no borrowed result, or a destructor. A type the
  // compiler itself must see constructed or destroyed has no symbol.
  [[nodiscard]] std::string constructor(std::string_view package,
                                        std::size_t id);
  [[nodiscard]] std::string destructor(std::string_view package,
                                       std::size_t id);
};
} // namespace lang
