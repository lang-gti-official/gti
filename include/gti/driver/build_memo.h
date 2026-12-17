#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace lang::driver {

// Small facts that one build of a workspace leaves for the next, such as the
// compiler's digest while its file is unchanged. A reader checks what a fact
// rests on before using it, so a build without them is only slower. Empty
// until open().
class BuildMemo final {
public:
  BuildMemo() = delete;
  static void open(std::filesystem::path file);
  [[nodiscard]] static std::optional<std::string> find(std::string_view key);
  static void set(std::string key, std::string value);
  // Writes the facts if one changed.
  static void save();
};

} // namespace lang::driver
