#pragma once

#include "gti/hir.h"

namespace lang {

// An overloaded subscript assignment contains object, index and stored
// value. Only the index is an argument to the accessor. The store uses
// the returned mutable reference after the call.
inline std::optional<HirValueId> indexStoreArgument(const HirValue &value) {
  if (value.kind == HirValueKind::IndexSet && value.functionTarget &&
      value.operands.size() >= 3 && value.parameterTypes.size() == 1)
    return value.operands[1];
  return std::nullopt;
}

} // namespace lang
