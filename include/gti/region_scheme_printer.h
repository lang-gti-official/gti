#pragma once

#include "gti/region_scheme.h"

#include <string>

namespace lang {

class SemanticModel;

// A stable text form of a scheme for tests and developers. It names types and
// regions, never numeric identities.
[[nodiscard]] std::string printRegionScheme(const RegionScheme &scheme,
                                            const SemanticModel &model);

} // namespace lang
