#pragma once

#include <string>
#include <vector>

namespace lang {
class SemanticModel;
class HirProgram;

// Dense indexes are snapshot-local lookup handles only. A nonempty entry is a
// versioned structural digest. Missing or ambiguous identities must never
// select a cross-build record or alias a different executable body.
struct PersistentInstanceIdentities {
  std::vector<std::string> classes, functions, constructors, destructors,
      lambdas;
};

[[nodiscard]] PersistentInstanceIdentities
persistentInstanceIdentities(const SemanticModel &, const HirProgram &);
} // namespace lang
