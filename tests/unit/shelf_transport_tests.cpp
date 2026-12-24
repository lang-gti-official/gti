#include "gti/driver/artifact.h"
#include "gti/driver/registry_shelf.h"
#include "unit_test.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

namespace {
using namespace lang::driver;
struct Environment {
  std::string name;
  std::optional<std::string> previous;
  Environment(const char *key, const char *value) : name(key) {
    if (const char *old = std::getenv(key))
      previous = old;
#if defined(_WIN32)
    _putenv_s(key, value ? value : "");
#else
    if (value)
      setenv(key, value, 1);
    else
      unsetenv(key);
#endif
  }
  ~Environment() {
#if defined(_WIN32)
    _putenv_s(name.c_str(), previous ? previous->c_str() : "");
#else
    if (previous)
      setenv(name.c_str(), previous->c_str(), 1);
    else
      unsetenv(name.c_str());
#endif
  }
};
template <class Action> bool rejects(Action action, std::string_view code) {
  try {
    action();
  } catch (const RegistryError &error) {
    return error.code == code &&
           std::string_view(error.what()).find("fixture-secret") ==
               std::string_view::npos;
  }
  return false;
}
} // namespace

GTI_UNIT_TEST(package_shelf_transport_boundaries) {
  bool okay = true;
  const auto check = [&](bool condition, std::string_view label) {
    if (!condition) {
      std::cerr << "FAIL " << label << '\n';
      okay = false;
    }
  };
  {
    Environment url("GTI_SHELF_URL", "http://127.0.0.1:8443");
    check(rejects([] { (void)makeShelfRegistry(); }, "GTI-B1720"),
          "Shelf rejects plaintext override");
  }
  for (auto invalid :
       {"https://example.test@elsewhere.test", "https://example.test/path",
        "https://example.test?redirect=1"}) {
    Environment url("GTI_SHELF_URL", invalid);
    check(rejects([] { (void)makeShelfRegistry(); }, "GTI-B1720"),
          "Shelf accepts only an HTTPS origin");
  }
  {
    Environment url("GTI_SHELF_URL", "https://example.test:8443");
    Environment token("GTI_SHELF_TOKEN", "fixture-secret");
    Environment scope("GTI_SHELF_TOKEN_ORIGIN", nullptr);
    auto registry = makeShelfRegistry();
    check(rejects([&] { (void)shelfStatus(*registry); }, "GTI-B1720"),
          "environment token cannot reach an unassociated override");
  }
#if !defined(_WIN32)
  {
    const auto root = temporaryArtifactPath("shelf-transport", ".dir");
    std::filesystem::create_directory(root);
    std::filesystem::create_directory(root / "target");
    std::filesystem::create_directory_symlink(root / "target", root / "gti");
    Environment url("GTI_SHELF_URL", "https://example.test:8443");
    Environment token("GTI_SHELF_TOKEN", nullptr);
    Environment home("XDG_CONFIG_HOME", root.c_str());
    auto registry = makeShelfRegistry();
    check(rejects([&] { (void)shelfStatus(*registry); }, "GTI-B1724"),
          "Shelf refuses a symlinked session directory");
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
#endif
  return okay ? 0 : 1;
}
