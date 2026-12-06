#pragma once

#include "gti/mir.h"
#include "gti/semantic_dependency_bodies.h"

#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace lang {
namespace driver::detail {
struct VerifiedUnitQueries;
}

// Request-local bridge from a locally authenticated project snapshot to
// concrete discovery. Restored inputs never confer verification authority.
class DependencyBodies {
public:
  struct Cursor {
    HirValueId value;
    HirStatementId statement;
    HirBindingId binding;
    PlaceDomain domain;
  };
  struct Target {
    DependencyCallContracts::Signature signature;
    SemanticType owner;
    std::vector<SemanticType> types;
    std::vector<CompileTimeValue> values;
    bool closed() const {
      return types.empty() && values.empty() && owner.arguments.empty() &&
             owner.valueArguments.empty();
    }
  };
  struct Definition {
    MirBody body;
    MirEffectSummary effects;
    bool mayRaise = true;
  };
  using Enqueue =
      std::function<HirFunctionInstanceId(const Target &, const SourceSpan &)>;

  void begin(const SemanticModel &);
  const DependencyCallContracts &callContracts() const { return contracts; }
  bool restore(HirFunctionInstance &, const HirProgram &, const SemanticModel &,
               Cursor &, const Enqueue &);
  const Definition *definition(HirFunctionInstanceId) const;
  std::size_t hits() const { return restored.size(); }
  std::size_t deferredHits() const { return deferred; }
  std::size_t callingHits() const { return calling; }
  std::size_t borrowingHits() const { return borrowing; }
  MirProgramEffectSummaries loweringEffects(const MirProgram &) const;
  static SourceSpan callSite(const Call &);

private:
  friend struct driver::detail::VerifiedUnitQueries;
  struct Edge {
    HirFunctionInstanceId original{};
    std::string key;
    SourceSpan site;
  };
  struct Record {
    Target target;
    std::vector<Edge> calls;
    std::string bytes;
  };
  std::unordered_set<SourceUnitId> dependencies;
  std::size_t deferred = 0;
  std::size_t calling = 0;
  std::size_t borrowing = 0;
  std::unordered_map<std::string, Record> previous;
  DependencyCallContracts contracts;
  std::unordered_map<HirFunctionInstanceId, Definition> restored;
  std::string key(const Target &, const SemanticModel &) const;
  void prune(const SemanticModel *);
  std::string snapshot(const HirProgram &, const MirProgram &,
                       const SemanticModel &) const;
  void load(std::string_view);
};
} // namespace lang
