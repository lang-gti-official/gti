#pragma once

#include <array>
#include <cstdlib>
#include <filesystem>
#include <pwd.h>
#include <random>
#include <string>
#include <system_error>
#include <unistd.h>

namespace gti_test {
// Saved native macro records belong to the account, not to HOME. Give a test
// program and everything it starts a namespace of its own, so tests neither
// read nor write the developer's "default" one. A caller's namespace stays.
class MacroStoreNamespace {
  std::string name;
  pid_t owner = getpid();

public:
  MacroStoreNamespace() {
    if (std::getenv("GTI_MACRO_CACHE_NAMESPACE"))
      return;
    std::random_device random;
    while (name.size() < 64)
      name += "0123456789abcdef"[random() % 16];
    setenv("GTI_MACRO_CACHE_NAMESPACE", name.c_str(), 1);
  }
  MacroStoreNamespace(const MacroStoreNamespace &) = delete;
  ~MacroStoreNamespace() {
    std::array<char, 16384> buffer{};
    struct passwd user{}, *found = nullptr;
    if (name.empty() || getpid() != owner ||
        getpwuid_r(geteuid(), &user, buffer.data(), buffer.size(), &found) ||
        !found)
      return;
    std::error_code ignored;
    for (const char *kind : {"producers", "libraries", "expansions"})
      std::filesystem::remove_all(
          std::filesystem::path(user.pw_dir) /
              (".gti-macro-" + std::string(kind) + "-v1") / name,
          ignored);
  }
};
} // namespace gti_test
