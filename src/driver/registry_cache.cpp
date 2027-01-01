#include "registry_cache.h"
#include "gti/build_inputs.h"
#include "gti/driver/artifact.h"
#include "gti/driver/manifest.h"
#include "package_license.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>

namespace lang::driver {
namespace {
[[noreturn]] void integrity() {
  throw RegistryError("GTI-B1717",
                      "Package integrity check failed; refusing changed "
                      "metadata, archive or cached source. Inspect or remove "
                      "the affected cache entry explicitly before retrying.");
}
[[noreturn]] void storeFailure() {
  throw RegistryError("GTI-B1722",
                      "Cannot safely read or publish the package cache.");
}
std::string env(const char *name) {
  auto *value = std::getenv(name);
  return value ? value : "";
}
std::filesystem::path versionCache(const RegistryPackageKey &key,
                                   std::string_view version) {
  // One full digest frames logical source/version, keeping portable cache
  // paths short without truncating cryptographic identity.
  if (!validRegistryPackage(key.registry, key.package) ||
      !parsePackageVersion(version))
    storeFailure();
  return registryCacheRoot() /
         packageChecksum(key.identity() + "@" + std::string(version)).substr(7);
}
// The configured root is trusted user policy. All managed descendants must
// remain ordinary directories/files, never redirects into unrelated paths.
void safePath(const std::filesystem::path &path, bool createParents) {
  const auto root = registryCacheRoot();
  auto relative = path.lexically_relative(root);
  if (relative.empty() || *relative.begin() == "..") {
    storeFailure();
  }
  std::error_code error;
  if (createParents) {
    std::filesystem::create_directories(root, error);
    if (error) {
      storeFailure();
    }
  }
  auto current = root;
  for (auto it = relative.begin(); it != relative.end(); ++it) {
    current /= *it;
    auto status = std::filesystem::symlink_status(current, error);
    if (error && error != std::errc::no_such_file_or_directory) {
      storeFailure();
    }
    error.clear();
    if (std::filesystem::is_symlink(status)) {
      integrity();
    }
    const bool final = std::next(it) == relative.end();
    if (!final && std::filesystem::exists(status) &&
        !std::filesystem::is_directory(status)) {
      integrity();
    }
    if (!final && !std::filesystem::exists(status) && createParents) {
      std::filesystem::create_directory(current, error);
      if (error) {
        storeFailure();
      }
    }
  }
}
struct StagedDirectory {
  std::filesystem::path path;
  ~StagedDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};
} // namespace

std::filesystem::path registryCacheRoot() {
  auto path = env("GTI_PACKAGE_CACHE");
  if (path.empty()) {
    path = env("XDG_CACHE_HOME");
    if (path.empty()) {
      path = env("HOME");
      if (!path.empty()) {
        path += "/.cache";
      }
    }
    if (path.empty()) {
      path = env("LOCALAPPDATA");
    }
    if (path.empty()) {
      throw RegistryError(
          "GTI-B1722",
          "Set GTI_PACKAGE_CACHE to an absolute user-cache directory.");
    }
    path += "/gti/packages";
  }
  std::filesystem::path root(path);
  if (!root.is_absolute() || root == root.root_path()) {
    storeFailure();
  }
  std::error_code error;
  root = std::filesystem::weakly_canonical(root, error);
  if (error) {
    storeFailure();
  }
  return root;
}
std::filesystem::path registryPackageCache(const RegistryPackageKey &key,
                                           std::string_view version,
                                           std::string_view checksum) {
  if (!validPackageChecksum(checksum)) {
    storeFailure();
  }
  return versionCache(key, version) / std::string(checksum.substr(7));
}
std::filesystem::path
registryPackageSource(const LockedRegistryPackage &package) {
  return registryPackageCache({package.registry, package.package},
                              package.version, package.checksum) /
         "source";
}
std::optional<std::string> registrySourceDisplayPath(std::string_view path) {
  static std::mutex mutex;
  static std::map<std::filesystem::path, std::optional<std::string>> packages;
  std::filesystem::path root;
  try {
    root = registryCacheRoot();
  } catch (const RegistryError &) {
    return std::nullopt;
  }
  const auto file = std::filesystem::path(path).lexically_normal();
  if (!file.is_absolute())
    return std::nullopt;
  const auto relative = file.lexically_relative(root);
  // <version key>/<checksum>/source/<path in the package>
  auto part = relative.begin();
  std::filesystem::path package = root;
  for (int i = 0; i < 3; ++i, ++part) {
    if (part == relative.end() || part->empty() || *part == "." ||
        *part == "..")
      return std::nullopt;
    package /= *part;
  }
  if (package.filename() != "source" || part == relative.end())
    return std::nullopt;
  std::filesystem::path inside;
  for (; part != relative.end(); ++part) {
    if (*part == "..")
      return std::nullopt;
    inside /= *part;
  }
  std::optional<std::string> label;
  {
    const std::lock_guard lock(mutex);
    auto [found, fresh] = packages.try_emplace(package);
    if (fresh) {
      const auto loaded = loadProjectManifest(package / "gti.toml");
      if (loaded.succeeded() && !loaded.manifest->workspace() &&
          !loaded.manifest->package().name.empty())
        found->second = loaded.manifest->package().name + "@" +
                        loaded.manifest->package().version;
    }
    label = found->second;
  }
  if (!label)
    return std::nullopt;
  return *label + "/" + inside.generic_string();
}
namespace detail {
void validateRegistryManifest(const std::filesystem::path &root,
                              const RegistryPackageMetadata &metadata) {
  const auto loaded = loadProjectManifest(root / "gti.toml");
  if (!loaded.succeeded()) {
    // Only relay the manifest reader's unknown-key diagnostic. Arbitrary
    // loader failures can contain staging paths or manifest values.
    for (const auto &diagnostic : loaded.diagnostics) {
      if (diagnostic.code != "GTI-B1001")
        continue;
      const auto &message = diagnostic.message;
      // Quoted TOML keys can contain escaped line breaks and controls.
      const bool printable =
          message.size() <= 256 &&
          std::all_of(message.begin(), message.end(),
                      [](unsigned char c) { return c >= 32 && c < 127; });
      RegistryError error(
          "GTI-B1714",
          metadata.key.package + "@" + metadata.version +
              "/gti.toml:" + std::to_string(diagnostic.primary.line) + ": " +
              (printable ? message : "Unknown manifest field."));
      error.package = metadata.key;
      error.hint = "Check the GTI toolchain required by this package or select "
                   "a compatible package version.";
      throw error;
    }
    throw RegistryError("GTI-B1714",
                        "Archive manifest is invalid after relocation.");
  }
  if (loaded.manifest->workspace() ||
      loaded.manifest->package().name != metadata.name ||
      loaded.manifest->package().version != metadata.version ||
      loaded.manifest->package().description != metadata.description ||
      loaded.manifest->package().license != metadata.license ||
      loaded.manifest->package().licenseFile != metadata.licenseFile) {
    throw RegistryError("GTI-B1714",
                        "Archive manifest differs from registry metadata.");
  }
  if (metadata.licenseFile) {
    std::error_code error;
    if (!validPackageLicenseFile(*metadata.licenseFile) ||
        !std::filesystem::is_regular_file(std::filesystem::symlink_status(
            root / *metadata.licenseFile, error)) ||
        error) {
      throw RegistryError("GTI-B1714",
                          "Archive license-file is not a regular file inside "
                          "the package.");
    }
  }
  std::vector<RegistryDependency> declared;
  std::error_code error;
  if (!std::filesystem::is_directory(loaded.manifest->package().sourceRoot,
                                     error) ||
      error) {
    throw RegistryError("GTI-B1714", "Archive has no existing declared package "
                                     "source root after relocation.");
  }
  for (bool build : {false, true})
    for (const auto &dep : build ? loaded.manifest->buildDependencies()
                                 : loaded.manifest->dependencies()) {
      if (!dep.registry) {
        throw RegistryError("GTI-B1714",
                            "Registry packages must have registry-only "
                            "dependencies in this slice.");
      }
      declared.push_back({dep.alias,
                          {dep.registry->registry, dep.registry->package},
                          dep.registry->requirement,
                          build,
                          dep.optional});
    }
  if (declared != metadata.dependencies) {
    throw RegistryError("GTI-B1714",
                        "Archive dependencies differ from registry metadata.");
  }
}
void validateRegistryArchive(std::string_view archive,
                             const RegistryPackageMetadata &metadata) {
  const auto path = temporaryArtifactPath("registry-archive", ".dir");
  std::error_code error;
  if (!std::filesystem::create_directory(path, error) || error) {
    storeFailure();
  }
  StagedDirectory cleanup{path};
  for (const auto &entry : decodePackageArchive(archive)) {
    const auto target = path / entry.path;
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) {
      storeFailure();
    }
    std::ofstream output(target, std::ios::binary);
    output.write(entry.contents.data(),
                 static_cast<std::streamsize>(entry.contents.size()));
    output.close();
    if (!output) {
      storeFailure();
    }
  }
  validateRegistryManifest(path, metadata);
}
std::filesystem::path metadataCachePath(const RegistryPackageKey &key,
                                        std::string_view version) {
  return versionCache(key, version) / "metadata.record";
}
std::optional<std::string>
readCachedRegistryMetadata(const RegistryPackageKey &key,
                           std::string_view version) {
  constexpr std::string_view magic = "GTI-METADATA-CACHE1\n";
  auto bytes = readRegistryCacheFile(metadataCachePath(key, version),
                                     1024U * 1024U + 128U);
  if (!bytes) {
    return std::nullopt;
  }
  if (!bytes->starts_with(magic) || bytes->size() < magic.size() + 72 ||
      (*bytes)[magic.size() + 71] != '\n') {
    integrity();
  }
  auto text = bytes->substr(magic.size() + 72);
  if (bytes->substr(magic.size(), 71) != packageChecksum(text)) {
    integrity();
  }
  return text;
}
void storeCachedRegistryMetadata(const RegistryPackageKey &key,
                                 std::string_view version,
                                 std::string_view text) {
  const auto record = "GTI-METADATA-CACHE1\n" + packageChecksum(text) + "\n" +
                      std::string(text);
  storeRegistryCacheFile(metadataCachePath(key, version), record);
}
std::optional<std::string>
readRegistryCacheFile(const std::filesystem::path &path, std::uintmax_t limit) {
  safePath(path, false);
  BuildInputs::note(path);
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  if (!std::filesystem::exists(status) &&
      (!error || error == std::errc::no_such_file_or_directory)) {
    return std::nullopt;
  }
  if (error || !std::filesystem::is_regular_file(status)) {
    integrity();
  }
  const auto size = std::filesystem::file_size(path, error);
  if (error || size > limit) {
    integrity();
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    storeFailure();
  }
  std::string text(static_cast<std::size_t>(size), '\0');
  if ((size != 0 &&
       !input.read(text.data(), static_cast<std::streamsize>(size))) ||
      input.peek() != std::char_traits<char>::eof() || input.bad()) {
    storeFailure();
  }
  return text;
}
void storeRegistryCacheFile(const std::filesystem::path &path,
                            std::string_view bytes) {
  safePath(path, true);
  if (auto existing = readRegistryCacheFile(path, 256U * 1024U * 1024U)) {
    if (*existing != bytes) {
      integrity();
    }
    return;
  }
  const auto staged = stagedArtifactPath(path);
  TemporaryArtifact cleanup(staged, true);
  {
    std::ofstream output(staged, std::ios::binary);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) {
      storeFailure();
    }
  }
  // A hard link publishes a completely written immutable file atomically
  // without replacing another publisher's entry. Identical concurrent writers
  // may share it; different bytes are always an integrity failure.
  std::error_code error;
  std::filesystem::create_hard_link(staged, path, error);
  if (error) {
    if (auto existing = readRegistryCacheFile(path, 256U * 1024U * 1024U)) {
      if (*existing != bytes) {
        integrity();
      }
      return;
    }
    storeFailure();
  }
}
void verifyRegistrySource(const std::filesystem::path &root,
                          const std::vector<PackageArchiveEntry> &entries) {
  safePath(root, false);
  std::map<std::string, const PackageArchiveEntry *> expected;
  for (const auto &entry : entries) {
    expected.emplace(entry.path, &entry);
  }
  std::error_code error;
  std::filesystem::recursive_directory_iterator it(root, error), end;
  if (error) {
    storeFailure();
  }
  std::size_t observed = 0;
  while (it != end) {
    BuildInputs::note(it->path());
    const auto status = it->symlink_status(error);
    if (error || std::filesystem::is_symlink(status)) {
      integrity();
    }
    if (std::filesystem::is_regular_file(status)) {
      const auto path = it->path().lexically_relative(root).generic_string();
      const auto wanted = expected.find(path);
      if (wanted == expected.end()) {
        integrity();
      }
      auto contents = readRegistryCacheFile(it->path(), 64U * 1024U * 1024U);
      if (!contents || *contents != wanted->second->contents) {
        integrity();
      }
#if !defined(_WIN32)
      const bool executable =
          (status.permissions() & std::filesystem::perms::owner_exec) !=
          std::filesystem::perms::none;
      if (executable != wanted->second->executable) {
        integrity();
      }
#endif
      ++observed;
    } else if (!std::filesystem::is_directory(status)) {
      integrity();
    }
    it.increment(error);
    if (error) {
      storeFailure();
    }
  }
  if (observed != entries.size()) {
    integrity();
  }
}
} // namespace detail

namespace {
constexpr std::string_view checkedFormat = "gti-checked-package-1";

// The checksum of a package that was found intact, then each of its paths as
// it was, so that a package is only read again after one of those changes.
std::string checkedPackage(std::string_view checksum,
                           const std::filesystem::path &cache) {
#if defined(_WIN32)
  return {};
#endif
  std::string text;
  const auto add = [&](const std::filesystem::path &path) {
    BuildInputs::note(path);
    const auto stamp = InputStamp::of(path);
    for (const auto value :
         {stamp.size, stamp.modifiedNs, stamp.changedNs, stamp.inode})
      text.append(std::to_string(value)).push_back(' ');
    text.append(path.lexically_relative(cache).generic_string())
        .push_back('\n');
    return stamp != InputStamp{};
  };
  bool found = add(cache / "source.gtipkg") && add(cache / "source");
  std::error_code error;
  for (std::filesystem::recursive_directory_iterator
           it(cache / "source", error),
       end;
       found && !error && it != end; it.increment(error))
    found = add(it->path());
  if (!found || error)
    return {};
  return std::string(checkedFormat) + "\n" + std::string(checksum) + "\n" +
         text;
}

} // namespace

LockedRegistryPackage materializeRegistryPackage(
    const RegistrySelection &selection, RegistryProvider &registries,
    RegistryCachePolicy policy, const LockedRegistryPackage *locked) {
  const auto &meta = selection.metadata;
  const auto metadataHash = packageChecksum(selection.metadataText);
  if (locked &&
      (locked->registry != meta.key.registry ||
       locked->package != meta.key.package || locked->version != meta.version ||
       locked->checksum != meta.checksum ||
       locked->metadataChecksum != metadataHash || locked->name != meta.name)) {
    integrity();
  }
  const auto cache =
      registryPackageCache(meta.key, meta.version, meta.checksum);
  const LockedRegistryPackage result{.name = meta.name,
                                     .version = meta.version,
                                     .registry = meta.key.registry,
                                     .package = meta.key.package,
                                     .checksum = meta.checksum,
                                     .metadataChecksum = metadataHash};
  safePath(cache / "source", false);
  const auto found = checkedPackage(meta.checksum, cache);
  if (!found.empty() && detail::readRegistryCacheFile(
                            cache / "checked", 64U * 1024U * 1024U) == found) {
    detail::validateRegistryManifest(cache / "source", meta);
    return result;
  }
  auto bytes = detail::readRegistryCacheFile(cache / "source.gtipkg",
                                             256U * 1024U * 1024U);
  if (!bytes) {
    if (!policy.allowAcquisition) {
      throw RegistryError("GTI-B1703",
                          "Registry archive is not cached; run `gti fetch` "
                          "before offline builds or editor analysis.");
    }
    bytes = registries.get(meta.key.registry)
                .archive(meta.key.package, meta.version, meta.archive);
    if (packageChecksum(*bytes) != meta.checksum) {
      integrity();
    }
    detail::storeRegistryCacheFile(cache / "source.gtipkg", *bytes);
  }
  if (packageChecksum(*bytes) != meta.checksum) {
    integrity();
  }
  auto entries = decodePackageArchive(*bytes);
  const auto source = cache / "source";
  safePath(source, policy.allowMaterialization);
  std::error_code error;
  if (!std::filesystem::exists(source, error)) {
    if (!policy.allowMaterialization) {
      throw RegistryError("GTI-B1703",
                          "Registry source is not materialized; run `gti "
                          "fetch` before builds or editor analysis.");
    }
    if (error) {
      storeFailure();
    }
    const auto staged = stagedArtifactPath(source);
    if (!std::filesystem::create_directory(staged, error) || error) {
      storeFailure();
    }
    StagedDirectory cleanup{staged};
    for (const auto &entry : entries) {
      const auto path = staged / entry.path;
      std::filesystem::create_directories(path.parent_path(), error);
      if (error) {
        storeFailure();
      }
      {
        std::ofstream output(path, std::ios::binary);
        output.write(entry.contents.data(),
                     static_cast<std::streamsize>(entry.contents.size()));
        output.close();
        if (!output) {
          storeFailure();
        }
      }
      const auto permissions = std::filesystem::perms::owner_read |
                               std::filesystem::perms::owner_write |
                               std::filesystem::perms::group_read |
                               std::filesystem::perms::others_read;
      std::filesystem::permissions(
          path,
          permissions |
              (entry.executable ? std::filesystem::perms::owner_exec |
                                      std::filesystem::perms::group_exec |
                                      std::filesystem::perms::others_exec
                                : std::filesystem::perms::none),
          error);
      if (error) {
        storeFailure();
      }
    }
    detail::validateRegistryManifest(staged, meta);
    std::filesystem::rename(staged, source, error);
    if (error) {
      // Another fetch may have won the complete-directory publication race.
      // Verify its source before using it; our private stage is still cleaned.
      std::error_code inspected;
      if (!std::filesystem::is_directory(source, inspected) || inspected) {
        storeFailure();
      }
      detail::verifyRegistrySource(source, entries);
    }
  }
  detail::verifyRegistrySource(source, entries);
  detail::validateRegistryManifest(source, meta);
  if (!found.empty()) {
    const auto staged = stagedArtifactPath(cache / "checked");
    TemporaryArtifact cleanup(staged, true);
    if (writeArtifact(staged, found) == ArtifactWriteStatus::Success)
      static_cast<void>(publishArtifact(staged, cache / "checked"));
  }
  return result;
}
} // namespace lang::driver
