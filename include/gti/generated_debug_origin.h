#pragma once

#include "gti/diagnostic.h"

namespace lang {

// Backend debug presentation only. Source ranges in verified MIR and its
// failure metadata continue to refer to the exact generated source bytes.
struct GeneratedDebugOrigin {
  SourceSpan generated;
  SourceSpan origin;
};

} // namespace lang
