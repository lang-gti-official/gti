#pragma once

#include "../compiler/mir_native_macro.h"

#include <cstdlib>
#include <string_view>

namespace lang {
// Call once on the main thread before starting any frontend workers.
inline void configureNativeMacros() {
  const auto *value = std::getenv("GTI_NATIVE_MACROS");
  const std::string_view mode(value ? value : "");
  const bool required = mode == "force";
  macro_native::configure(
      {required || mode == "prefer" ? macro_native::compile : nullptr, required,
       std::getenv("GTI_NATIVE_MACRO_TRACE") != nullptr});
}
} // namespace lang
