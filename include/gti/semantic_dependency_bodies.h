#pragma once

#include "gti/semantic_model.h"

namespace lang {

// Scheduling evidence from closed definitions in this request's unchanged
// source closures. This never gives semantics access to the stored MIR.
class DependencyCallContracts {
public:
  [[nodiscard]] bool pending(SourceUnitId unit, FunctionId id,
                             const FunctionDecl &decl) const {
    const auto it = candidates.find(id);
    return it != candidates.end() && it->second.first == unit &&
           it->second.second == decl.name().position && !decl.isConstexpr() &&
           !decl.name().generated && !decl.name().expansion;
  }

private:
  friend class DependencyBodies;
  std::unordered_map<FunctionId, std::pair<SourceUnitId, std::size_t>>
      candidates;
};
} // namespace lang
