#pragma once

#include "gti/driver/registry.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace lang::driver {

struct ShelfDevicePrompt {
  std::string verificationUri;
  std::string verificationUriComplete;
  std::string userCode;
  unsigned expiresIn = 0;
  unsigned interval = 0;
};
using ShelfPromptCallback = std::function<void(const ShelfDevicePrompt &)>;
struct ShelfLoginStatus {
  bool authenticated = false;
  RegistryCredentialSource source = RegistryCredentialSource::Anonymous;
};

// The configured Shelf backend owns a private, origin-scoped session file.
// The optional environment token is read-only and never saved.
[[nodiscard]] std::unique_ptr<Registry> makeShelfRegistry();
void shelfLogin(Registry &registry, const ShelfPromptCallback &prompt);
void shelfLogout(Registry &registry);
[[nodiscard]] ShelfLoginStatus shelfStatus(Registry &registry);
void publishShelf(Registry &registry, std::string_view package,
                  std::string_view version, std::string_view archive,
                  std::string_view metadata, bool publicVisibility);

} // namespace lang::driver
