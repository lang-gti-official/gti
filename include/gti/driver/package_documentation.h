#pragma once

#include "gti/documentation.h"

#include <filesystem>

namespace lang::driver {

// Resolve a local project without acquisition or build actions, then index
// the selected package's source API. Throws an actionable error on failure.
[[nodiscard]] DocumentationIndex
documentPackage(const std::filesystem::path &start, bool includePrivate,
                bool noDeps);

} // namespace lang::driver
