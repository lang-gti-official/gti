#pragma once

#include "build_source_identity.h"
#include <memory>

namespace lang {
struct FrontendResult;
class StagedDependencyCache;
} // namespace lang

namespace lang::driver::detail {

// All paths and source contents come from the current source loader. A stored
// path can only name a unit already in this input set.
struct EditableInputs {
  std::string key;
  BuildSourceMaterialProjection materials;
  std::vector<std::string> pathsById;
  std::vector<bool> localById;
};

// Compared after parsing, when declaration and body extents are known, and
// before the frontend selects the roots for whole-application diagnostics.
struct VerifiedUnitQueries {
  const EditableInputs &inputs;
  std::string previous;
  std::string current;
  std::string previousEvaluations;
  std::shared_ptr<StagedDependencyCache> evaluations;
  std::size_t reused = 0;
  void schedule(FrontendResult &parsed);
};

} // namespace lang::driver::detail
