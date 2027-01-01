#include "gti/driver/registry_shelf.h"
#include "gti/http.h"

#include <llvm/Support/JSON.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace lang::driver {
namespace {
constexpr std::string_view defaultOrigin =
    "https://gitea.tailbddbd2.ts.net:8443";
constexpr std::uint64_t metadataLimit = 4U * 1024U * 1024U;
constexpr std::uint64_t listingLimit = 32U * 1024U * 1024U;
constexpr std::uint64_t archiveLimit = 100U * 1024U * 1024U;

[[noreturn]] void badResponse() {
  throw RegistryError("GTI-B1714", "Shelf returned malformed package data.");
}
[[noreturn]] void storageError() {
  throw RegistryError("GTI-B1724",
                      "Cannot safely access the private Shelf session file.");
}
std::string environment(const char *key) {
  if (const char *value = std::getenv(key))
    return value;
  return {};
}
std::string configuredOrigin() {
  std::string value = environment("GTI_SHELF_URL");
  if (value.empty())
    value = defaultOrigin;
  while (value.ends_with('/'))
    value.pop_back();
  // An override is an origin, never a URL path or a source of credentials.
  const auto invalid = []() -> void {
    throw RegistryError("GTI-B1720", "GTI_SHELF_URL must be an HTTPS origin.");
  };
  if (!value.starts_with("https://") || value.size() <= 8 ||
      value.find_first_of("/?#@\\", 8) != std::string::npos)
    invalid();
  auto authority = std::string_view(value).substr(8);
  auto separator = authority.find(':');
  auto host = authority.substr(0, separator);
  if (host.empty() || host.front() == '-' || host.front() == '.' ||
      host.back() == '-' || host.back() == '.' ||
      !std::all_of(host.begin(), host.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' ||
               c == '-';
      }))
    invalid();
  if (separator != authority.npos) {
    auto port = authority.substr(separator + 1);
    if (port.empty() || port.size() > 5 ||
        !std::all_of(port.begin(), port.end(),
                     [](char c) { return c >= '0' && c <= '9'; }))
      invalid();
    unsigned number = 0;
    for (char digit : port)
      number = number * 10 + static_cast<unsigned>(digit - '0');
    if (number == 0 || number > 65535)
      invalid();
  }
  return value;
}
std::pair<std::string, std::string> splitPackage(std::string_view package) {
  const auto slash = package.find('/');
  if (!validRegistryPackage(package))
    throw RegistryError("GTI-B1710", "Use a Shelf package as owner/name.");
  return {std::string(package.substr(0, slash)),
          std::string(package.substr(slash + 1))};
}
std::string apiPath(std::string_view package, std::string_view version = {}) {
  auto [owner, name] = splitPackage(package);
  std::string path = "/api/v1/packages/" + owner + "/" + name;
  if (!version.empty()) {
    if (!parsePackageVersion(version))
      throw RegistryError("GTI-B1710", "Invalid Shelf package version.");
    path += "/" + std::string(version);
  }
  return path;
}
struct Reply {
  std::uint32_t status = 0;
  std::string body;
};
Reply send(std::string_view origin, gti_http_method_v1 method,
           std::string_view path, std::string_view body, std::uint64_t limit,
           std::vector<std::pair<std::string, std::string>> headers = {}) {
  std::int64_t client = 0;
  if (gti_rt_http_client_create_v1(&client) != GTI_HTTP_OK_V1)
    throw RegistryError("GTI-B1712", "Shelf HTTP transport is unavailable.");
  std::string encoded;
  for (const auto &[name, value] : headers) {
    encoded += name;
    encoded += '\0';
    encoded += value;
    encoded += '\0';
  }
  const auto url = std::string(origin) + std::string(path);
  const auto view = [](std::string_view text) {
    return gti_c_string_view{text.data(), text.size()};
  };
  std::int64_t response = 0;
  std::int32_t native = 0;
  const auto result = gti_rt_http_client_send_v1(
      client, method, view(url), view(encoded), headers.size(), view(body),
      10000, 90000, limit, view({}), &response, &native);
  gti_rt_http_client_destroy_v1(client);
  if (result != GTI_HTTP_OK_V1)
    throw RegistryError("GTI-B1712",
                        "Cannot reach Shelf securely (transport error " +
                            std::to_string(result) + ").");
  Reply reply{gti_rt_http_response_status_v1(response)};
  reply.body.resize(gti_rt_http_response_body_size_v1(response));
  auto read = gti_rt_http_response_body_read_v1(
      response, 0, reinterpret_cast<std::uint8_t *>(reply.body.data()),
      reply.body.size());
  gti_rt_http_response_destroy_v1(response);
  if (read < 0 || static_cast<std::size_t>(read) != reply.body.size())
    throw RegistryError("GTI-B1712", "Cannot read Shelf response.");
  return reply;
}
void requireStatus(const Reply &reply, std::uint32_t expected) {
  if (reply.status == expected)
    return;
  if (reply.status == 401 || reply.status == 403)
    throw RegistryError(
        "GTI-B1713",
        "Shelf authentication or package permission was rejected.");
  if (reply.status == 424)
    throw RegistryError("GTI-B1716",
                        "Shelf could not resolve dependencies for this "
                        "release’s readers. Check package visibility and "
                        "version requirements, including build dependencies.");
  if (reply.status == 409)
    throw RegistryError("GTI-B1719", "Shelf package version or visibility "
                                     "conflicts with an existing release.");
  throw RegistryError("GTI-B1712", "Shelf request failed (HTTP " +
                                       std::to_string(reply.status) +
                                       "); redirects are not followed.");
}
llvm::json::Value parseJson(const Reply &reply) {
  auto value = llvm::json::parse(reply.body);
  if (!value) {
    llvm::consumeError(value.takeError());
    badResponse();
  }
  return std::move(*value);
}
std::string requiredString(const llvm::json::Object &object,
                           llvm::StringRef key) {
  const auto value = object.getString(key);
  if (!value)
    badResponse();
  return value->str();
}
unsigned requiredUnsigned(const llvm::json::Object &object,
                          llvm::StringRef key) {
  auto value = object.getInteger(key);
  if (!value || *value < 0 || *value > 86400)
    badResponse();
  return static_cast<unsigned>(*value);
}

#if !defined(_WIN32)
std::filesystem::path sessionDirectory() {
  std::string config = environment("XDG_CONFIG_HOME");
  if (config.empty()) {
    config = environment("HOME");
    if (config.empty())
      storageError();
    config += "/.config";
  }
  const std::filesystem::path base(config);
  if (!base.is_absolute())
    storageError();
  // Reject symlinks in every existing component. A private leaf is created
  // with mode 0700, including under an existing user config directory.
  std::filesystem::path path;
  for (const auto &part : base / "gti" / "shelf-sessions") {
    path /= part;
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) {
      if (errno != ENOENT || mkdir(path.c_str(), 0700) != 0)
        storageError();
      if (lstat(path.c_str(), &st) != 0)
        storageError();
    }
    if (!S_ISDIR(st.st_mode))
      storageError();
  }
  struct stat leaf{};
  if (lstat(path.c_str(), &leaf) != 0 || leaf.st_uid != geteuid() ||
      (leaf.st_mode & 0077) != 0)
    storageError();
  return path;
}
std::filesystem::path sessionPath(std::string_view origin) {
  return sessionDirectory() /
         ("shelf-" + packageChecksum(origin).substr(7) + ".session");
}
std::optional<RegistryCredential> readSession(std::string_view origin) {
  auto path = sessionPath(origin);
  int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    if (errno == ENOENT)
      return std::nullopt;
    storageError();
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
      (st.st_mode & 0777) != 0600 || st.st_size > 8192) {
    close(fd);
    storageError();
  }
  std::string bytes(static_cast<std::size_t>(st.st_size), '\0');
  const auto count = read(fd, bytes.data(), bytes.size());
  close(fd);
  if (count < 0 || static_cast<std::size_t>(count) != bytes.size())
    storageError();
  const std::string prefix =
      "GTI-SHELF-SESSION1\n" + std::string(origin) + "\n";
  if (!bytes.starts_with(prefix))
    storageError();
  RegistryCredential credential{.secret = bytes.substr(prefix.size())};
  validateRegistryCredential(credential);
  return credential;
}
void writeSession(std::string_view origin,
                  const RegistryCredential &credential) {
  validateRegistryCredential(credential);
  auto path = sessionPath(origin);
  auto pattern = path.string() + ".tmp.XXXXXX";
  std::vector<char> name(pattern.begin(), pattern.end());
  name.push_back('\0');
  int fd = mkstemp(name.data());
  if (fd < 0)
    storageError();
  const std::string bytes =
      "GTI-SHELF-SESSION1\n" + std::string(origin) + "\n" + credential.secret;
  bool ok = fchmod(fd, 0600) == 0;
  std::size_t offset = 0;
  while (ok && offset < bytes.size()) {
    auto count = write(fd, bytes.data() + offset, bytes.size() - offset);
    if (count <= 0) {
      ok = false;
      break;
    }
    offset += static_cast<std::size_t>(count);
  }
  ok = ok && fsync(fd) == 0;
  close(fd);
  if (ok) {
    struct stat st{};
    const auto found = lstat(path.c_str(), &st);
    if (found == 0 && (!S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
                       (st.st_mode & 0777) != 0600))
      ok = false;
    else if (found != 0 && errno != ENOENT)
      ok = false;
  }
  if (ok)
    ok = rename(name.data(), path.c_str()) == 0;
  if (!ok) {
    unlink(name.data());
    storageError();
  }
  const auto dir = path.parent_path();
  int dirfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (dirfd >= 0) {
    (void)fsync(dirfd);
    close(dirfd);
  }
}
void eraseSession(std::string_view origin) {
  auto path = sessionPath(origin);
  struct stat st{};
  if (lstat(path.c_str(), &st) != 0) {
    if (errno == ENOENT)
      return;
    storageError();
  }
  if (!S_ISREG(st.st_mode) || st.st_uid != geteuid())
    storageError();
  if (unlink(path.c_str()) != 0)
    storageError();
}
#else
std::optional<RegistryCredential> readSession(std::string_view) {
  return std::nullopt;
}
void writeSession(std::string_view, const RegistryCredential &) {
  storageError();
}
void eraseSession(std::string_view) { storageError(); }
#endif

class ShelfRegistry final : public Registry {
public:
  ShelfRegistry() : origin(configuredOrigin()) {}
  std::optional<RegistryAuthenticationInfo> authentication() const override {
    return RegistryAuthenticationInfo{
        {"shelf", origin, "shelf"}, "GTI_SHELF_TOKEN", false};
  }
  void validateCredential(const RegistryCredential &candidate) override {
    validateRegistryCredential(candidate);
    auto response = send(origin, GTI_HTTP_GET_V1, "/api/v1/cli/status", {},
                         metadataLimit, authHeaders(candidate));
    requireStatus(response, 200);
    auto value = parseJson(response);
    auto *object = value.getAsObject();
    if (!object || object->getBoolean("authenticated") != true)
      throw RegistryError("GTI-B1713", "Shelf token was not accepted.");
  }
  std::vector<std::string> listVersions(std::string_view package) override {
    std::vector<std::string> versions;
    for (const auto &entry : listing(package)) {
      auto version = requiredString(entry, "version");
      if (parsePackageVersion(version))
        versions.push_back(version);
    }
    return versions;
  }
  std::optional<std::string> metadata(std::string_view package,
                                      std::string_view version) override {
    for (const auto &entry : listing(package)) {
      if (requiredString(entry, "version") != version)
        continue;
      auto [owner, name] = splitPackage(package);
      if (requiredString(entry, "owner") != owner ||
          requiredString(entry, "name") != name)
        badResponse();
      const auto checksum = requiredString(entry, "checksum");
      if (checksum.size() != 64)
        badResponse();
      const auto *manifest = entry.getObject("manifest");
      if (!manifest || requiredString(*manifest, "name") != name ||
          requiredString(*manifest, "version") != version)
        badResponse();
      RegistryPackageMetadata data{
          .key = {"shelf", std::string(package)},
          .name = name,
          .version = std::string(version),
          .checksum = "sha256:" + checksum,
          .description = requiredString(*manifest, "description")};
      if (auto license = manifest->getString("license"))
        data.license = license->str();
      if (auto file = manifest->getString("licenseFile"))
        data.licenseFile = file->str();
      for (bool build : {false, true}) {
        if (build && !manifest->get("buildDependencies"))
          continue;
        const auto *deps =
            manifest->getArray(build ? "buildDependencies" : "dependencies");
        if (!deps || data.dependencies.size() + deps->size() > 256)
          badResponse();
        for (const auto &item : *deps) {
          auto *dep = item.getAsObject();
          if (!dep)
            badResponse();
          data.dependencies.push_back({requiredString(*dep, "alias"),
                                       {requiredString(*dep, "registry"),
                                        requiredString(*dep, "package")},
                                       requiredString(*dep, "version"),
                                       build});
        }
      }
      return renderRegistryMetadata(data);
    }
    return std::nullopt;
  }
  std::string archive(std::string_view package, std::string_view version,
                      std::string_view file) override {
    if (file != "source.gtipkg")
      throw RegistryError("GTI-B1715", "Published Shelf archive is missing.");
    auto path = apiPath(package, version);
    auto response = readPublicFirst(path, archiveLimit);
    if (response.status == 404)
      throw RegistryError("GTI-B1715", "Published Shelf archive is missing.");
    requireStatus(response, 200);
    return std::move(response.body);
  }
  void publish(std::string_view package, std::string_view version,
               std::string_view archiveBytes,
               std::string_view metadataBytes) override {
    publishVisible(package, version, archiveBytes, metadataBytes, false);
  }
  void publishVisible(std::string_view package, std::string_view version,
                      std::string_view archiveBytes,
                      std::string_view metadataBytes, bool publicVisibility) {
    const auto key = RegistryPackageKey{"shelf", std::string(package)};
    auto data = parseRegistryMetadata(metadataBytes, key, version);
    if (data.checksum != packageChecksum(archiveBytes))
      throw RegistryError("GTI-B1718",
                          "Shelf archive checksum does not match metadata.");
    auto token = credential();
    if (!token)
      throw RegistryError(
          "GTI-B1713",
          "Publishing to Shelf requires sign-in or GTI_SHELF_TOKEN.");
    auto headers = authHeaders(*token);
    headers.emplace_back("Content-Type", "application/octet-stream");
    headers.emplace_back("x-checksum-sha256", data.checksum.substr(7));
    headers.emplace_back("x-package-visibility",
                         publicVisibility ? "public" : "private");
    auto response = send(origin, GTI_HTTP_POST_V1, apiPath(package, version),
                         archiveBytes, metadataLimit, std::move(headers));
    requireStatus(response, 201);
  }
  void login(const ShelfPromptCallback &prompt) {
    auto codeResponse = send(origin, GTI_HTTP_POST_V1, "/api/auth/device/code",
                             R"({"client_id":"gti-cli"})", metadataLimit,
                             {{"Content-Type", "application/json"}});
    requireStatus(codeResponse, 200);
    auto codeValue = parseJson(codeResponse);
    auto *code = codeValue.getAsObject();
    if (!code)
      badResponse();
    const auto deviceCode = requiredString(*code, "device_code");
    if (deviceCode.empty() || deviceCode.size() > 256 ||
        !std::all_of(deviceCode.begin(), deviceCode.end(), [](char c) {
          return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '-' || c == '_';
        }))
      badResponse();
    ShelfDevicePrompt info{requiredString(*code, "verification_uri"),
                           requiredString(*code, "verification_uri_complete"),
                           requiredString(*code, "user_code"),
                           requiredUnsigned(*code, "expires_in"),
                           requiredUnsigned(*code, "interval")};
    if (info.userCode.empty() || info.userCode.size() > 64 ||
        !std::all_of(info.userCode.begin(), info.userCode.end(),
                     [](char c) {
                       return (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') || c == '-';
                     }) ||
        info.expiresIn == 0 || info.interval == 0 ||
        info.verificationUri != origin + "/device" ||
        info.verificationUriComplete !=
            info.verificationUri + "?user_code=" + info.userCode)
      badResponse();
    prompt(info);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(info.expiresIn);
    auto delay = std::chrono::seconds(info.interval);
    while (std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(delay);
      auto reply = send(origin, GTI_HTTP_POST_V1, "/api/auth/device/token",
                        "{\"grant_type\":\"urn:ietf:params:oauth:grant-type:"
                        "device_code\",\"device_code\":\"" +
                            deviceCode + "\",\"client_id\":\"gti-cli\"}",
                        metadataLimit, {{"Content-Type", "application/json"}});
      auto parsed = parseJson(reply);
      auto *object = parsed.getAsObject();
      if (!object)
        badResponse();
      if (reply.status == 200) {
        RegistryCredential issued{.secret =
                                      requiredString(*object, "access_token")};
        validateRegistryCredential(issued);
        try {
          validateCredential(issued);
          writeSession(origin, issued);
        } catch (...) {
          const auto saveFailure = std::current_exception();
          try {
            auto revoked = send(origin, GTI_HTTP_POST_V1, "/api/auth/sign-out",
                                "{}", metadataLimit,
                                {{"Authorization", "Bearer " + issued.secret},
                                 {"Content-Type", "application/json"}});
            requireStatus(revoked, 200);
          } catch (...) {
            throw RegistryError("GTI-B1727",
                                "Shelf sign-in was not saved and its remote "
                                "session could not be revoked.");
          }
          std::rethrow_exception(saveFailure);
        }
        return;
      }
      const auto error = object->getString("error");
      if (error && *error == "authorization_pending")
        continue;
      if (error && *error == "slow_down") {
        delay += std::chrono::seconds(5);
        continue;
      }
      if (error && (*error == "expired_token" || *error == "access_denied"))
        throw RegistryError("GTI-B1713",
                            "Shelf device sign-in was denied or expired.");
      requireStatus(reply, 200);
    }
    throw RegistryError("GTI-B1713", "Shelf device sign-in expired.");
  }
  void logout() {
    std::exception_ptr failure;
    if (auto saved = readSession(origin)) {
      try {
        auto response = send(origin, GTI_HTTP_POST_V1, "/api/auth/sign-out",
                             "{}", metadataLimit,
                             {{"Authorization", "Bearer " + saved->secret},
                              {"Content-Type", "application/json"}});
        // An expired remote session is already signed out. Other failures
        // remain visible after removing the local credential.
        if (response.status != 401)
          requireStatus(response, 200);
      } catch (...) {
        failure = std::current_exception();
      }
    }
    eraseSession(origin);
    if (failure)
      std::rethrow_exception(failure);
  }
  ShelfLoginStatus status() {
    auto selected = selectedCredential();
    if (!selected.credential)
      return {false, selected.source};
    try {
      validateCredential(*selected.credential);
      return {true, selected.source};
    } catch (const RegistryError &error) {
      if (error.code == "GTI-B1713")
        return {false, selected.source};
      throw;
    }
  }

private:
  std::string origin;
  RegistryCredentialSelection selectedCredential() const {
    if (const char *value = std::getenv("GTI_SHELF_TOKEN")) {
      RegistryCredentialSelection selected{
          .source = RegistryCredentialSource::Environment};
      if (*value) {
        const auto allowed = environment("GTI_SHELF_TOKEN_ORIGIN");
        if (origin != defaultOrigin && allowed != origin)
          throw RegistryError("GTI-B1720",
                              "GTI_SHELF_TOKEN_ORIGIN must match GTI_SHELF_URL "
                              "before using the token.");
        selected.credential = RegistryCredential{.secret = value};
        validateRegistryCredential(*selected.credential);
      }
      return selected;
    }
    auto saved = readSession(origin);
    if (!saved)
      return {};
    return {RegistryCredentialSource::Stored, std::move(saved)};
  }
  std::optional<RegistryCredential> credential() const {
    return selectedCredential().credential;
  }
  static std::vector<std::pair<std::string, std::string>>
  authHeaders(const RegistryCredential &token) {
    return {{"Authorization", "Bearer " + token.secret}};
  }
  Reply readPublicFirst(std::string_view path, std::uint64_t limit) const {
    auto response = send(origin, GTI_HTTP_GET_V1, path, {}, limit);
    if (response.status == 404) {
      if (auto token = credential())
        response =
            send(origin, GTI_HTTP_GET_V1, path, {}, limit, authHeaders(*token));
    }
    return response;
  }
  std::vector<llvm::json::Object> listing(std::string_view package) const {
    auto response = readPublicFirst(apiPath(package), listingLimit);
    if (response.status == 404)
      return {};
    requireStatus(response, 200);
    auto value = parseJson(response);
    auto *root = value.getAsObject();
    auto *array = root ? root->getArray("packages") : nullptr;
    if (!array || array->size() > 1000)
      badResponse();
    std::vector<llvm::json::Object> entries;
    for (auto &item : *array) {
      auto *object = item.getAsObject();
      if (!object)
        badResponse();
      entries.push_back(std::move(*object));
    }
    return entries;
  }
};
ShelfRegistry &asShelf(Registry &registry) {
  auto *shelf = dynamic_cast<ShelfRegistry *>(&registry);
  if (!shelf)
    throw RegistryError("GTI-B1720", "Expected the configured Shelf registry.");
  return *shelf;
}
} // namespace

std::unique_ptr<Registry> makeShelfRegistry() {
  return std::make_unique<ShelfRegistry>();
}
void shelfLogin(Registry &registry, const ShelfPromptCallback &prompt) {
  asShelf(registry).login(prompt);
}
void shelfLogout(Registry &registry) { asShelf(registry).logout(); }
ShelfLoginStatus shelfStatus(Registry &registry) {
  return asShelf(registry).status();
}
void publishShelf(Registry &registry, std::string_view package,
                  std::string_view version, std::string_view archive,
                  std::string_view metadata, bool publicVisibility) {
  asShelf(registry).publishVisible(package, version, archive, metadata,
                                   publicVisibility);
}
} // namespace lang::driver
