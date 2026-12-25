#pragma once

#include <string_view>

namespace lang::driver {

extern const std::string_view docSiteStyle;
// Loaded before the first paint, so that a saved theme never flashes.
extern const std::string_view docSiteThemeScript;
extern const std::string_view docSiteScript;

} // namespace lang::driver
