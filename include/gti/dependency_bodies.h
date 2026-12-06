#pragma once

#include "gti/mir.h"
#include "gti/semantic_dependency_bodies.h"

#include <unordered_map>
#include <unordered_set>

namespace lang {
namespace driver::detail {
struct VerifiedUnitQueries;
}

// A request-local bridge from a locally authenticated project snapshot to
// concrete discovery. Only the driver can supply rows. A restored definition
// is a lowering input, never a verification result.
class DependencyBodies {
public:
  struct Cursor {
    HirValueId value;
    HirStatementId statement;
    HirBindingId binding;
    PlaceDomain domain;
  };

  void begin();
  const DependencyCallContracts &callContracts() const { return contracts; }
  bool restore(HirFunctionInstance &, const HirProgram &, const SemanticModel &,
               Cursor &);
  const MirBody *body(HirFunctionInstanceId) const;
  std::size_t hits() const { return restored.size(); }
  std::size_t deferredHits() const { return deferred; }

private:
  friend struct driver::detail::VerifiedUnitQueries;
  std::unordered_set<SourceUnitId> dependencies;
  std::size_t deferred = 0;
  std::unordered_map<std::string, std::string> previous;
  DependencyCallContracts contracts;
  std::unordered_map<HirFunctionInstanceId, MirBody> restored;
  std::string key(const HirFunctionInstance &, const HirProgram &,
                  const SemanticModel &) const;
  std::string snapshot(const HirProgram &, const MirProgram &,
                       const SemanticModel &) const;
  void load(std::string_view);
};
} // namespace lang
