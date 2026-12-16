#pragma once

#include <string_view>

namespace lang {

// The label following the slash in a named test identity. Cached catalogs
// and source attributes must accept the same bytes, including spaces.
[[nodiscard]] bool validTestCaseLabel(std::string_view label);

} // namespace lang
