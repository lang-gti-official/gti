// Test access to the parts of SemanticModel that only semantic analysis uses.
#pragma once

#include "gti/semantic_model.h"

#include <utility>

namespace lang {
struct SemanticModelTestAccess {
  static void record(SemanticModel &model, const Call &call,
                     ResolvedCallInfo info) {
    model.record(call, std::move(info));
  }
  static void beginInstanceDelta(SemanticModel &model,
                                 const SemanticModel &base) {
    model.beginInstanceDelta(base);
  }
  static void beginInstanceReuseJournal(SemanticModel &model) {
    model.beginInstanceReuseJournal();
  }
};
} // namespace lang
