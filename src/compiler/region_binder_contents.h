#pragma once

// What a callable signature binds, for the code that writes, substitutes or
// compares signatures. A call takes the regions and what they require
// together, through instantiateSignature.

#include "gti/region_scheme.h"

namespace lang {

struct RegionBinderContents {
  static RegionBinder::Description &of(RegionBinder &binder) {
    return binder.bound;
  }
  static const RegionBinder::Description &of(const RegionBinder &binder) {
    return binder.bound;
  }
};

inline RegionBinder::Description &contentsOf(RegionBinder &binder) {
  return RegionBinderContents::of(binder);
}
inline const RegionBinder::Description &contentsOf(const RegionBinder &binder) {
  return RegionBinderContents::of(binder);
}

} // namespace lang
