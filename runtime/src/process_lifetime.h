#pragma once

namespace gti::runtime::detail {

// Storage that lives until the process ends. GTI never destroys a global, so a
// thread that still runs after main returned may use GTI globals, and through
// them the runtime's own locks and tables.
template <typename T> union ProcessLifetime {
  constexpr ProcessLifetime() : value() {}
  constexpr ~ProcessLifetime() {}
  T value;
};

} // namespace gti::runtime::detail
