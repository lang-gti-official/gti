#pragma once

#include "gti/semantic_model.h"

namespace lang {

// Scheduling evidence from unchanged source closures. The declaration pass
// independently computes these contracts before any body is admitted.
class DependencyCallContracts {
public:
  struct Signature {
    SourceUnitId unit{};
    std::size_t position{};
    FunctionId function{};
    SemanticType result;
    std::vector<SemanticType> parameters;
    BorrowOriginKind origin{};
    bool explicitOrigin{};
    std::size_t parameter{};
    AccessMode access{};
    std::vector<std::size_t> suppliers;
    std::vector<BorrowedFieldOrigin> fields;
    std::optional<FunctionBorrowDependencySummary> complete;

    template <class F> bool matchesBorrow(const F &fn) const {
      return origin == fn.returnBorrowOrigin &&
             explicitOrigin == fn.explicitReturnBorrowOrigin &&
             parameter == fn.returnBorrowParameter &&
             access == fn.returnBorrowAccess &&
             suppliers == fn.returnBorrowParameters &&
             fields == fn.returnBorrowFields &&
             complete == fn.completeReturnBorrow && !fn.returnBorrowPlace &&
             !fn.ownedPointeeProjection && !fn.restoresReferenceResult &&
             fn.restoredBorrowFields.empty() && !fn.dependentTextReturn &&
             fn.ownerlessTextParameters.empty() &&
             fn.ownerlessTextFields.empty() && fn.publishedTextFields.empty();
    }
  };

  [[nodiscard]] bool pending(SourceUnitId unit, FunctionId id,
                             const FunctionDecl &decl) const {
    const auto it = candidates.find(id);
    return it != candidates.end() && it->second.unit == unit &&
           it->second.position == decl.name().position && !decl.isConstexpr() &&
           !decl.name().generated && !decl.name().expansion;
  }

  [[nodiscard]] bool matches(const FunctionInfo &fn) const {
    const auto it = candidates.find(fn.id);
    return it != candidates.end() && it->second.result == fn.returnType &&
           it->second.parameters == fn.parameterTypes &&
           it->second.matchesBorrow(fn);
  }

private:
  friend class DependencyBodies;
  std::unordered_map<FunctionId, Signature> candidates;
};
} // namespace lang
