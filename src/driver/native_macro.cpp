#include "../compiler/mir_native_macro.h"

#include <cstdlib>
#include <string_view>

namespace {
// Hosts linking the LLVM backend opt in independently of the compiler core.
struct NativeMacroSetup {
  NativeMacroSetup() {
    using namespace lang::macro_native;
    const auto *value = std::getenv("GTI_NATIVE_MACROS");
    if (!value)
      return;
    const std::string_view mode(value);
    if (mode == "force" || mode == "prefer")
      configure({compile, mode == "force",
                 std::getenv("GTI_NATIVE_MACRO_TRACE") != nullptr});
  }
} setup;
} // namespace
