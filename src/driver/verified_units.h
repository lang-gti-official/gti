#pragma once

#include "build_source_identity.h"
#include <memory>
#include <optional>

namespace lang {
struct FrontendResult;
class StagedDependencyCache;
} // namespace lang

namespace lang::driver::detail {

// All paths and source contents come from the current source loader. A stored
// path can only name a unit already in this input set.
struct EditableInputs {
  std::string key;
  std::string recordKey;
  BuildSourceMaterialProjection materials;
  std::vector<std::string> pathsById;
  std::vector<bool> localById;
};

// Schedules staged dependency reuse after parsing, when declaration and body
// extents are known.
struct VerifiedUnitQueries {
  const EditableInputs &inputs;
  std::string previousEvaluations;
  std::optional<std::string> previousObservedExpansions;
  std::shared_ptr<StagedDependencyCache> evaluations;
  // A prior need for exact storage summaries can change the order of
  // analysis, never the proofs required of a subsequent build.
  std::string previousSourceRetry;
  std::string sourceOutline;
  bool preferredSources = false;
  bool retriedSources = false;
  void schedule(FrontendResult &parsed);
};

} // namespace lang::driver::detail
