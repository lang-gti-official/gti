#pragma once

#include "gti/token.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace lang {

// Reads source files on other threads before the loader asks for them. A build
// starts with the files that its previous run loaded.
class SourcePrefetch final {
public:
  SourcePrefetch() = delete;
  struct File {
    std::string source;
    std::vector<Token> tokens;
  };
  // At most once in a process.
  static void start(std::vector<std::filesystem::path> files);
  // The file as it still is, once. Nothing if it was not read without errors.
  [[nodiscard]] static std::optional<File>
  take(const std::filesystem::path &path);
};

} // namespace lang
