#include "gti/driver/build.h"
#include "../compiler/verified_macro_unit.h"
#include "application_records.h"
#include "checked_library.h"
#include "gti/build_inputs.h"
#include "gti/driver/build_memo.h"
#include "gti/driver/build_report.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/driver/declaration_generation.h"
#include "gti/driver/embedding_library.h"

#include "build_source_identity.h"
#include "compiled_scalar_support.h"
#include "file_digest.h"
#include "gti/build_identity_config.h"
#include "gti/driver/project_records.h"
#include "gti/frontend_cache.h"
#include "gti/hir_expression_cache.h"
#include "gti/llvm_backend.h"
#include "gti/mir_verification_cache.h"
#include "gti/region_check.h"
#include "gti/staged_dependency_cache.h"
#include "gti/support.h"
#include "gti/test_case.h"
#include "native_dependency_fingerprints.h"
#include "sha256.h"
#include "verified_units.h"

#include <llvm/Support/TimeProfiler.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lang::driver {
namespace {

struct StagedDebugBundleCleanup {
  std::filesystem::path path;
  ~StagedDebugBundleCleanup() {
    // This exact path is inside the fresh driver-owned link staging directory.
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
};

// Keep the previous GTI-owned companion until its executable commits. Each
// directory move is atomic; failure before executable commit restores the pair.
class DebugBundlePublication final {
public:
  DebugBundlePublication() = default;
  DebugBundlePublication(const DebugBundlePublication &) = delete;
  DebugBundlePublication &operator=(const DebugBundlePublication &) = delete;
  ~DebugBundlePublication() { static_cast<void>(rollback()); }

  static std::optional<std::string>
  validateDestination(const std::filesystem::path &destination) {
    constexpr std::string_view markerName = ".gti-debug-symbols";
    constexpr std::string_view markerContents = "gti-debug-symbols-v1\n";
    std::error_code error;
    const auto status = std::filesystem::symlink_status(destination, error);
    if (error && error != std::errc::no_such_file_or_directory)
      return error.message();
    const bool exists = std::filesystem::exists(status);
    if (exists) {
      if (!std::filesystem::is_directory(status))
        return "refusing to replace a non-directory or symlink debug bundle";
      const auto marker = destination / markerName;
      error.clear();
      if (!std::filesystem::is_regular_file(
              std::filesystem::symlink_status(marker, error)) ||
          error)
        return "refusing to replace a debug bundle not owned by GTI";
      std::ifstream input(marker);
      std::string contents(markerContents.size(), '\0');
      input.read(contents.data(),
                 static_cast<std::streamsize>(contents.size()));
      if (!input || contents != markerContents ||
          input.peek() != std::char_traits<char>::eof())
        return "refusing to replace a debug bundle not owned by GTI";
    }
    return std::nullopt;
  }

  std::optional<std::string> publish(const std::filesystem::path &staged,
                                     const std::filesystem::path &destination) {
    constexpr std::string_view markerName = ".gti-debug-symbols";
    constexpr std::string_view markerContents = "gti-debug-symbols-v1\n";
    std::error_code error;
    if (!std::filesystem::is_directory(
            std::filesystem::symlink_status(staged, error)) ||
        error)
      return "staged debug bundle is not a regular directory";
    if (const auto failure = validateDestination(destination))
      return failure;
    error.clear();
    const bool exists = std::filesystem::exists(destination, error);
    if (error)
      return error.message();
    if (writeArtifact(staged / markerName, markerContents) !=
        ArtifactWriteStatus::Success)
      return "cannot mark staged debug bundle as GTI-owned";
#if !defined(_WIN32)
    struct stat identity{};
    if (::lstat(staged.c_str(), &identity) != 0 || !S_ISDIR(identity.st_mode))
      return "cannot identify staged debug bundle directory";
    device = static_cast<std::uintmax_t>(identity.st_dev);
    inode = static_cast<std::uintmax_t>(identity.st_ino);
#else
    return "debug companion publication requires native directory identity "
           "support";
#endif
    destinationPath = destination;
    stagedPath = staged;
    backupPath = stagedArtifactPath(destination);
    if (exists) {
      error.clear();
      std::filesystem::rename(destination, backupPath, error);
      if (error) {
        finished = true;
        return error.message();
      }
      previous = true;
    }
    error.clear();
    std::filesystem::rename(staged, destination, error);
    if (error) {
      const auto detail = error.message();
      const auto restore = rollback();
      return restore ? detail + "; " + *restore : detail;
    }
    installed = true;
    return std::nullopt;
  }

  std::optional<std::string> rollback() {
    if (finished || destinationPath.empty())
      return std::nullopt;
    finished = true;
    std::error_code error;
    if (installed) {
#if !defined(_WIN32)
      struct stat current{};
      if (::lstat(destinationPath.c_str(), &current) != 0 ||
          !S_ISDIR(current.st_mode) ||
          static_cast<std::uintmax_t>(current.st_dev) != device ||
          static_cast<std::uintmax_t>(current.st_ino) != inode)
        return "debug bundle changed during publication; previous bundle "
               "retained at '" +
               backupPath.string() + "'";
#endif
      std::filesystem::rename(destinationPath, stagedPath, error);
      if (error)
        return "cannot retire failed debug publication; previous bundle "
               "retained at '" +
               backupPath.string() + "': " + error.message();
      installed = false;
    }
    if (previous) {
      error.clear();
      std::filesystem::rename(backupPath, destinationPath, error);
      if (error)
        return "previous debug bundle retained at '" + backupPath.string() +
               "' (restore failed: " + error.message() + ")";
    }
    return std::nullopt;
  }

  std::optional<std::string> commit() {
    finished = true;
    if (!previous)
      return std::nullopt;
    std::error_code error;
    std::filesystem::remove_all(backupPath, error);
    if (error)
      return "published debug pair, but previous GTI-owned bundle remains at "
             "'" +
             backupPath.string() + "': " + error.message();
    return std::nullopt;
  }

private:
  std::filesystem::path destinationPath;
  std::filesystem::path stagedPath;
  std::filesystem::path backupPath;
  std::uintmax_t device = 0;
  std::uintmax_t inode = 0;
  bool previous = false;
  bool installed = false;
  bool finished = false;
};

std::optional<std::string>
debugBundleSourceCollision(const std::filesystem::path &symbols,
                           const SourceManager &sources,
                           const std::filesystem::path &representation) {
  std::error_code error;
  const auto canonical = std::filesystem::weakly_canonical(symbols, error);
  if (error)
    return "cannot inspect debug bundle path: " + error.message();
  const auto generated =
      std::filesystem::weakly_canonical(representation, error);
  if (error)
    return "cannot establish backend representation containment for debug "
           "publication";
  const auto relativeGenerated = generated.lexically_relative(canonical);
  if (!relativeGenerated.empty() && !relativeGenerated.is_absolute() &&
      *relativeGenerated.begin() != "..")
    return "debug bundle conflicts with the requested backend representation";
  for (const auto &name : sources.names()) {
    const auto source = std::filesystem::weakly_canonical(name, error);
    if (error)
      return "cannot establish loaded source containment for debug publication";
    const auto relative = source.lexically_relative(canonical);
    if (!relative.empty() && !relative.is_absolute() &&
        *relative.begin() != "..")
      return "refusing to replace debug bundle containing loaded source '" +
             name + "'";
  }
  return std::nullopt;
}

constexpr std::string_view cacheSchema = "gti-build-cache-v4";
constexpr std::string_view objectCacheSchema = "gti-build-cache-v6";
constexpr std::string_view embeddingCacheSchema = "gti-embedding-cache-v1";

bool embeddingBuild(const ExecutableBuildRequest &request) {
  return request.compilation().program().kind == ProgramKind::Library;
}

std::string embeddingName(const ExecutableBuildRequest &request) {
  const auto stem = request.output().stem().string();
  return stem.starts_with("lib") ? stem.substr(3) : stem;
}

std::filesystem::path embeddingHeader(const ExecutableBuildRequest &request) {
  return request.output().parent_path() / (embeddingName(request) + ".h");
}

bool nativeObjectCache(const ExecutableBuildRequest &request) {
  return request.compilation().backend() == BackendKind::Llvm;
}

bool darwinDeploymentArgument(std::string_view argument) {
  const auto changesDeployment = [](std::string_view component) {
    const auto option = component.substr(0, component.find('='));
    return (option.starts_with("-m") && option.ends_with("-version-min")) ||
           option == "-macosx_version_min" || option == "-macos_version_min" ||
           option == "-iphoneos_version_min" ||
           option == "-ios_simulator_version_min" ||
           option == "-tvos_version_min" ||
           option == "-tvos_simulator_version_min" ||
           option == "-watchos_version_min" ||
           option == "-watchos_simulator_version_min" ||
           option == "-mtargetos" || option == "-platform_version" ||
           option == "-sdk_version" || option == "-target-sdk-version" ||
           option == "-darwin-target-variant" ||
           option == "-darwin-target-variant-triple" ||
           option == "-darwin-target-variant-sdk-version";
  };
  if (argument.starts_with("-Xlinker="))
    return changesDeployment(
        argument.substr(std::string_view("-Xlinker=").size()));
  if (!argument.starts_with("-Wl,"))
    return changesDeployment(argument);
  argument.remove_prefix(std::string_view("-Wl,").size());
  while (true) {
    const auto separator = argument.find(',');
    if (changesDeployment(argument.substr(0, separator)))
      return true;
    if (separator == std::string_view::npos)
      return false;
    argument.remove_prefix(separator + 1);
  }
}

std::string_view buildCacheSchema(const ExecutableBuildRequest &request) {
  if (embeddingBuild(request))
    return embeddingCacheSchema;
  return nativeObjectCache(request) ? objectCacheSchema : cacheSchema;
}

std::string_view cacheRepresentationFile(bool object) {
  return object ? "artifact.o" : "generated.cpp";
}
// The primary filename stays stable for existing one-object builds. The
// numeric suffixes are derived from order, never read as paths from metadata.
std::string cacheObjectFile(std::size_t index) {
  return index == 0 ? "artifact.o" : "artifact-" + std::to_string(index) + ".o";
}

using detail::IdentityBuilder;

std::string digestText(std::string_view text) {
  Sha256 hash;
  hash.update(text);
  return hash.finishHex();
}

template <typename Value>
void append(std::vector<Value> &destination, const std::vector<Value> &source) {
  destination.insert(destination.end(), source.begin(), source.end());
}

std::optional<std::string> createParent(const std::filesystem::path &artifact) {
  const std::filesystem::path parent = artifact.parent_path();
  if (parent.empty()) {
    return std::nullopt;
  }
  std::error_code error;
  std::filesystem::create_directories(parent, error);
  if (!error) {
    return std::nullopt;
  }
  return "gti: failed to create output directory '" + parent.string() +
         "': " + error.message();
}

bool pathIsWithin(const std::filesystem::path &root,
                  const std::filesystem::path &candidate) {
  auto rootPart = root.begin();
  auto candidatePart = candidate.begin();
  for (; rootPart != root.end() && candidatePart != candidate.end();
       ++rootPart, ++candidatePart) {
    if (*rootPart != *candidatePart) {
      return false;
    }
  }
  return rootPart == root.end();
}

std::optional<std::string>
managedPathDiagnostic(const ManagedOutputPolicy &policy,
                      const std::filesystem::path &artifact, bool create) {
  std::error_code error;
  const std::filesystem::path trustedRoot =
      std::filesystem::absolute(policy.trustedRoot, error).lexically_normal();
  if (error || trustedRoot.empty() || trustedRoot == trustedRoot.root_path()) {
    return "gti: refusing an invalid managed output root '" +
           policy.trustedRoot.string() + "'";
  }

  error.clear();
  const std::filesystem::file_status trustedRootStatus =
      std::filesystem::symlink_status(trustedRoot, error);
  if (error || !std::filesystem::exists(trustedRootStatus)) {
    return "gti: refusing unavailable managed output trust root '" +
           policy.trustedRoot.string() + "'";
  }
  if (std::filesystem::is_symlink(trustedRootStatus)) {
    return "gti: refusing symbolic-link managed output trust root '" +
           policy.trustedRoot.string() + "'";
  }
  if (!std::filesystem::is_directory(trustedRootStatus)) {
    return "gti: managed output trust root is not a directory: '" +
           policy.trustedRoot.string() + "'";
  }

  error.clear();
  const std::filesystem::path outputRoot =
      std::filesystem::absolute(policy.outputRoot, error).lexically_normal();
  if (error || outputRoot == trustedRoot ||
      !pathIsWithin(trustedRoot, outputRoot)) {
    return "gti: refusing managed output root '" + policy.outputRoot.string() +
           "' outside its trusted project root";
  }

  error.clear();
  const std::filesystem::path absoluteArtifact =
      std::filesystem::absolute(artifact, error).lexically_normal();
  if (error || absoluteArtifact == outputRoot ||
      !pathIsWithin(outputRoot, absoluteArtifact)) {
    return "gti: refusing artifact path '" + artifact.string() +
           "' outside the managed project output root";
  }

  const std::filesystem::path parent = absoluteArtifact.parent_path();
  std::filesystem::path current = trustedRoot;
  const std::filesystem::path relative = parent.lexically_relative(trustedRoot);
  for (const std::filesystem::path &component : relative) {
    if (component.empty() || component == ".") {
      continue;
    }
    if (component == "..") {
      return "gti: refusing artifact path '" + artifact.string() +
             "' outside its trusted project root";
    }
    current /= component;

    error.clear();
    std::filesystem::file_status status =
        std::filesystem::symlink_status(current, error);
    const bool missing = error == std::errc::no_such_file_or_directory ||
                         (!error && !std::filesystem::exists(status));
    if (missing) {
      error.clear();
      if (!create) {
        return std::nullopt;
      }
      std::filesystem::create_directory(current, error);
      if (error) {
        return "gti: failed to create managed output directory '" +
               current.string() + "': " + error.message();
      }
      error.clear();
      status = std::filesystem::symlink_status(current, error);
    }
    if (error) {
      return "gti: failed to inspect managed output directory '" +
             current.string() + "': " + error.message();
    }
    if (std::filesystem::is_symlink(status)) {
      return "gti: refusing to traverse symbolic-link managed output "
             "directory '" +
             current.string() + "'";
    }
    if (!std::filesystem::is_directory(status)) {
      return "gti: managed output path component is not a directory: '" +
             current.string() + "'";
    }
  }

  error.clear();
  const std::filesystem::file_status artifactStatus =
      std::filesystem::symlink_status(absoluteArtifact, error);
  const bool artifactMissing =
      error == std::errc::no_such_file_or_directory ||
      (!error && !std::filesystem::exists(artifactStatus));
  if (artifactMissing) {
    error.clear();
  } else if (error) {
    return "gti: failed to inspect managed output artifact '" +
           absoluteArtifact.string() + "': " + error.message();
  } else if (std::filesystem::is_symlink(artifactStatus)) {
    return "gti: refusing symbolic-link managed output artifact '" +
           absoluteArtifact.string() + "'";
  }
  return std::nullopt;
}

std::filesystem::path normalizedAbsolute(const std::filesystem::path &path) {
  std::error_code error;
  std::filesystem::path absolute = std::filesystem::absolute(path, error);
  if (error) {
    absolute = path;
    error.clear();
  }
  std::filesystem::path canonical =
      std::filesystem::weakly_canonical(absolute, error);
  return error ? absolute.lexically_normal() : canonical;
}

std::optional<BuildFileProvenance>
captureFileProvenance(const std::filesystem::path &path,
                      std::string &errorMessage) {
  const std::filesystem::path canonical = normalizedAbsolute(path);
  const std::optional<FileDigest> digest = digestFile(canonical, errorMessage);
  if (!digest) {
    return std::nullopt;
  }
  return BuildFileProvenance{.canonicalPath = canonical,
                             .bytes = digest->size,
                             .sha256 = digest->hash};
}

bool addFileIdentity(IdentityBuilder &identity, std::string_view label,
                     const std::filesystem::path &path, bool includePath,
                     std::string &errorMessage) {
  const std::optional<FileDigest> digest = digestFile(path, errorMessage);
  if (!digest) {
    return false;
  }
  identity.add(std::string(label) + ".begin", "file");
  if (includePath) {
    identity.add(std::string(label) + ".path",
                 normalizedAbsolute(path).generic_string());
  }
  identity.add(std::string(label) + ".size",
               static_cast<std::uint64_t>(digest->size));
  identity.add(std::string(label) + ".sha256", digest->hash);
  return true;
}

struct DirectoryIdentityEntry {
  std::string relativePath;
  std::string kind;
  std::filesystem::path path;
  std::string symlinkTarget;
};

bool addDirectoryIdentity(IdentityBuilder &identity, std::string_view label,
                          const std::filesystem::path &directory,
                          bool includePath, std::string &errorMessage,
                          std::string_view excludedTopLevel = {}) {
  std::error_code error;
  if (!std::filesystem::is_directory(directory, error) || error) {
    errorMessage = "cannot inspect directory '" + directory.string() +
                   "': " + (error ? error.message() : "not a directory");
    return false;
  }

  std::vector<DirectoryIdentityEntry> entries;
  BuildInputs::note(directory);
  std::filesystem::recursive_directory_iterator iterator(directory, error);
  const std::filesystem::recursive_directory_iterator end;
  if (error) {
    errorMessage = "cannot enumerate directory '" + directory.string() +
                   "': " + error.message();
    return false;
  }
  while (iterator != end) {
    const std::filesystem::directory_entry entry = *iterator;
    const std::filesystem::path relative =
        entry.path().lexically_relative(directory);
    if (!excludedTopLevel.empty() &&
        relative.generic_string() == excludedTopLevel) {
      iterator.disable_recursion_pending();
      iterator.increment(error);
      if (error) {
        errorMessage = "cannot enumerate directory '" + directory.string() +
                       "': " + error.message();
        return false;
      }
      continue;
    }
    BuildInputs::note(entry.path());
    error.clear();
    const std::filesystem::file_status status = entry.symlink_status(error);
    if (error) {
      errorMessage =
          "cannot inspect '" + entry.path().string() + "': " + error.message();
      return false;
    }

    DirectoryIdentityEntry record{.relativePath = relative.generic_string(),
                                  .path = entry.path()};
    if (std::filesystem::is_symlink(status)) {
      record.kind = "symlink";
      error.clear();
      record.symlinkTarget =
          std::filesystem::read_symlink(entry.path(), error).generic_string();
      if (error) {
        errorMessage = "cannot inspect symbolic link '" +
                       entry.path().string() + "': " + error.message();
        return false;
      }
      error.clear();
      if (std::filesystem::is_directory(entry.path(), error) && !error) {
        errorMessage = "directory '" + directory.string() +
                       "' contains a symbolic link to a directory ('" +
                       entry.path().string() +
                       "'), which cannot be tracked safely";
        return false;
      }
    } else if (std::filesystem::is_regular_file(status)) {
      record.kind = "file";
    } else if (std::filesystem::is_directory(status)) {
      record.kind = "directory";
    } else {
      record.kind = "other";
    }
    entries.push_back(std::move(record));
    iterator.increment(error);
    if (error) {
      errorMessage = "cannot enumerate directory '" + directory.string() +
                     "': " + error.message();
      return false;
    }
  }

  std::sort(entries.begin(), entries.end(),
            [](const DirectoryIdentityEntry &left,
               const DirectoryIdentityEntry &right) {
              return left.relativePath < right.relativePath;
            });
  identity.add(std::string(label) + ".begin", "directory");
  if (!excludedTopLevel.empty()) {
    identity.add(std::string(label) + ".excluded-top-level", excludedTopLevel);
  }
  if (includePath) {
    identity.add(std::string(label) + ".path",
                 normalizedAbsolute(directory).generic_string());
  }
  identity.add(std::string(label) + ".entries",
               static_cast<std::uint64_t>(entries.size()));
  for (const DirectoryIdentityEntry &entry : entries) {
    identity.add(std::string(label) + ".entry.path", entry.relativePath);
    identity.add(std::string(label) + ".entry.kind", entry.kind);
    if (entry.kind == "symlink") {
      identity.add(std::string(label) + ".entry.target", entry.symlinkTarget);
      error.clear();
      if (std::filesystem::is_regular_file(entry.path, error) && !error &&
          !addFileIdentity(identity, std::string(label) + ".entry.contents",
                           entry.path, false, errorMessage)) {
        return false;
      }
    } else if (entry.kind == "file" &&
               !addFileIdentity(identity,
                                std::string(label) + ".entry.contents",
                                entry.path, false, errorMessage)) {
      return false;
    }
  }
  return true;
}

std::optional<std::filesystem::path>
resolveExecutableForIdentity(std::string_view command) {
  const std::filesystem::path requested(command);
  const auto usable = [](const std::filesystem::path &candidate) {
    std::error_code error;
    return std::filesystem::is_regular_file(candidate, error) && !error;
  };
  if (requested.is_absolute() || requested.has_parent_path()) {
    return usable(requested) ? std::optional<std::filesystem::path>(
                                   normalizedAbsolute(requested))
                             : std::nullopt;
  }

  const char *configuredPath = std::getenv("PATH");
  if (configuredPath == nullptr) {
    return std::nullopt;
  }
#if defined(_WIN32)
  constexpr char separator = ';';
#else
  constexpr char separator = ':';
#endif
  std::string_view searchPath(configuredPath);
  while (true) {
    const std::size_t next = searchPath.find(separator);
    const std::string_view component = searchPath.substr(0, next);
    const std::filesystem::path directory =
        component.empty() ? std::filesystem::path(".")
                          : std::filesystem::path(component);
    std::filesystem::path candidate = directory / requested;
    if (usable(candidate)) {
      return normalizedAbsolute(candidate);
    }
#if defined(_WIN32)
    if (candidate.extension().empty()) {
      candidate += ".exe";
      if (usable(candidate)) {
        return normalizedAbsolute(candidate);
      }
    }
#endif
    if (next == std::string_view::npos) {
      break;
    }
    searchPath.remove_prefix(next + 1);
  }
  return std::nullopt;
}

// What a compiler reports as its version, asked once per process while its
// file stays the same.
std::shared_future<ProcessResult>
askCompilerVersion(const std::string &compiler) {
  using Written = std::filesystem::file_time_type;
  static std::mutex mutex;
  static std::map<std::pair<std::string, Written>,
                  std::shared_future<ProcessResult>>
      reports;
  Written written{};
  std::error_code error;
  if (const auto executable = resolveExecutableForIdentity(compiler))
    written = std::filesystem::last_write_time(*executable, error);
  const std::lock_guard lock(mutex);
  auto &report = reports[{compiler, error ? Written{} : written}];
  if (!report.valid())
    report = std::async(std::launch::async, [compiler] {
               return invokeProcess({compiler, "--version"},
                                    {.outputMode = ProcessOutputMode::Capture,
                                     .captureSuccessfulOutput = true,
                                     .description = "compiler identity probe"});
             }).share();
  return report;
}

// Adds a compiler's command, executable content and version report to the
// identity. `mirror`, when given, receives the same facts, so a second
// identity (the native discovery memo context) can share one version probe.
bool addCompilerIdentity(IdentityBuilder &identity, std::string_view label,
                         const std::string &compiler, std::string &errorMessage,
                         IdentityBuilder *mirror = nullptr) {
  const std::optional<std::filesystem::path> executable =
      resolveExecutableForIdentity(compiler);
  if (!executable) {
    errorMessage = "cannot resolve compiler executable '" + compiler + "'";
    return false;
  }
  const std::optional<FileDigest> digest =
      digestFile(*executable, errorMessage);
  if (!digest) {
    return false;
  }
  const auto report = askCompilerVersion(compiler);
  const ProcessResult &version = report.get();
  if (!version.succeeded()) {
    errorMessage = version.driverDiagnostic.value_or(
        "compiler identity probe failed for '" + compiler + "'");
    return false;
  }
  for (IdentityBuilder *builder : {&identity, mirror}) {
    if (builder == nullptr) {
      continue;
    }
    builder->add(std::string(label) + ".command", compiler);
    builder->add(std::string(label) + ".executable.begin", "file");
    builder->add(std::string(label) + ".executable.path",
                 normalizedAbsolute(*executable).generic_string());
    builder->add(std::string(label) + ".executable.size",
                 static_cast<std::uint64_t>(digest->size));
    builder->add(std::string(label) + ".executable.sha256", digest->hash);
    builder->add(std::string(label) + ".version", version.output);
  }
  return true;
}

std::optional<std::string>
logicalSourceName(const SourceUnit &unit,
                  const std::filesystem::path &sourceRoot) {
  if (unit.standardLibraryName) {
    return "stdlib:" + *unit.standardLibraryName;
  }
  if (unit.prelude || unit.role == SourceUnitRole::Prelude) {
    return "prelude";
  }
  if (unit.packageIdentity && unit.packageRelativePath) {
    return "package:" + *unit.packageIdentity + ":" + *unit.packageRelativePath;
  }

  const std::filesystem::path root = normalizedAbsolute(sourceRoot);
  const std::filesystem::path source = normalizedAbsolute(unit.path);
  if (pathIsWithin(root, source)) {
    const std::filesystem::path relative = source.lexically_relative(root);
    if (!relative.empty() && !relative.is_absolute()) {
      return "package:" + relative.generic_string();
    }
  }
  // An application include outside the package is an explicit path-semantic
  // input. Keeping its canonical path avoids unsafe reuse after it moves.
  return "external:" + source.generic_string();
}

} // namespace

std::future<void> identifyCompilers(std::vector<std::string> compilers) {
  return std::async(std::launch::async, [compilers = std::move(compilers)] {
    for (const auto &compiler : compilers)
      static_cast<void>(askCompilerVersion(compiler));
    std::string unavailable;
    if (const auto backend =
            queryLlvmBackendIdentity(TargetInfo::host(), {}, unavailable))
      static_cast<void>(
          digestCompilerImage(backend->compilerExecutable, unavailable));
  });
}

std::optional<std::string>
managedExecutableDiagnostic(const ManagedOutputPolicy &policy,
                            const std::filesystem::path &executable) {
  if (const std::optional<std::string> diagnostic =
          managedPathDiagnostic(policy, executable, false)) {
    return diagnostic;
  }

  std::error_code error;
  const std::filesystem::file_status status =
      std::filesystem::symlink_status(executable, error);
  const bool missing = error == std::errc::no_such_file_or_directory ||
                       (!error && !std::filesystem::exists(status));
  if (missing) {
    return "gti: managed executable does not exist: '" + executable.string() +
           "'";
  }
  if (error) {
    return "gti: failed to inspect managed executable '" + executable.string() +
           "': " + error.message();
  }
  if (!std::filesystem::is_regular_file(status)) {
    return "gti: managed executable is not a regular file: '" +
           executable.string() + "'";
  }
#if !defined(_WIN32)
  constexpr std::filesystem::perms executableBits =
      std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
      std::filesystem::perms::others_exec;
  if ((status.permissions() & executableBits) == std::filesystem::perms::none) {
    return "gti: managed executable is not executable: '" +
           executable.string() + "'";
  }
#endif
  return std::nullopt;
}

namespace detail {

std::optional<BuildSourceMaterialProjection>
projectBuildSourceMaterials(const CompilationInputs &inputs,
                            const std::filesystem::path &sourceRoot,
                            std::string &errorMessage) {
  BuildSourceMaterialProjection projection;
  std::unordered_map<const std::string *, std::string> embeddedDigests;
  projection.units.reserve(inputs.sourceGraph.sourceUnits().size());
  projection.logicalNamesById.resize(inputs.sourceGraph.sourceUnits().size() +
                                     1);
  for (const SourceUnit &unit : inputs.sourceGraph.sourceUnits()) {
    std::optional<std::string> name = logicalSourceName(unit, sourceRoot);
    if (name && *name == "prelude") {
      const auto &roots = inputs.sourceGraph.preludeRoots();
      const auto position = std::find(roots.begin(), roots.end(), unit.id);
      if (position != roots.end() && position != roots.begin()) {
        *name += ":" + std::to_string(std::distance(roots.begin(), position));
      }
    }
    if (!name) {
      errorMessage = "cannot derive a logical source name for '" +
                     unit.path.string() + "'";
      return std::nullopt;
    }
    if (unit.id >= projection.logicalNamesById.size()) {
      errorMessage = "source graph contains an invalid unit identifier";
      return std::nullopt;
    }
    const std::string *source = inputs.sources.find(unit.path.string());
    if (source == nullptr) {
      errorMessage =
          "loaded source text is missing for '" + unit.path.string() + "'";
      return std::nullopt;
    }
    projection.logicalNamesById[unit.id] = *name;
    projection.units.push_back({.id = unit.id,
                                .role = unit.role,
                                .logicalIdentity = *name,
                                .entry = unit.entry,
                                .prelude = unit.prelude,
                                .bytes = source->size(),
                                .sha256 = digestText(*source)});
    for (const auto &file : unit.embeddedFiles) {
      std::optional<std::string> sha256;
      if (file.bytes) {
        const auto [entry, inserted] =
            embeddedDigests.try_emplace(file.bytes.get());
        if (inserted)
          entry->second = digestText(*file.bytes);
        sha256 = entry->second;
      }
      projection.embeddedFiles.push_back({.source = *name,
                                          .offset = file.keyword.position,
                                          .storageOffset = file.storageOffset,
                                          .sha256 = std::move(sha256)});
    }
  }
  std::sort(projection.embeddedFiles.begin(), projection.embeddedFiles.end(),
            [](const auto &left, const auto &right) {
              return std::tie(left.source, left.offset) <
                     std::tie(right.source, right.offset);
            });
  std::sort(projection.units.begin(), projection.units.end(),
            [](const BuildSourceMaterialRecord &left,
               const BuildSourceMaterialRecord &right) {
              return left.logicalIdentity < right.logicalIdentity;
            });
  for (std::size_t index = 1; index < projection.units.size(); ++index) {
    if (projection.units[index - 1].logicalIdentity ==
        projection.units[index].logicalIdentity) {
      errorMessage = "source graph contains duplicate logical unit '" +
                     projection.units[index].logicalIdentity + "'";
      return std::nullopt;
    }
  }

  const std::vector<SourceUnitId> &preludeRoots =
      inputs.sourceGraph.preludeRoots();
  projection.preludeRoots.reserve(preludeRoots.size());
  for (const SourceUnitId root : preludeRoots) {
    if (root == 0 || root >= projection.logicalNamesById.size() ||
        projection.logicalNamesById[root].empty()) {
      errorMessage = "source graph contains an invalid prelude root";
      return std::nullopt;
    }
    const SourceUnit *unit = inputs.sourceGraph.findUnit(root);
    if (unit == nullptr ||
        (unit->role != SourceUnitRole::Prelude && !unit->prelude)) {
      errorMessage = "source graph prelude root does not name a prelude unit";
      return std::nullopt;
    }
    projection.preludeRoots.push_back(projection.logicalNamesById[root]);
  }

  projection.dependencyEdges.reserve(
      inputs.sourceGraph.dependencyEdges().size());
  for (const SourceDependency &dependency :
       inputs.sourceGraph.dependencyEdges()) {
    if (dependency.source >= projection.logicalNamesById.size() ||
        dependency.target >= projection.logicalNamesById.size() ||
        projection.logicalNamesById[dependency.source].empty() ||
        projection.logicalNamesById[dependency.target].empty()) {
      errorMessage = "source graph contains an invalid dependency edge";
      return std::nullopt;
    }
    projection.dependencyEdges.push_back(
        projection.logicalNamesById[dependency.source] + "\n" +
        projection.logicalNamesById[dependency.target] + "\n" +
        std::to_string(static_cast<unsigned>(dependency.kind)));
  }
  std::sort(projection.dependencyEdges.begin(),
            projection.dependencyEdges.end());
  return projection;
}

void appendBuildSourceMaterialsIdentity(
    IdentityBuilder &identity,
    const BuildSourceMaterialProjection &projection) {
  identity.add("source.units",
               static_cast<std::uint64_t>(projection.units.size()));
  for (const BuildSourceMaterialRecord &record : projection.units) {
    identity.add("source.name", record.logicalIdentity);
    identity.add("source.role", static_cast<std::uint64_t>(record.role));
    identity.add("source.entry", static_cast<std::uint64_t>(record.entry));
    identity.add("source.prelude", static_cast<std::uint64_t>(record.prelude));
    identity.add("source.size", static_cast<std::uint64_t>(record.bytes));
    identity.add("source.sha256", record.sha256);
  }
  for (const auto &file : projection.embeddedFiles) {
    identity.add("source.embed.unit", file.source);
    identity.add("source.embed.offset", file.offset);
    identity.add("source.embed.storage-offset", file.storageOffset);
    identity.add("source.embed.sha256", file.sha256.value_or(""));
  }
  identity.add("source.prelude-roots",
               static_cast<std::uint64_t>(projection.preludeRoots.size()));
  for (const std::string &root : projection.preludeRoots) {
    identity.add("source.prelude-root", root);
  }
  identity.add("source.edges",
               static_cast<std::uint64_t>(projection.dependencyEdges.size()));
  for (const std::string &edge : projection.dependencyEdges) {
    identity.add("source.edge", edge);
  }
}

std::string
buildSourceMaterialsSha256(const BuildSourceMaterialProjection &projection) {
  IdentityBuilder identity;
  appendBuildSourceMaterialsIdentity(identity, projection);
  return identity.finish();
}

} // namespace detail

namespace {

bool addSourceIdentity(IdentityBuilder &identity,
                       const CompilationInputs &inputs,
                       const std::filesystem::path &sourceRoot,
                       std::string &errorMessage) {
  const std::optional<detail::BuildSourceMaterialProjection> projection =
      detail::projectBuildSourceMaterials(inputs, sourceRoot, errorMessage);
  if (!projection) {
    return false;
  }
  detail::appendBuildSourceMaterialsIdentity(identity, *projection);
  if (const auto &owners = inputs.sourceGraph.sourceOwners())
    identity.add("source.owner-registry", owners->resolutionIdentity());
  return true;
}

std::optional<BuildSourceProvenance>
captureBuildSourceProvenance(const CompilationRequest &request,
                             const CompilationInputs &inputs,
                             std::string &errorMessage) {
  BuildSourceProvenance provenance;
  provenance.entryRoot = inputs.sourceGraph.entryUnit();
  provenance.preludeRoots = inputs.sourceGraph.preludeRoots();
  provenance.compilationOrder = inputs.sourceGraph.compilationOrder();

  const std::filesystem::path logicalRoot = request.entry().parent_path();
  const std::optional<detail::BuildSourceMaterialProjection> projection =
      detail::projectBuildSourceMaterials(inputs, logicalRoot, errorMessage);
  if (!projection) {
    return std::nullopt;
  }
  std::vector<const detail::BuildSourceMaterialRecord *> projectedById(
      projection->logicalNamesById.size());
  for (const detail::BuildSourceMaterialRecord &record : projection->units) {
    projectedById[record.id] = &record;
  }
  for (const SourceUnit &unit : inputs.sourceGraph.sourceUnits()) {
    if (unit.id >= projectedById.size() || projectedById[unit.id] == nullptr) {
      errorMessage = "source material projection is missing a loaded unit";
      return std::nullopt;
    }
    const detail::BuildSourceMaterialRecord &projected =
        *projectedById[unit.id];
    BuildSourceUnitProvenance record{
        .id = unit.id,
        .role = unit.role,
        .material = {.canonicalPath = normalizedAbsolute(unit.path),
                     .bytes = projected.bytes,
                     .sha256 = projected.sha256},
        .logicalIdentity = projected.logicalIdentity,
        .standardLibraryName = unit.standardLibraryName,
        .packageIdentity = unit.packageIdentity,
        .packageRelativePath = unit.packageRelativePath,
        .entry = unit.entry,
        .prelude = unit.prelude,
    };
    provenance.units.push_back(std::move(record));
  }

  for (const SourceDependency &dependency :
       inputs.sourceGraph.dependencyEdges()) {
    if (inputs.sourceGraph.findUnit(dependency.source) == nullptr ||
        inputs.sourceGraph.findUnit(dependency.target) == nullptr) {
      errorMessage = "source graph contains an invalid dependency edge";
      return std::nullopt;
    }
    provenance.dependencies.push_back(
        {.source = dependency.source,
         .target = dependency.target,
         .kind = dependency.kind,
         .includeSpelling = dependency.includeSpelling,
         .includeOccurrence = dependency.includeOccurrence});
  }
  provenance.materialsSha256 = detail::buildSourceMaterialsSha256(*projection);
  return provenance;
}

template <typename Value>
void addScalarSequence(IdentityBuilder &identity, std::string_view label,
                       const std::vector<Value> &values) {
  identity.add(std::string(label) + ".count",
               static_cast<std::uint64_t>(values.size()));
  for (const Value &value : values) {
    identity.add(label, std::string_view(value));
  }
}

bool addPathFileSequence(IdentityBuilder &identity, std::string_view label,
                         const std::vector<std::filesystem::path> &paths,
                         bool includePath, std::string &errorMessage) {
  identity.add(std::string(label) + ".count",
               static_cast<std::uint64_t>(paths.size()));
  for (const std::filesystem::path &path : paths) {
    if (!addFileIdentity(identity, label, path, includePath, errorMessage)) {
      return false;
    }
  }
  return true;
}

bool addPathDirectorySequence(IdentityBuilder &identity, std::string_view label,
                              const std::vector<std::filesystem::path> &paths,
                              bool includePath, std::string &errorMessage) {
  identity.add(std::string(label) + ".count",
               static_cast<std::uint64_t>(paths.size()));
  for (const std::filesystem::path &path : paths) {
    if (!addDirectoryIdentity(identity, label, path, includePath,
                              errorMessage)) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> readTextFile(
    const std::filesystem::path &path, std::string &errorMessage,
    std::size_t maximumBytes = std::numeric_limits<std::size_t>::max());
bool publishTextAtomically(const std::filesystem::path &destination,
                           std::string_view contents,
                           std::string &errorMessage);

std::vector<std::filesystem::path>
nativeCppIncludeDirectories(const ToolchainLayout &toolchain,
                            const NativeInputs &additional);

struct ResolvedNativeLibrary {
  std::string name;
  std::filesystem::path file;
};

struct ResolvedNativeFramework {
  std::string name;
  std::filesystem::path file;
};

// The concrete files a native link configuration resolved to, established
// before any cache key exists. `nativeCacheBypassDetail` fills this in while
// deciding whether every link input has an exact identity; `buildCacheKey`
// then records the resolution so a `-l` name that would answer with a
// different file cannot reuse an entry.
struct NativeLinkIdentityPlan {
  bool hasUnresolvedLibrary = false;
  std::vector<ResolvedNativeLibrary> libraries;
  std::vector<ResolvedNativeFramework> frameworks;
};

constexpr std::string_view nativeDiscoverySchema = "gti-native-discovery-v2";
constexpr std::string_view nativeDiscoveryDirectory = "native-discovery";

using detail::NativeFileStamp;

std::uint64_t wallClockNs() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

struct DiscoveredDependency {
  std::string path;
  FileDigest digest;
  NativeFileStamp stamp;
};

struct WatchedDirectory {
  std::string path;
  std::string namesDigest;
};

// One probe's outcome: the preprocessed unit's digest, every file the
// preprocessor opened (sorted by path) and the directories whose entry names
// decided include resolution. Persisted beneath the cache root so an unchanged
// source skips the preprocessor on later lookups.
struct NativeDiscoveryRecord {
  std::uint64_t writtenNs = 0;
  FileDigest preprocessed;
  std::vector<DiscoveredDependency> dependencies;
  std::vector<WatchedDirectory> directories;
};

std::string renderNativeDiscoveryRecord(const NativeDiscoveryRecord &record) {
  std::string text = std::string(nativeDiscoverySchema) + "\n" + "written " +
                     std::to_string(record.writtenNs) + "\n" + "preprocessed " +
                     record.preprocessed.hash + " " +
                     std::to_string(record.preprocessed.size) + "\n";
  for (const WatchedDirectory &directory : record.directories) {
    text += "directory " + directory.namesDigest + " " + directory.path + "\n";
  }
  for (const DiscoveredDependency &dependency : record.dependencies) {
    text += "dependency " + dependency.digest.hash + " " +
            std::to_string(dependency.digest.size) + " " +
            std::to_string(dependency.stamp.modifiedNs) + " " +
            std::to_string(dependency.stamp.inode) + " " +
            std::to_string(dependency.stamp.changedNs) + " " +
            std::to_string(dependency.stamp.device) + " " + dependency.path +
            "\n";
  }
  return text;
}

// Parses a record strictly; anything unexpected is an absent record.
std::optional<NativeDiscoveryRecord>
readNativeDiscoveryRecord(const std::filesystem::path &path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error) {
    return std::nullopt;
  }
  std::string ignored;
  const std::optional<std::string> text = readTextFile(path, ignored);
  if (!text) {
    return std::nullopt;
  }
  std::string_view rest = *text;
  // The text before the next `separator`, which must be there.
  const auto take = [](std::string_view &from, char separator) {
    const auto end = from.find(separator);
    const bool found = end != std::string_view::npos;
    const auto taken = from.substr(0, found ? end : 0);
    from.remove_prefix(found ? end + 1 : 0);
    return taken;
  };
  const auto number = [&](std::string_view &from, auto &value,
                          char separator = ' ') {
    const auto digits = separator ? take(from, separator) : from;
    const auto [end, problem] =
        std::from_chars(digits.data(), digits.data() + digits.size(), value);
    return problem == std::errc{} && end == digits.data() + digits.size();
  };
  const auto digest = [&](std::string_view &from, std::string &value) {
    value = take(from, ' ');
    return value.size() == 64 &&
           std::all_of(value.begin(), value.end(),
                       [](unsigned char c) { return std::isxdigit(c) != 0; });
  };
  if (take(rest, '\n') != nativeDiscoverySchema) {
    return std::nullopt;
  }
  NativeDiscoveryRecord record;
  bool sawWritten = false;
  bool sawPreprocessed = false;
  while (!rest.empty()) {
    std::string_view line = take(rest, '\n');
    const std::string_view kind = take(line, ' ');
    if (kind == "written") {
      if (sawWritten || !number(line, record.writtenNs, '\0')) {
        return std::nullopt;
      }
      sawWritten = true;
    } else if (kind == "preprocessed") {
      if (sawPreprocessed || !digest(line, record.preprocessed.hash) ||
          !number(line, record.preprocessed.size, '\0')) {
        return std::nullopt;
      }
      sawPreprocessed = true;
    } else if (kind == "directory") {
      auto &directory = record.directories.emplace_back();
      directory.namesDigest = take(line, ' ');
      directory.path = line;
      if (directory.namesDigest.empty() || line.empty()) {
        return std::nullopt;
      }
    } else if (kind == "dependency") {
      auto &dependency = record.dependencies.emplace_back();
      if (!digest(line, dependency.digest.hash) ||
          !number(line, dependency.digest.size) ||
          !number(line, dependency.stamp.modifiedNs) ||
          !number(line, dependency.stamp.inode) ||
          !number(line, dependency.stamp.changedNs) ||
          !number(line, dependency.stamp.device) || line.empty()) {
        return std::nullopt;
      }
      dependency.path = line;
      dependency.stamp.size = dependency.digest.size;
    } else {
      return std::nullopt;
    }
  }
  if (!sawWritten || !sawPreprocessed) {
    return std::nullopt;
  }
  return record;
}

// Checks a memoized discovery against the file system: every watched
// directory must list the same names and every dependency must have the same
// content. A stamp equal to the recorded one, settled well before the record
// was written, vouches for the recorded digest; anything else is rehashed,
// and equal content repairs the stamp (`repaired`). Returns false when the
// record no longer describes the inputs. `seen` holds the stamps that records
// checked in the same pass share.
using SeenStamps =
    std::unordered_map<std::string, std::optional<NativeFileStamp>>;
bool nativeDiscoveryRecordHolds(
    NativeDiscoveryRecord &record, bool &repaired,
    detail::NativeDependencyFingerprints &fingerprints, SeenStamps &seen) {
  repaired = false;
  for (const WatchedDirectory &directory : record.directories) {
    if (fingerprints.directory(directory.path) != directory.namesDigest) {
      return false;
    }
  }
  for (DiscoveredDependency &dependency : record.dependencies) {
    const auto [found, unseen] = seen.try_emplace(dependency.path);
    auto &stamp = found->second;
    if (unseen) {
      BuildInputs::note(dependency.path);
      stamp = detail::nativeFileStamp(dependency.path);
    }
    if (!stamp) {
      return false;
    }
    if (*stamp == dependency.stamp && stamp->settledBefore(record.writtenNs)) {
      continue;
    }
    const auto header = fingerprints.header(dependency.path);
    if (!header || header->usesTimeMacro ||
        header->digest != dependency.digest) {
      return false;
    }
    stamp = dependency.stamp = header->stamp;
    repaired = true;
  }
  return true;
}

// Folds a discovery outcome into the cache identity. Fresh probes and valid
// memoized records go through this one function, so a memo hit contributes
// exactly the bytes the probe would have.
void addNativeDiscoveryIdentity(IdentityBuilder &identity,
                                std::string_view label,
                                const std::filesystem::path &source,
                                const NativeDiscoveryRecord &record) {
  identity.add(std::string(label) + ".source",
               normalizedAbsolute(source).generic_string());
  identity.add(std::string(label) + ".deps",
               static_cast<std::uint64_t>(record.dependencies.size()));
  for (const DiscoveredDependency &dependency : record.dependencies) {
    identity.add(std::string(label) + ".dep.path", dependency.path);
    identity.add(std::string(label) + ".dep.size",
                 static_cast<std::uint64_t>(dependency.digest.size));
    identity.add(std::string(label) + ".dep.sha256", dependency.digest.hash);
  }
  identity.add(std::string(label) + ".preprocessed.size",
               static_cast<std::uint64_t>(record.preprocessed.size));
  identity.add(std::string(label) + ".preprocessed.sha256",
               record.preprocessed.hash);
}

// Best effort: a memo that cannot be written only costs the next lookup a
// probe.
void writeNativeDiscoveryRecord(const std::filesystem::path &memo,
                                NativeDiscoveryRecord &record) {
  record.writtenNs = wallClockNs();
  std::error_code error;
  std::filesystem::create_directories(memo.parent_path(), error);
  if (error) {
    return;
  }
  std::string ignored;
  publishTextAtomically(memo, renderNativeDiscoveryRecord(record), ignored);
}

// Runs one native preprocessor probe and folds the compiler's own dependency
// report into the cache identity: every file the preprocessor opened joins
// with content identity, and the preprocessed translation unit itself is
// hashed so include resolution changes (for example a newly added shadowing
// header) always change the key.
bool finishNativeSourceDiscovery(
    detail::NativeDependencyFingerprints &fingerprints,
    IdentityBuilder &identity, std::string_view label,
    const ProcessResult &probe, const std::filesystem::path &source,
    const std::filesystem::path &preprocessed,
    const std::filesystem::path &depfile,
    const std::vector<std::filesystem::path> &includeDirectories,
    const std::optional<std::filesystem::path> &memo, std::string &errorMessage,
    std::string &policyBypassDetail) {
  if (!probe.succeeded()) {
    errorMessage = "native dependency discovery failed for '" +
                   source.string() + "' with exit code " +
                   std::to_string(probe.exitCode);
    return false;
  }
  const std::optional<std::string> report = readTextFile(depfile, errorMessage);
  if (!report) {
    return false;
  }
  const std::optional<std::vector<std::filesystem::path>> dependencies =
      parseNativeDependencyFile(*report, errorMessage);
  if (!dependencies) {
    errorMessage = "cannot interpret the native dependency report for '" +
                   source.string() + "': " + errorMessage;
    return false;
  }

  std::vector<std::string> discovered;
  discovered.reserve(dependencies->size() + 1);
  discovered.push_back(normalizedAbsolute(source).generic_string());
  for (const std::filesystem::path &dependency : *dependencies) {
    discovered.push_back(normalizedAbsolute(dependency).generic_string());
  }
  std::sort(discovered.begin(), discovered.end());
  discovered.erase(std::unique(discovered.begin(), discovered.end()),
                   discovered.end());

  NativeDiscoveryRecord record;
  std::vector<std::string> watched;
  for (const std::filesystem::path &directory : includeDirectories) {
    watched.push_back(normalizedAbsolute(directory).generic_string());
  }
  for (const std::string &dependency : discovered) {
    const auto header = fingerprints.header(dependency);
    if (!header) {
      errorMessage = "cannot verify native dependency '" + dependency + "'";
      return false;
    }
    if (header->usesTimeMacro) {
      policyBypassDetail = "time-and-date preprocessor macros in '" +
                           dependency + "' prevent deterministic native reuse";
      return false;
    }
    record.dependencies.push_back(DiscoveredDependency{
        .path = dependency, .digest = header->digest, .stamp = header->stamp});
    watched.push_back(
        std::filesystem::path(dependency).parent_path().generic_string());
  }

  const std::optional<FileDigest> preprocessedDigest =
      digestFile(preprocessed, errorMessage);
  if (!preprocessedDigest) {
    return false;
  }
  record.preprocessed = *preprocessedDigest;
  addNativeDiscoveryIdentity(identity, label, source, record);

  if (memo) {
    std::sort(watched.begin(), watched.end());
    watched.erase(std::unique(watched.begin(), watched.end()), watched.end());
    for (const std::string &directory : watched) {
      auto names = fingerprints.directory(directory);
      if (!names) {
        errorMessage =
            "cannot verify native include directory '" + directory + "'";
        return false;
      }
      record.directories.push_back(
          {.path = directory, .namesDigest = std::move(*names)});
    }
    writeNativeDiscoveryRecord(*memo, record);
  }
  return true;
}

// The scalar native-toolchain environment that affects compiler policy
// without injecting a mutable search root.
void addNativeEnvironmentIdentity(IdentityBuilder &identity) {
  constexpr std::array<std::string_view, 19> nativeEnvironment{
      "PATH",
      "CPATH",
      "C_INCLUDE_PATH",
      "CPLUS_INCLUDE_PATH",
      "OBJC_INCLUDE_PATH",
      "LIBRARY_PATH",
      "COMPILER_PATH",
      "GCC_EXEC_PREFIX",
      "SDKROOT",
      "DEVELOPER_DIR",
      "MACOSX_DEPLOYMENT_TARGET",
      "IPHONEOS_DEPLOYMENT_TARGET",
      "SOURCE_DATE_EPOCH",
      "LD_LIBRARY_PATH",
      "DYLD_LIBRARY_PATH",
      "DYLD_FRAMEWORK_PATH",
      "DYLD_FALLBACK_FRAMEWORK_PATH",
      "INCLUDE",
      "LIB",
  };
  for (const std::string_view name : nativeEnvironment) {
    const std::string ownedName(name);
    const char *value = std::getenv(ownedName.c_str());
    identity.add("native.environment.name", name);
    identity.add("native.environment.present",
                 static_cast<std::uint64_t>(value != nullptr));
    if (value != nullptr) {
      identity.add("native.environment.value", value);
    }
  }
}

std::vector<std::string>
nativeSourceArguments(const std::vector<std::string> &arguments,
                      const NativeInputs &inputs, bool debugInfo,
                      const BuildFacts &build) {
  auto result = arguments;
  result.push_back("-DGTI_BUILD_PROFILE=\"" + build.profile + "\"");
  result.push_back("-DGTI_BUILD_OPTIMIZATION=" +
                   std::to_string(build.optimization));
  // A package's raw compiler arguments must not enable inactive build facts.
  const auto flag = [&](const char *name, bool active) {
    result.push_back(active ? std::string("-D") + name + "=1"
                            : std::string("-U") + name);
  };
  flag("GTI_BUILD_DEBUG", build.profile == "dev");
  flag("GTI_BUILD_RELEASE", build.profile == "release");
  flag("GTI_BUILD_DEBUG_INFO", build.debugInfo);
  flag("GTI_BUILD_TEST", build.test);
  if (debugInfo)
    result.emplace_back("-g");
  if (inputs.instrumentation)
    append(result, inputs.instrumentation->compileArguments);
  return result;
}

// The discovery and compile loops visit sources in the same link-input order.
// Keep the memo identity as well as its contents: the same file may be built
// twice with different preprocessor flags.
struct NativeObjectInput {
  std::filesystem::path source;
  std::filesystem::path memo;
  std::string label;
  std::string digest;
};

// Every native input of the build: what the native compilers and the linker
// read, and the arguments they are given. Reads no GTI source.
std::optional<std::string>
nativeInputsIdentity(detail::NativeDependencyFingerprints &fingerprints,
                     const ExecutableBuildRequest &request,
                     const BuildCachePolicy &policy,
                     const NativeLinkIdentityPlan &linkPlan,
                     std::string &errorMessage, std::string &policyBypassDetail,
                     std::vector<NativeObjectInput> *nativeKeys) {
  const PhaseTimeScope identityTime("gti-build-native-inputs-identity");
  IdentityBuilder identity;
  // Native discovery memos are keyed on the facts that decide what a
  // preprocessor run can see: the environment, the compilers and the exact
  // probe argument vector.
  IdentityBuilder probeContext;
  probeContext.add("discovery.schema", nativeDiscoverySchema);
  addNativeEnvironmentIdentity(probeContext);
  if (!addCompilerIdentity(identity, "native-cxx", request.nativeCompiler(),
                           errorMessage, &probeContext)) {
    return std::nullopt;
  }
  const bool anyNativeCSources =
      !request.nativeInputs().cSources.empty() ||
      std::any_of(request.nativeInputs().dependencyGroups.begin(),
                  request.nativeInputs().dependencyGroups.end(),
                  [](const NativeDependencyGroup &group) {
                    return !group.cSources.empty();
                  });
  if (anyNativeCSources) {
    if (!request.cCompiler() || request.cCompiler()->empty()) {
      errorMessage = "native C inputs have no selected C compiler";
      return std::nullopt;
    }
    if (!addCompilerIdentity(identity, "native-cc", *request.cCompiler(),
                             errorMessage, &probeContext)) {
      return std::nullopt;
    }
  }
  const std::string probeContextDigest = probeContext.finish();

  const NativeInputs &native = request.nativeInputs();
  // A plain LLVM build links a generated object and the runtime archive; it
  // never searches the bundled LLVM SDK headers installed at include/gti-llvm.
  // Keep every other include-root entry in the identity, and retain the full
  // tree for any user native input, including header-only dependency groups.
  // Project resolution always sets a C dialect, even with no C sources.
  // A dialect alone cannot introduce an include lookup.
  const bool plainLlvmBuild =
      request.compilation().backend() == BackendKind::Llvm &&
      native.includeDirectories.empty() && native.compilerArguments.empty() &&
      native.cSources.empty() && native.cCompilerArguments.empty() &&
      native.cppSources.empty() && native.libraryDirectories.empty() &&
      native.libraryFiles.empty() && native.libraries.empty() &&
      native.frameworks.empty() && native.orderedLinkOperands.empty() &&
      native.linkerArguments.empty() && native.trailingArguments.empty() &&
      native.finalLibraryFiles.empty() && native.dependencyGroups.empty() &&
      !native.instrumentation;
  if (!addDirectoryIdentity(identity, "toolchain.runtime-include",
                            request.toolchain().runtimeInclude, false,
                            errorMessage, plainLlvmBuild ? "gti-llvm" : "") ||
      !addFileIdentity(identity, "toolchain.runtime-library",
                       request.toolchain().runtimeLibrary, false,
                       errorMessage)) {
    return std::nullopt;
  }

  if (!addPathDirectorySequence(identity, "native.include-directory",
                                native.includeDirectories, true,
                                errorMessage) ||
      !addPathFileSequence(identity, "native.c-source", native.cSources, true,
                           errorMessage) ||
      !addPathFileSequence(identity, "native.cpp-source", native.cppSources,
                           true, errorMessage) ||
      !addPathDirectorySequence(identity, "native.library-directory",
                                native.libraryDirectories, true,
                                errorMessage) ||
      !addPathFileSequence(identity, "native.library-file", native.libraryFiles,
                           true, errorMessage)) {
    return std::nullopt;
  }

  // Cross-compilation policy. The sysroot contributes path identity, not
  // content: it is a platform SDK tree, and the same non-hermetic toolchain
  // boundary that covers implicit system headers covers it.
  identity.add("native.target-policy.triple", native.targetPolicy.triple);
  identity.add("native.target-policy.sysroot",
               native.targetPolicy.sysroot.string());
  addScalarSequence(identity, "native.compiler-argument",
                    native.compilerArguments);
  addScalarSequence(identity, "native.c-compiler-argument",
                    native.cCompilerArguments);
  addScalarSequence(identity, "native.library", native.libraries);
  addScalarSequence(identity, "native.framework", native.frameworks);
  addScalarSequence(identity, "native.linker-argument", native.linkerArguments);
  addScalarSequence(identity, "native.trailing-argument",
                    native.trailingArguments);
  identity.add("native.c-standard.present",
               static_cast<std::uint64_t>(native.cStandard.has_value()));
  if (native.cStandard) {
    identity.add("native.c-standard",
                 static_cast<std::uint64_t>(*native.cStandard));
  }
  identity.add("native.ordered-link-operands",
               static_cast<std::uint64_t>(native.orderedLinkOperands.size()));
  for (const NativeLinkOperand &operand : native.orderedLinkOperands) {
    identity.add("native.link-operand.kind",
                 static_cast<std::uint64_t>(operand.kind));
    identity.add("native.link-operand.value", operand.value);
    if (operand.kind == NativeLinkOperandKind::File &&
        !addFileIdentity(identity, "native.link-operand.file",
                         std::filesystem::path(operand.value), true,
                         errorMessage)) {
      return std::nullopt;
    }
  }

  // The file each `-l<name>` operand resolved to. Declared search directories
  // already join as full tree identities, so for those this records which of
  // their hashed files the linker selects.
  identity.add("native.resolved-library.count",
               static_cast<std::uint64_t>(linkPlan.libraries.size()));
  for (const ResolvedNativeLibrary &library : linkPlan.libraries) {
    identity.add("native.resolved-library.name", library.name);
    if (!addFileIdentity(identity, "native.resolved-library.file", library.file,
                         true, errorMessage)) {
      return std::nullopt;
    }
  }

  // Apple framework names join only after a real linker-map probe established
  // the exact text stub or binary selected by this compiler/target/SDK policy.
  identity.add("native.resolved-framework.count",
               static_cast<std::uint64_t>(linkPlan.frameworks.size()));
  for (const ResolvedNativeFramework &framework : linkPlan.frameworks) {
    identity.add("native.resolved-framework.name", framework.name);
    if (!addFileIdentity(identity, "native.resolved-framework.file",
                         framework.file, true, errorMessage)) {
      return std::nullopt;
    }
  }

  identity.add("native.dependency-group.count",
               static_cast<std::uint64_t>(native.dependencyGroups.size()));
  for (const NativeDependencyGroup &group : native.dependencyGroups) {
    identity.add("native.dependency-group.package", group.packageIdentity);
    if (!addPathDirectorySequence(
            identity, "native.dependency-group.include-directory",
            group.includeDirectories, true, errorMessage) ||
        !addPathFileSequence(identity, "native.dependency-group.c-source",
                             group.cSources, true, errorMessage) ||
        !addPathFileSequence(identity, "native.dependency-group.cpp-source",
                             group.cppSources, true, errorMessage) ||
        !addPathDirectorySequence(
            identity, "native.dependency-group.library-directory",
            group.libraryDirectories, true, errorMessage)) {
      return std::nullopt;
    }
    addScalarSequence(identity, "native.dependency-group.c-macro",
                      group.cMacroDefinitions);
    addScalarSequence(identity, "native.dependency-group.cpp-macro",
                      group.cppMacroDefinitions);
    identity.add("native.dependency-group.c-standard",
                 static_cast<std::uint64_t>(group.cStandard));
    identity.add("native.dependency-group.link-operands",
                 static_cast<std::uint64_t>(group.linkOperands.size()));
    for (const NativeLinkOperand &operand : group.linkOperands) {
      identity.add("native.dependency-group.link-operand.kind",
                   static_cast<std::uint64_t>(operand.kind));
      identity.add("native.dependency-group.link-operand.value", operand.value);
      if (operand.kind == NativeLinkOperandKind::File &&
          !addFileIdentity(
              identity, "native.dependency-group.link-operand.file",
              std::filesystem::path(operand.value), true, errorMessage)) {
        return std::nullopt;
      }
    }
  }

  const bool anyNativeSources =
      !native.cSources.empty() || !native.cppSources.empty() ||
      std::any_of(native.dependencyGroups.begin(),
                  native.dependencyGroups.end(),
                  [](const NativeDependencyGroup &group) {
                    return !group.cSources.empty() || !group.cppSources.empty();
                  });
  if (anyNativeSources) {
    // Create managed cache directories before recording directory entries.
    // Otherwise the first memo can invalidate itself by creating build/.
    if (request.managedOutput() && !policy.root.empty()) {
      if (auto error = managedPathDiagnostic(
              *request.managedOutput(),
              policy.root / nativeDiscoveryDirectory / "probe", true)) {
        errorMessage = *error;
        return std::nullopt;
      }
    }
    std::map<std::vector<std::filesystem::path>, std::string> includeKeys;
    SeenStamps seen;
    std::error_code temporaryError;
    const std::filesystem::path temporaryRoot =
        std::filesystem::temp_directory_path(temporaryError);
    if (temporaryError) {
      errorMessage = "cannot resolve a temporary directory for native "
                     "dependency discovery: " +
                     temporaryError.message();
      return std::nullopt;
    }
    struct NativeProbe {
      std::filesystem::path source, preprocessed, depfile;
      std::string label;
      std::vector<std::filesystem::path> includes;
      std::optional<std::filesystem::path> memo;
      std::optional<std::string> digest;
      // Destroy the child first if a different probe fails.
      std::optional<TemporaryArtifact> preprocessedCleanup, depfileCleanup;
      std::optional<StartedProcess> process;
    };
    std::deque<NativeProbe> probes;
    const auto finishProbe = [&]() {
      auto &probe = probes.front();
      if (probe.process) {
        IdentityBuilder discovered;
        if (!finishNativeSourceDiscovery(
                fingerprints, discovered, probe.label, probe.process->wait(),
                probe.source, probe.preprocessed, probe.depfile, probe.includes,
                probe.memo, errorMessage, policyBypassDetail))
          return false;
        probe.digest = discovered.finish();
      }
      identity.add(probe.label, *probe.digest);
      if (nativeKeys && probe.memo)
        nativeKeys->push_back(
            {probe.source, *probe.memo, probe.label, *probe.digest});
      probes.pop_front();
      return true;
    };
    const auto finishProbes = [&]() {
      while (!probes.empty())
        if (!finishProbe())
          return false;
      return true;
    };
    const NativeToolchain nativeToolchain;
    // Every probe must repeat the exact include search and argument vector
    // the object compile will use, or discovery would report a different
    // input set than the build consumes.
    const auto discover =
        [&](const std::filesystem::path &source, std::string_view label,
            bool cSource,
            const std::vector<std::filesystem::path> &includeDirectories,
            const std::vector<std::string> &arguments, CStandard cStandard) {
          auto &probe = probes.emplace_back();
          probe.label = label;
          probe.source = source;
          probe.includes = includeDirectories;
          auto &preprocessed = probe.preprocessed;
          auto &depfile = probe.depfile;
          preprocessed = stagedArtifactPath(
              temporaryRoot / (source.stem().string() + ".gti-discovery.i"));
          depfile = stagedArtifactPath(
              temporaryRoot / (source.stem().string() + ".gti-discovery.d"));
          probe.preprocessedCleanup.emplace(preprocessed, true);
          probe.depfileCleanup.emplace(depfile, true);
          const auto effectiveArguments = nativeSourceArguments(
              arguments, native, request.compilation().debugInfo(),
              request.compilation().target().build);
          const std::vector<std::string> probeCommand =
              cSource ? nativeToolchain.preprocessCommand(
                            NativeCCompileRequest(
                                *request.cCompiler(), source, preprocessed,
                                cStandard, request.compilation().optimization(),
                                includeDirectories, effectiveArguments,
                                native.targetPolicy),
                            depfile)
                      : nativeToolchain.preprocessCommand(
                            NativeCppCompileRequest(
                                request.nativeCompiler(), source, preprocessed,
                                request.compilation().cppStandard(),
                                request.compilation().optimization(),
                                includeDirectories, effectiveArguments,
                                native.targetPolicy),
                            depfile);
          auto &memo = probe.memo;
          if (!policy.root.empty()) {
            IdentityBuilder key;
            key.add("discovery.context", probeContextDigest);
            // A new header in a previously empty nested include directory
            // can shadow an existing dependency without changing its bytes.
            if (nativeKeys) {
              auto [entry, missing] =
                  includeKeys.try_emplace(includeDirectories);
              if (missing) {
                IdentityBuilder trees;
                if (!addPathDirectorySequence(trees, "native.includes",
                                              includeDirectories, true,
                                              errorMessage))
                  return false;
                entry->second = trees.finish();
              }
              key.add("discovery.include-trees", entry->second);
            }
            key.add("discovery.label", label);
            key.add("discovery.source",
                    normalizedAbsolute(source).generic_string());
            key.add("discovery.argv",
                    static_cast<std::uint64_t>(probeCommand.size()));
            for (const std::string &argument : probeCommand) {
              // The staged output paths carry a per-run identity.
              key.add("discovery.arg", argument == preprocessed.string() ||
                                               argument == depfile.string()
                                           ? std::string_view("<staged>")
                                           : std::string_view(argument));
            }
            memo = policy.root / nativeDiscoveryDirectory / key.finish();
          }
          if (memo) {
            if (auto record = readNativeDiscoveryRecord(*memo)) {
              bool repaired = false;
              if (nativeDiscoveryRecordHolds(*record, repaired, fingerprints,
                                             seen)) {
                IdentityBuilder discovered;
                addNativeDiscoveryIdentity(discovered, label, source, *record);
                probe.digest = discovered.finish();
                if (repaired)
                  writeNativeDiscoveryRecord(*memo, *record);
              }
            }
          }
          if (!probe.digest)
            probe.process.emplace(startProcess(
                probeCommand, {.description = "native dependency discovery"}));
          return probes.size() < request.nativeJobs() || finishProbe();
        };

    std::vector<std::filesystem::path> cIncludeDirectories{
        request.toolchain().runtimeInclude};
    append(cIncludeDirectories, native.includeDirectories);
    const std::vector<std::filesystem::path> cppIncludeDirectories =
        nativeCppIncludeDirectories(request.toolchain(), native);
    for (const std::filesystem::path &source : native.cSources) {
      if (!discover(source, "native.c-source.discovery", true,
                    cIncludeDirectories, native.cCompilerArguments,
                    native.cStandard.value_or(CStandard::C17))) {
        return std::nullopt;
      }
    }
    for (const std::filesystem::path &source : native.cppSources) {
      if (!discover(source, "native.cpp-source.discovery", false,
                    cppIncludeDirectories, native.compilerArguments,
                    CStandard::C17)) {
        return std::nullopt;
      }
    }

    // Dependency-group sources compile with only their own include
    // directories and validated macro definitions, so their probes use the
    // same scoping the object compiles do.
    for (const NativeDependencyGroup &group : native.dependencyGroups) {
      // The package marker and its source digests are ordered cache inputs.
      if (!finishProbes())
        return std::nullopt;
      identity.add("native.dependency-group.discovery.package",
                   group.packageIdentity);
      std::vector<std::filesystem::path> groupCIncludes{
          request.toolchain().runtimeInclude};
      append(groupCIncludes, group.includeDirectories);
      for (const std::filesystem::path &source : group.cSources) {
        if (!discover(source, "native.dependency-group.c-source.discovery",
                      true, groupCIncludes, group.cMacroDefinitions,
                      group.cStandard)) {
          return std::nullopt;
        }
      }
      std::vector<std::filesystem::path> groupCppIncludes{
          request.toolchain().runtimeInclude};
      append(groupCppIncludes, group.includeDirectories);
      for (const std::filesystem::path &source : group.cppSources) {
        if (!discover(source, "native.dependency-group.cpp-source.discovery",
                      false, groupCppIncludes, group.cppMacroDefinitions,
                      CStandard::C17)) {
          return std::nullopt;
        }
      }
    }
    if (!finishProbes())
      return std::nullopt;
  }
  return identity.finish();
}

// An object can be keyed before compilation for lookup, then finalized from
// the same source and policy snapshot once all macro reads are known.
std::string compilationObjectKey(IdentityBuilder identity,
                                 std::string_view macroInputs) {
  if (!macroInputs.empty())
    identity.add("macro.inputs", macroInputs);
  return identity.finish();
}

std::optional<std::string>
buildCacheKey(detail::NativeDependencyFingerprints &fingerprints,
              const ExecutableBuildRequest &request,
              const CompilationInputs &inputs, const BuildCachePolicy &policy,
              const NativeLinkIdentityPlan &linkPlan, std::string &errorMessage,
              std::string &policyBypassDetail, IdentityBuilder *objectIdentity,
              std::string *unitProducer,
              std::vector<NativeObjectInput> *nativeKeys = nullptr,
              detail::EditableInputs *editable = nullptr,
              std::string_view macroInputs = {},
              std::optional<std::string> native = std::nullopt) {
  IdentityBuilder identity;
  identity.add("cache.schema", buildCacheSchema(request));
  const auto records = regionRecordMode();
  if (records != RegionRecordMode::Disabled)
    identity.add(records == RegionRecordMode::Store ? "region-check.rows"
                                                    : "region-check.comparison",
                 regionRulesVersion);
  if (!inputs.standardLibraryBundleDigest.empty())
    identity.add("stdlib.bundle", inputs.standardLibraryBundleDigest);
  if (!inputs.projectLibraryBundleDigest.empty())
    identity.add("project.bundles", inputs.projectLibraryBundleDigest);
  if (!inputs.generationIdentity.empty())
    identity.add("declaration-generation", inputs.generationIdentity);
  identity.add("compiler.identity", policy.compilerIdentity);
  identity.add("project-model.identity", policy.projectModelIdentity);
  if (embeddingBuild(request)) {
    identity.add("embedding.abi", static_cast<std::uint64_t>(1));
    identity.add("embedding.linkage", "shared");
    std::vector<std::pair<std::string, std::string>> exports;
    for (const auto &item : request.compilation().program().exports)
      exports.emplace_back(item.symbol, item.function);
    std::sort(exports.begin(), exports.end());
    for (const auto &[symbol, function] : exports) {
      identity.add("embedding.export.symbol", symbol);
      identity.add("embedding.export.function", function);
    }
  }
  if (request.nativeInputs().instrumentation) {
    identity.add("native.instrumentation.identity",
                 request.nativeInputs().instrumentation->identity);
  }
  if (nativeObjectCache(request)) {
    const LlvmBackendOptions options =
        llvmBackendOptions(request.compilation());
    const auto backend = queryLlvmBackendIdentity(
        request.compilation().target(), options, errorMessage);
    if (!backend || backend->schema.empty() || backend->llvmVersion.empty() ||
        backend->triple.empty() || backend->dataLayout.empty() ||
        backend->cpu.empty() || backend->privateAbi == 0 ||
        backend->instrumentation.empty() ||
        backend->debugInfo != options.debugInfo ||
        backend->instrumentation !=
            llvmInstrumentationModeName(options.instrumentation)) {
      if (errorMessage.empty())
        errorMessage = "incomplete LLVM backend identity";
      return std::nullopt;
    }
    // CMake requires a static LLVM closure. The containing executable's bytes
    // identify the actual GTI + LLVM implementation, including dirty builds.
    const auto image =
        digestCompilerImage(backend->compilerExecutable, errorMessage);
    if (!image)
      return std::nullopt;
    identity.add("llvm.compiler-image.begin", "file");
    identity.add("llvm.compiler-image.size",
                 static_cast<std::uint64_t>(image->size));
    identity.add("llvm.compiler-image.sha256", image->hash);
    identity.add("llvm.schema", backend->schema);
    identity.add("llvm.version", backend->llvmVersion);
    identity.add("llvm.private-abi", backend->privateAbi);
    identity.add("llvm.triple", backend->triple);
    identity.add("llvm.data-layout", backend->dataLayout);
    identity.add("llvm.cpu", backend->cpu);
    identity.add("llvm.tune-cpu", backend->tuneCpu);
    identity.add("llvm.features", backend->features);
    identity.add("llvm.relocation", backend->relocation);
    identity.add("llvm.code-model", backend->codeModel);
    identity.add("llvm.codegen-optimization", backend->codegenOptimization);
    identity.add("llvm.codegen-units",
                 static_cast<std::uint64_t>(backend->codegenUnits));
    identity.add("llvm.codegen-partitioner", backend->partitioner);
    identity.add("llvm.debug-info",
                 static_cast<std::uint64_t>(backend->debugInfo));
    identity.add("llvm.instrumentation", backend->instrumentation);
  }
  addNativeEnvironmentIdentity(identity);
  identity.add("backend.kind",
               static_cast<std::uint64_t>(request.compilation().backend()));
  identity.add("backend.standard",
               static_cast<std::uint64_t>(request.compilation().cppStandard()));
  identity.add(
      "frontend.requires-entry-point",
      static_cast<std::uint64_t>(request.compilation().requiresEntryPoint()));
  identity.add(
      "frontend.test-suite",
      static_cast<std::uint64_t>(request.compilation().program().testSuite));
  identity.add("optimization", static_cast<std::uint64_t>(
                                   request.compilation().optimization()));
  // Source-level debug artifacts embed the loaded units' paths (the
  // backend's line directives, native DWARF, the symbol bundle), so a debug
  // build is keyed on them where a plain build is keyed on logical names and
  // may move with its checkout. Darwin's symbol bundle is produced by
  // dsymutil, which joins the identity like the compilers do.
  const bool debugInfo = request.compilation().debugInfo();
  identity.add("debug-info", static_cast<std::uint64_t>(debugInfo));
  if (debugInfo) {
    std::vector<std::string> sourcePaths;
    for (const SourceUnit &unit : inputs.sourceGraph.sourceUnits()) {
      sourcePaths.push_back(unit.path.string());
    }
    std::sort(sourcePaths.begin(), sourcePaths.end());
    identity.add("debug.source-paths",
                 static_cast<std::uint64_t>(sourcePaths.size()));
    for (const std::string &path : sourcePaths) {
      identity.add("debug.source-path", path);
    }
    if (request.compilation().target().os == "macos") {
      if (!addCompilerIdentity(identity, "debug.dsymutil", "dsymutil",
                               errorMessage))
        return std::nullopt;
      if (request.compilation().llvmCodegenUnits().units > 1) {
        // Apple's strip does not provide --version. Fingerprint both the
        // system launcher and the tool selected by the active developer root.
        const ProcessResult selected =
            invokeProcess({"/usr/bin/xcrun", "--find", "strip"},
                          {.captureSuccessfulOutput = true});
        std::string path = selected.output;
        path.erase(path.find_last_not_of("\r\n") + 1);
        if (!selected.succeeded() ||
            !std::filesystem::path(path).is_absolute()) {
          errorMessage = "cannot resolve Darwin strip for split debug output";
          return std::nullopt;
        }
        if (!addFileIdentity(identity, "debug.strip-launcher", "/usr/bin/strip",
                             true, errorMessage) ||
            !addFileIdentity(identity, "debug.strip", path, true, errorMessage))
          return std::nullopt;
      }
    }
  }
  identity.add(
      "raw-pointer-audit",
      rawPointerAuditModeName(request.compilation().rawPointerAudit()));
  identity.add("raw-pointer-audit-library-findings",
               static_cast<std::uint64_t>(
                   request.compilation().rawPointerAuditLibraryFindings()));
  identity.add("compile-limits",
               compileLimitsIdentity(request.compilation().compileLimits()));
  identity.add("macro-engine", proceduralEngine());
  for (const std::string &group :
       request.compilation().warnings().disabledGroups()) {
    identity.add("warning.disabled-group", group);
  }
  const PackageWarningPolicy &packageWarnings =
      request.compilation().packageWarnings();
  identity.add(
      "warning.dependency-warnings",
      static_cast<std::uint64_t>(packageWarnings.dependencyWarnings()));
  identity.add("warning.selected-package", packageWarnings.selectedPackage());
  for (const std::string &package : packageWarnings.dependencyPackages()) {
    identity.add("warning.dependency-package", package);
  }
  for (const std::string &flag : request.compilation().configurationFlags()) {
    identity.add("configuration.flag", flag);
  }
  for (const auto &flag : request.compilation().declaredConfigurationFlags()) {
    identity.add("configuration.declared-flag", flag);
  }
  const auto &role = request.compilation().program().environment;
  if (!role.selected.empty())
    identity.add("environment.selected", role.selected);
  for (const auto &name : role.vocabulary)
    identity.add("environment.name", name);

  const TargetInfo &target = request.compilation().target();
  identity.add("target.os", target.os);
  identity.add("target.vendor", target.vendor);
  identity.add("target.arch", target.arch);
  identity.add("target.execution-profile",
               static_cast<std::uint64_t>(target.executionProfile));
  identity.add("target.runtime.threads",
               static_cast<std::uint64_t>(target.runtimeCapabilities.threads));
  identity.add("target.layout.supported",
               static_cast<std::uint64_t>(target.dataLayout.supported()));
  identity.add("target.layout.endianness",
               static_cast<std::uint64_t>(target.dataLayout.endianness()));
  identity.add("target.layout.pointer-width",
               target.dataLayout.pointerWidthBits());
  for (std::size_t index = 0; index < targetScalarKindCount; ++index) {
    const auto kind = static_cast<TargetScalarKind>(index);
    const std::optional<TargetTypeLayout> layout =
        target.dataLayout.scalarLayout(kind);
    identity.add("target.layout.scalar.kind",
                 static_cast<std::uint64_t>(index));
    identity.add("target.layout.scalar.present",
                 static_cast<std::uint64_t>(layout.has_value()));
    if (layout) {
      identity.add("target.layout.scalar.size", layout->sizeBytes);
      identity.add("target.layout.scalar.abi-align", layout->abiAlignmentBytes);
      identity.add("target.layout.scalar.preferred-align",
                   layout->preferredAlignmentBytes);
    }
  }

  // The independent machine-code producer shares the ordinary compiler,
  // target and policy identity. Its per-unit input is finalized LLVM bitcode.
  if (unitProducer && request.compilation().llvmCodegenUnits().units > 1)
    *unitProducer = identity.finish();

  if (!editable &&
      !addSourceIdentity(identity, inputs, policy.sourceRoot, errorMessage)) {
    return std::nullopt;
  }

  if (objectIdentity) {
    // Keep the compiler queries available when an unresolved library forces
    // a relink. Native inputs are rebuilt and never authorized by this key.
    identity.add("artifact.kind", "llvm-compilation-object-v2");
  } else {
    if (!native) {
      native =
          nativeInputsIdentity(fingerprints, request, policy, linkPlan,
                               errorMessage, policyBypassDetail, nativeKeys);
      if (!native)
        return std::nullopt;
    }
    identity.add("native.inputs", *native);
  }
  // The standalone object and the executable both observe macro reads.
  if (!objectIdentity && !editable && !macroInputs.empty())
    identity.add("macro.inputs", macroInputs);
  if (editable) {
    auto materials = detail::projectBuildSourceMaterials(
        inputs, policy.sourceRoot, errorMessage);
    if (!materials)
      return std::nullopt;
    editable->materials = std::move(*materials);
    const auto &graph = inputs.sourceGraph;
    if (const auto &owners = graph.sourceOwners())
      identity.add("source.owner-registry", owners->resolutionIdentity());
    // Preserve relocation-stable identities for complete executables. The
    // proof for editing one of their source tokens additionally binds the
    // loader's actual paths, owner mapping and traversal order.
    auto locator = identity;
    const auto root = normalizedAbsolute(policy.sourceRoot);
    locator.add("source.root", root.string());
    locator.add("source.entry", graph.entryUnit());
    editable->pathsById.resize(editable->materials.logicalNamesById.size());
    editable->localById.resize(editable->pathsById.size());
    const auto *entry = graph.findUnit(graph.entryUnit());
    for (const auto &unit : graph.sourceUnits()) {
      auto &path = editable->pathsById.at(unit.id);
      path = unit.path.string();
      locator.add("source.unit-id", unit.id);
      locator.add("source.path", path);
      locator.add("source.module-id", unit.moduleId);
      locator.add("source.package", unit.packageIdentity.value_or(""));
      editable->localById[unit.id] =
          entry && unit.packageIdentity == entry->packageIdentity &&
          (!inputs.packageCode ||
           !inputs.packageCode->sourceScopes.contains(unit.id)) &&
          unit.role == SourceUnitRole::Application &&
          pathIsWithin(root, normalizedAbsolute(unit.path));
    }
    for (const auto id : graph.compilationOrder())
      locator.add("source.order", id);
    for (const auto &module : graph.sourceModules()) {
      locator.add("module.id", module.id);
      locator.add("module.owner", module.ownerIdentity);
      locator.add("module.name", module.name);
      locator.add("module.interface", module.interfaceUnit);
    }
    for (const auto &impl : graph.moduleImplementations()) {
      locator.add("module.interface", impl.interfaceUnit);
      locator.add("module.implementation", impl.implementationUnit);
    }
    for (const auto &edge : graph.imports()) {
      locator.add("import.requester", edge.requester);
      locator.add("import.spelling", edge.spelling);
      locator.add("import.target", edge.target.value_or(0));
      locator.add("import.resolution",
                  static_cast<std::uint64_t>(edge.resolution));
    }
    // A complete application record stores and independently revalidates
    // the files it discovered. Locate it even on the first subsequent edit.
    // Verified unit proofs still depend on the current file observations.
    editable->recordKey = locator.finish();
    if (!macroInputs.empty()) {
      locator.add("macro.inputs", macroInputs);
      if (!objectIdentity)
        identity.add("macro.inputs", macroInputs);
    }
    editable->key = locator.finish();
    detail::appendBuildSourceMaterialsIdentity(identity, editable->materials);
  }
  if (objectIdentity) {
    // Finalize with the same source snapshot when compilation discovers files.
    *objectIdentity = identity;
    return compilationObjectKey(identity, macroInputs);
  }
  return identity.finish();
}

struct CacheMetadata {
  std::string key;
  bool object = false;
  bool embedding = false;
  bool editObject = false;
  std::optional<FileDigest> header;
  std::vector<std::string> publicSymbols;
  FileDigest generated;
  std::vector<FileDigest> additionalObjects;
  FileDigest executable;
  std::uint32_t executablePermissions = 0;
  std::vector<std::string> testCases;
  // The debug symbol bundle published beside a source-level debug
  // executable (Darwin's `.dSYM`), as a tree digest over its files, or
  // absent when the build published none.
  std::optional<FileDigest> symbols;
};

constexpr std::string_view cacheSymbolsDirectory = "symbols.dSYM";

bool testFunctionName(std::string_view s) {
  if (s.empty())
    return false;
  const auto start = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  while (!s.empty()) {
    if (!start(s.front()))
      return false;
    s.remove_prefix(1);
    while (!s.empty() &&
           (start(s.front()) || (s.front() >= '0' && s.front() <= '9')))
      s.remove_prefix(1);
    if (s.empty())
      return true;
    if (!s.starts_with("::"))
      return false;
    s.remove_prefix(2);
  }
  return false;
}

bool validCatalogName(std::string_view name) {
  const auto slash = name.find('/');
  return name.size() <= 4096 && testFunctionName(name.substr(0, slash)) &&
         (slash == std::string_view::npos ||
          validTestCaseLabel(name.substr(slash + 1)));
}

std::string testCatalogText(const std::vector<std::string> &names) {
  std::string text;
  for (const std::string &name : names)
    text += name + '\n';
  return text;
}

// A content digest of a directory tree: every regular file by its relative
// path, content hash and size, in sorted path order. Symlinks and other
// entries make the tree unidentifiable.
std::optional<FileDigest> digestTree(const std::filesystem::path &root,
                                     std::string &errorMessage) {
  std::error_code error;
  std::vector<std::filesystem::path> files;
  for (std::filesystem::recursive_directory_iterator
           iterator(root, std::filesystem::directory_options::none, error),
       end;
       iterator != end; iterator.increment(error)) {
    if (error) {
      break;
    }
    const auto status = iterator->symlink_status(error);
    if (error) {
      break;
    }
    if (std::filesystem::is_directory(status)) {
      continue;
    }
    if (!std::filesystem::is_regular_file(status)) {
      errorMessage = "debug symbol bundle contains a non-regular entry '" +
                     iterator->path().string() + "'";
      return std::nullopt;
    }
    files.push_back(iterator->path());
  }
  if (error) {
    errorMessage =
        "cannot enumerate '" + root.string() + "': " + error.message();
    return std::nullopt;
  }
  std::sort(files.begin(), files.end());
  IdentityBuilder identity;
  std::uintmax_t total = 0;
  for (const std::filesystem::path &file : files) {
    const std::optional<FileDigest> digest = digestFile(file, errorMessage);
    if (!digest) {
      return std::nullopt;
    }
    identity.add("tree.path", file.lexically_relative(root).generic_string());
    identity.add("tree.sha256", digest->hash);
    identity.add("tree.size", static_cast<std::uint64_t>(digest->size));
    total += digest->size;
  }
  return FileDigest{.hash = identity.finish(), .size = total};
}

// Copies a directory tree of regular files, failing on anything else.
bool copyTree(const std::filesystem::path &source,
              const std::filesystem::path &destination,
              std::string &errorMessage) {
  std::error_code error;
  std::filesystem::remove_all(destination, error);
  if (error) {
    errorMessage =
        "cannot clear '" + destination.string() + "': " + error.message();
    return false;
  }
  std::filesystem::copy(source, destination,
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::copy_symlinks,
                        error);
  if (error) {
    errorMessage = "cannot copy '" + source.string() + "' to '" +
                   destination.string() + "': " + error.message();
    return false;
  }
  return true;
}

bool validDigest(std::string_view digest) {
  return digest.size() == 64 &&
         std::all_of(digest.begin(), digest.end(), [](const char character) {
           return (character >= '0' && character <= '9') ||
                  (character >= 'a' && character <= 'f');
         });
}

std::optional<CacheMetadata>
readCacheMetadata(const std::filesystem::path &path, bool object,
                  bool embedding, std::string &errorMessage) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    errorMessage = "metadata is missing or unreadable";
    return std::nullopt;
  }

  std::string schema;
  CacheMetadata metadata;
  metadata.object = object;
  metadata.embedding = embedding;
  if (object) {
    std::string label, kind, extension;
    if (!(input >> schema >> metadata.key >> label >> kind >> extension) ||
        schema != (embedding ? embeddingCacheSchema : objectCacheSchema) ||
        label != "artifact" || kind != "object" || extension != ".o") {
      errorMessage = "metadata has an invalid native artifact schema";
      return std::nullopt;
    }
  } else if (!(input >> schema >> metadata.key) || schema != cacheSchema) {
    errorMessage = "metadata has an invalid source artifact schema";
    return std::nullopt;
  }
  std::string generatedLabel;
  std::string executableLabel;
  std::string symbolsLabel;
  std::string symbolsHash;
  if (!(input >> generatedLabel >> metadata.generated.hash >>
        metadata.generated.size >> executableLabel >>
        metadata.executable.hash >> metadata.executable.size >>
        metadata.executablePermissions >> symbolsLabel >> symbolsHash) ||
      generatedLabel != (object ? "representation" : "generated") ||
      executableLabel != "executable" || symbolsLabel != "symbols" ||
      !validDigest(metadata.key) || !validDigest(metadata.generated.hash) ||
      !validDigest(metadata.executable.hash)) {
    errorMessage = "metadata has an invalid schema or digest";
    return std::nullopt;
  }
  if (symbolsHash != "none") {
    std::uintmax_t symbolsSize = 0;
    if (!validDigest(symbolsHash) || !(input >> symbolsSize)) {
      errorMessage = "metadata has an invalid symbol bundle digest";
      return std::nullopt;
    }
    metadata.symbols = FileDigest{.hash = symbolsHash, .size = symbolsSize};
  }
  if (object && !embedding) {
    std::string label;
    std::size_t count = 0;
    if (!(input >> label >> count) ||
        (label != "objects" && label != "objects-with-edit") || count == 0 ||
        count > maxLlvmCodegenUnits +
                    static_cast<unsigned>(label == "objects-with-edit")) {
      errorMessage = "metadata has an invalid native object count";
      return std::nullopt;
    }
    metadata.editObject = label == "objects-with-edit";
    for (std::size_t i = 1; i < count; ++i) {
      FileDigest digest;
      if (!(input >> label >> digest.hash >> digest.size) ||
          label != "object" || !validDigest(digest.hash)) {
        errorMessage = "metadata has an invalid native object digest";
        return std::nullopt;
      }
      metadata.additionalObjects.push_back(std::move(digest));
    }
  }
  std::string testsLabel;
  if (embedding) {
    std::string label;
    FileDigest header;
    std::size_t count = 0;
    if (!(input >> label >> header.hash >> header.size >> count) ||
        label != "embedding" || !validDigest(header.hash) || count < 4 ||
        count > 100000) {
      errorMessage = "invalid embedding companion metadata";
      return std::nullopt;
    }
    metadata.header = header;
    for (std::size_t i = 0; i < count; ++i) {
      std::string symbol;
      if (!(input >> std::quoted(symbol)) || symbol.empty() ||
          (!metadata.publicSymbols.empty() &&
           symbol <= metadata.publicSymbols.back())) {
        errorMessage = "invalid embedding symbol metadata";
        return std::nullopt;
      }
      metadata.publicSymbols.push_back(std::move(symbol));
    }
  }
  std::size_t testCount = 0;
  std::string testDigest;
  if (!(input >> testsLabel >> testCount >> testDigest) ||
      testsLabel != "tests" || testCount > 100000 || !validDigest(testDigest)) {
    errorMessage = "metadata has an invalid test catalog";
    return std::nullopt;
  }
  for (std::size_t i = 0; i < testCount; ++i) {
    std::string label, name;
    // Read the complete identity after the fixed separator. A row label
    // can contain whitespace, including at either end, but never a newline.
    if (!(input >> label) || label != "case" || input.get() != ' ' ||
        !std::getline(input, name) || !validCatalogName(name) ||
        (!metadata.testCases.empty() && name <= metadata.testCases.back())) {
      errorMessage = "metadata has an invalid or unordered test name";
      return std::nullopt;
    }
    metadata.testCases.push_back(std::move(name));
  }
  if (digestText(testCatalogText(metadata.testCases)) != testDigest) {
    errorMessage = "test catalog digest does not match metadata";
    return std::nullopt;
  }
  std::string trailing;
  if (input >> trailing) {
    errorMessage = "metadata contains unexpected trailing fields";
    return std::nullopt;
  }
  return metadata;
}

std::string renderCacheMetadata(const CacheMetadata &metadata) {
  std::string text =
      std::string(metadata.embedding ? embeddingCacheSchema
                  : metadata.object  ? objectCacheSchema
                                     : cacheSchema) +
      "\n" + metadata.key + "\n" +
      (metadata.object ? "artifact object .o\nrepresentation " : "generated ") +
      metadata.generated.hash + " " + std::to_string(metadata.generated.size) +
      "\n" + "executable " + metadata.executable.hash + " " +
      std::to_string(metadata.executable.size) + " " +
      std::to_string(metadata.executablePermissions) + "\n" + "symbols " +
      (metadata.symbols ? metadata.symbols->hash + " " +
                              std::to_string(metadata.symbols->size)
                        : std::string("none")) +
      "\n";
  if (metadata.object && !metadata.embedding) {
    text += metadata.editObject ? "objects-with-edit " : "objects ";
    text += std::to_string(metadata.additionalObjects.size() + 1) + "\n";
    for (const auto &digest : metadata.additionalObjects)
      text +=
          "object " + digest.hash + " " + std::to_string(digest.size) + "\n";
  }
  if (metadata.embedding) {
    text += "embedding " + metadata.header->hash + " " +
            std::to_string(metadata.header->size) + " " +
            std::to_string(metadata.publicSymbols.size()) + "\n";
    std::ostringstream symbols;
    for (const auto &name : metadata.publicSymbols)
      symbols << std::quoted(name) << '\n';
    text += symbols.str();
  }
  text += "tests " + std::to_string(metadata.testCases.size()) + " " +
          digestText(testCatalogText(metadata.testCases)) + "\n";
  for (const std::string &name : metadata.testCases)
    text += "case " + name + '\n';
  return text;
}

enum class CacheLookupStatus {
  Miss,
  Hit,
  Corrupt,
};

struct CacheLookupResult {
  CacheLookupStatus status = CacheLookupStatus::Miss;
  std::string generated;
  std::vector<std::string> objects;
  std::optional<EmbeddingCompanion> embedding;
  FileDigest executableDigest;
  std::filesystem::perms executablePermissions = std::filesystem::perms::none;
  // The verified debug symbol bundle inside the entry, when it holds one.
  std::optional<std::filesystem::path> symbols;
  std::string detail;
  std::vector<std::string> testCases;
};

std::optional<std::string> readTextFile(const std::filesystem::path &path,
                                        std::string &errorMessage,
                                        std::size_t maximumBytes) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    errorMessage = "cannot read '" + path.string() + "'";
    return std::nullopt;
  }
  std::string contents;
  std::array<char, 64 * 1024> buffer{};
  while (input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = static_cast<std::size_t>(input.gcount());
    if (count > maximumBytes - contents.size()) {
      errorMessage = "file exceeds read limit";
      return std::nullopt;
    }
    contents.append(buffer.data(), count);
  }
  if (input.bad()) {
    errorMessage = "cannot finish reading '" + path.string() + "'";
    return std::nullopt;
  }
  return contents;
}

CacheLookupResult lookupCacheEntry(const std::filesystem::path &entry,
                                   std::string_view expectedKey, bool object,
                                   bool requiresSymbols, bool embedding,
                                   unsigned expectedObjects,
                                   bool allowsEditObject) {
  const std::filesystem::path metadataPath = entry / "metadata";
  const std::filesystem::path generatedPath =
      entry / cacheRepresentationFile(object);
  const std::filesystem::path executablePath = entry / "executable";
  std::error_code error;
  const bool entryExists = std::filesystem::exists(entry, error);
  if (error) {
    return {.status = CacheLookupStatus::Corrupt,
            .detail = "cannot inspect cache entry: " + error.message()};
  }
  if (!entryExists) {
    return {.status = CacheLookupStatus::Miss,
            .detail = "no entry for this input identity"};
  }

  std::string detail;
  if (object) {
    for (const auto &path : {metadataPath, generatedPath, executablePath}) {
      error.clear();
      if (!std::filesystem::is_regular_file(
              std::filesystem::symlink_status(path, error)) ||
          error) {
        return {.status = CacheLookupStatus::Corrupt,
                .detail = "native cache payload is not a regular file"};
      }
    }
  }
  std::optional<CacheMetadata> metadata =
      readCacheMetadata(metadataPath, object, embedding, detail);
  if (!metadata) {
    return {.status = CacheLookupStatus::Corrupt, .detail = std::move(detail)};
  }
  if (object &&
      ((metadata->editObject && !allowsEditObject) ||
       metadata->additionalObjects.size() + 1 !=
           expectedObjects + static_cast<unsigned>(metadata->editObject)))
    return {.status = CacheLookupStatus::Corrupt,
            .detail = "cached object count does not match the requested units"};
  if (metadata->symbols.has_value() != requiresSymbols)
    return {.status = CacheLookupStatus::Corrupt,
            .detail =
                "debug companion presence does not match the requested policy"};

  if (metadata->key != expectedKey) {
    return {.status = CacheLookupStatus::Corrupt,
            .detail = "metadata key does not match its cache directory"};
  }

  std::optional<std::string> generated = readTextFile(generatedPath, detail);
  if (!generated) {
    return {.status = CacheLookupStatus::Corrupt, .detail = std::move(detail)};
  }
  const FileDigest generatedDigest{.hash = digestText(*generated),
                                   .size = generated->size()};
  if (generatedDigest != metadata->generated) {
    return {.status = CacheLookupStatus::Corrupt,
            .detail = "backend representation digest does not match metadata"};
  }
  std::vector<std::string> objects;
  if (object) {
    objects.push_back(std::move(*generated));
    for (std::size_t index = 0; index < metadata->additionalObjects.size();
         ++index) {
      const auto path = entry / cacheObjectFile(index + 1);
      error.clear();
      if (!std::filesystem::is_regular_file(
              std::filesystem::symlink_status(path, error)) ||
          error)
        return {.status = CacheLookupStatus::Corrupt,
                .detail = "cached object is not a regular file"};
      auto bytes = readTextFile(path, detail);
      if (!bytes ||
          FileDigest{.hash = digestText(*bytes), .size = bytes->size()} !=
              metadata->additionalObjects[index])
        return {.status = CacheLookupStatus::Corrupt,
                .detail = "cached object digest does not match metadata"};
      objects.push_back(std::move(*bytes));
    }
  }
  const std::optional<FileDigest> executableDigest =
      digestFile(executablePath, detail);
  if (!executableDigest || *executableDigest != metadata->executable) {
    return {.status = CacheLookupStatus::Corrupt,
            .detail = executableDigest
                          ? "executable digest does not match metadata"
                          : std::move(detail)};
  }
  std::error_code permissionError;
  const std::filesystem::perms executablePermissions =
      std::filesystem::status(executablePath, permissionError).permissions() &
      std::filesystem::perms::mask;
  if (permissionError || static_cast<std::uint32_t>(executablePermissions) !=
                             metadata->executablePermissions) {
    return {.status = CacheLookupStatus::Corrupt,
            .detail = permissionError
                          ? "cannot inspect executable permissions: " +
                                permissionError.message()
                          : "executable permissions do not match metadata"};
  }
  std::optional<std::filesystem::path> symbols;
  if (metadata->symbols) {
    const std::filesystem::path symbolsPath = entry / cacheSymbolsDirectory;
    const std::optional<FileDigest> symbolsDigest =
        digestTree(symbolsPath, detail);
    if (!symbolsDigest || *symbolsDigest != *metadata->symbols) {
      return {.status = CacheLookupStatus::Corrupt,
              .detail = symbolsDigest
                            ? "debug symbol bundle digest does not match "
                              "metadata"
                            : std::move(detail)};
    }
    symbols = symbolsPath;
  }
  const std::string detailText =
      symbols ? "verified backend representation, executable and debug "
                "symbol digests"
              : "verified backend representation and executable digests";
  std::optional<EmbeddingCompanion> companion;
  if (embedding) {
    const auto path = entry / "embedding.h";
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status))
      return {.status = CacheLookupStatus::Corrupt,
              .detail = "embedding header file kind differs"};
    const auto header = readTextFile(path, detail);
    if (!header || FileDigest{.hash = digestText(*header),
                              .size = header->size()} != metadata->header)
      return {.status = CacheLookupStatus::Corrupt,
              .detail = "embedding header digest or file kind differs"};
    companion = EmbeddingCompanion{*header, metadata->publicSymbols};
  }
  return {.status = CacheLookupStatus::Hit,
          .generated = object ? std::string{} : std::move(*generated),
          .objects = std::move(objects),
          .embedding = std::move(companion),
          .executableDigest = *executableDigest,
          .executablePermissions = executablePermissions,
          .symbols = std::move(symbols),
          .detail = detailText + ", and test catalog digest",
          .testCases = std::move(metadata->testCases)};
}

bool writeBinaryFile(const std::filesystem::path &path,
                     std::string_view contents, std::string &errorMessage) {
  std::ofstream output(path, std::ios::binary);
  if (!output) {
    errorMessage = "cannot open '" + path.string() + "' for writing";
    return false;
  }
  output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  output.close();
  if (!output) {
    errorMessage = "cannot finish writing '" + path.string() + "'";
    return false;
  }
  return true;
}

bool publishTextAtomically(const std::filesystem::path &destination,
                           std::string_view contents,
                           std::string &errorMessage) {
  const std::filesystem::path staged = stagedArtifactPath(destination);
  TemporaryArtifact stagedArtifact(staged, true);
  if (!writeBinaryFile(staged, contents, errorMessage)) {
    return false;
  }
  // First, because another thread can read it as soon as it is published.
  ProjectRecords::wrote(contents);
  const ArtifactPublishResult published = publishArtifact(staged, destination);
  if (!published.succeeded()) {
    errorMessage = "cannot publish '" + destination.string() +
                   "': " + published.error.message();
    return false;
  }
  return true;
}

ArtifactPublishResult copyFileAtomically(
    const std::filesystem::path &source,
    const std::filesystem::path &destination, std::string &errorMessage,
    const std::optional<FileDigest> &expected = std::nullopt,
    const std::optional<std::filesystem::perms> &expectedPermissions =
        std::nullopt) {
  const std::filesystem::path staged = stagedArtifactPath(destination);
  TemporaryArtifact stagedArtifact(staged, true);
  std::error_code error;
  std::filesystem::copy_file(source, staged, error);
  if (error) {
    errorMessage = "cannot copy '" + source.string() +
                   "' to staged artifact '" + staged.string() +
                   "': " + error.message();
    return {error};
  }
  error.clear();
  std::filesystem::perms permissions =
      std::filesystem::status(source, error).permissions();
  if (expectedPermissions) {
    permissions = *expectedPermissions;
  }
  if (!error) {
    std::filesystem::permissions(staged, permissions,
                                 std::filesystem::perm_options::replace, error);
  }
  if (error) {
    errorMessage = "cannot preserve permissions for staged artifact '" +
                   staged.string() + "': " + error.message();
    return {error};
  }
  if (expected) {
    const std::optional<FileDigest> stagedDigest =
        digestFile(staged, errorMessage);
    if (!stagedDigest || *stagedDigest != *expected) {
      if (stagedDigest) {
        errorMessage =
            "staged artifact digest changed during cache restoration";
      }
      return {std::make_error_code(std::errc::io_error)};
    }
  }
  const ArtifactPublishResult published = publishArtifact(staged, destination);
  if (!published.succeeded()) {
    errorMessage = "cannot publish '" + destination.string() +
                   "': " + published.error.message();
  }
  return published;
}

bool storeCacheEntry(const ExecutableBuildRequest &request,
                     const std::filesystem::path &linkedImage,
                     const std::filesystem::path &entry, std::string_view key,
                     const BackendArtifact &artifact,
                     const std::vector<std::string> &testCases,
                     bool hasEditObject, std::string &errorMessage) {
  if (!request.managedOutput()) {
    errorMessage = "cache publication requires a managed project output";
    return false;
  }
  const std::filesystem::path metadataPath = entry / "metadata";
  if (const std::optional<std::string> diagnostic =
          managedPathDiagnostic(*request.managedOutput(), metadataPath, true)) {
    errorMessage = *diagnostic;
    return false;
  }

  const bool object = nativeObjectCache(request);
  if (artifact.kind != (object ? BackendArtifactKind::Object
                               : BackendArtifactKind::Source) ||
      artifact.extension != (object ? ".o" : ".cpp")) {
    errorMessage = "backend artifact does not match the cache schema";
    return false;
  }
  if (object && artifact.objects.size() !=
                    request.compilation().llvmCodegenUnits().units +
                        static_cast<unsigned>(hasEditObject)) {
    errorMessage = "backend object count does not match the cache schema";
    return false;
  }
  const std::string_view generated =
      object ? artifact.objects.front() : artifact.contents;
  const std::filesystem::path generatedPath =
      entry / cacheRepresentationFile(object);
  const std::filesystem::path executablePath = entry / "executable";
  const FileDigest generatedDigest{.hash = digestText(generated),
                                   .size = generated.size()};
  if (!publishTextAtomically(generatedPath, generated, errorMessage)) {
    return false;
  }
  std::vector<FileDigest> additionalObjects;
  for (std::size_t index = 1; index < artifact.objects.size(); ++index) {
    const std::string_view bytes = artifact.objects[index];
    if (!publishTextAtomically(entry / cacheObjectFile(index), bytes,
                               errorMessage))
      return false;
    additionalObjects.push_back(
        {.hash = digestText(bytes), .size = bytes.size()});
  }
  const ArtifactPublishResult executablePublished =
      copyFileAtomically(linkedImage, executablePath, errorMessage);
  if (!executablePublished.succeeded()) {
    return false;
  }
  const std::optional<FileDigest> executableDigest =
      digestFile(executablePath, errorMessage);
  if (!executableDigest) {
    return false;
  }
  std::error_code permissionError;
  const std::filesystem::perms executablePermissions =
      std::filesystem::status(executablePath, permissionError).permissions() &
      std::filesystem::perms::mask;
  if (permissionError) {
    errorMessage = "cannot inspect cached executable permissions: " +
                   permissionError.message();
    return false;
  }

  CacheMetadata metadata{.key = std::string(key),
                         .object = object,
                         .embedding = embeddingBuild(request),
                         .editObject = hasEditObject,
                         .generated = generatedDigest,
                         .additionalObjects = std::move(additionalObjects),
                         .executable = *executableDigest,
                         .executablePermissions =
                             static_cast<std::uint32_t>(executablePermissions),
                         .testCases = testCases};
  if (metadata.embedding) {
    if (!artifact.embedding) {
      errorMessage = "embedding cache publication lost its companion";
      return false;
    }
    const auto &companion = *artifact.embedding;
    if (!publishTextAtomically(entry / "embedding.h", companion.header,
                               errorMessage))
      return false;
    metadata.header = FileDigest{.hash = digestText(companion.header),
                                 .size = companion.header.size()};
    metadata.publicSymbols = companion.publicSymbols;
    std::sort(metadata.publicSymbols.begin(), metadata.publicSymbols.end());
  }
  // A source-level debug build on Darwin published its symbol bundle beside
  // the executable; the entry keeps a copy so a hit can restore both.
  const std::filesystem::path symbolsPath = entry / cacheSymbolsDirectory;
  std::error_code symbolsError;
  std::filesystem::remove_all(symbolsPath, symbolsError);
  if (request.compilation().debugInfo() &&
      request.compilation().target().os == "macos") {
    const std::filesystem::path published(request.output().string() + ".dSYM");
    if (std::filesystem::is_directory(published, symbolsError)) {
      if (!copyTree(published, symbolsPath, errorMessage)) {
        return false;
      }
      metadata.symbols = digestTree(symbolsPath, errorMessage);
      if (!metadata.symbols) {
        return false;
      }
    }
  }
  // Metadata is the commit marker. Readers ignore incomplete entries until it
  // has been atomically replaced after both payloads have been published.
  return publishTextAtomically(metadataPath, renderCacheMetadata(metadata),
                               errorMessage);
}

// One atomic, checksummed record preserves the ordered object list without
// recording any executable or native dependency. Lengths delimit binary bytes.
std::string compilationObjectsPayload(const std::vector<std::string> &objects) {
  std::string payload = std::to_string(objects.size()) + "\n";
  for (const auto &object : objects) {
    payload += std::to_string(object.size()) + "\n";
    payload += object;
  }
  return payload;
}

std::optional<std::vector<std::string>> readCompilationObjects(
    const std::filesystem::path &path, std::string_view key,
    std::size_t expectedObjects, std::optional<std::string> &warning,
    bool allowEmptyLastPart = false, bool allowEditObject = false) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error))
    return std::nullopt;
  std::string detail;
  auto record = readTextFile(path, detail);
  if (record)
    ProjectRecords::read(*record);
  constexpr std::size_t digestLength = 64;
  const auto headerSize = key.size() + digestLength;
  if (record && record->size() > headerSize && record->starts_with(key)) {
    const auto bytes = std::string_view(*record);
    auto payload = bytes.substr(headerSize);
    if (digestText(payload) == bytes.substr(key.size(), digestLength)) {
      const auto length = [&]() -> std::optional<std::size_t> {
        const auto end = payload.find('\n');
        if (end == std::string_view::npos || end == 0)
          return std::nullopt;
        std::size_t value = 0;
        const auto parsed =
            std::from_chars(payload.data(), payload.data() + end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != payload.data() + end)
          return std::nullopt;
        payload.remove_prefix(end + 1);
        return value;
      };
      const auto count = length();
      if (count && *count != 0 &&
          (*count == expectedObjects ||
           (allowEditObject && *count == expectedObjects + 1))) {
        std::vector<std::string> objects;
        for (std::size_t index = 0; index < *count; ++index) {
          const auto size = length();
          if (!size || *size > payload.size() ||
              (*size == 0 && !(allowEmptyLastPart && index + 1 == *count)))
            break;
          objects.emplace_back(payload.substr(0, *size));
          payload.remove_prefix(*size);
        }
        if (objects.size() == *count && payload.empty())
          return objects;
      }
    }
  }
  warning = "gti: ignored corrupt compiled GTI object cache entry '" +
            path.string() + "'";
  return std::nullopt;
}

// Project-local receipts are performance hints. Competing rebuilds may
// replace one another's snapshot; the next build validates individual keys.
class ProjectParsedBodies final : public ParsedBodyStore {
public:
  ProjectParsedBodies(const ExecutableBuildRequest &request,
                      std::string producer)
      : policy(*request.managedOutput()),
        root(request.cache()->root / "parsed-bodies-v1"),
        producer(std::move(producer)) {}
  std::string keyFor(const SourceUnit &unit,
                     std::string_view source) const override {
    IdentityBuilder id;
    id.add("parser.producer", producer);
    id.add("parser.path", unit.path.string());
    id.add("parser.source", source);
    // A retained file can receive a different preprocessed token stream.
    // Positions and kinds select exact written token bytes from the source.
    std::string positions;
    const auto path = unit.path.string();
    for (const auto &t : *unit.tokens) {
      if (t.generated || t.expansion || t.completion || t.sourceLength ||
          t.configurationFlagReference || t.configurationFlagDefined ||
          (!t.source.text().empty() && t.source.text() != path) ||
          t.position > source.size())
        return {};
      std::uint64_t encoded = (static_cast<std::uint64_t>(t.position) << 8) |
                              static_cast<unsigned>(t.kind);
      for (unsigned i = 0; i < 8; ++i)
        positions.push_back(static_cast<char>(encoded >> (8 * i)));
    }
    id.add("parser.tokens", positions);
    id.add("parser.syntax", std::to_string(unit.syntaxDigest));
    return id.finish();
  }
  std::optional<std::string> read(std::string_view key) const override {
    auto path = root / std::string(key);
    if (managedPathDiagnostic(policy, path, false))
      return {};
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) > 8 * 1024 * 1024 || ec)
      return {};
    std::optional<std::string> warning;
    if (auto row = readCompilationObjects(path, key, 1, warning))
      return std::move(row->front());
    return {};
  }
  void write(std::string_view key, const std::string &bytes) const override {
    auto path = root / std::string(key);
    if (bytes.size() > 7 * 1024 * 1024 ||
        managedPathDiagnostic(policy, path, true))
      return;
    auto payload = compilationObjectsPayload({bytes});
    std::string error;
    publishTextAtomically(
        path, std::string(key) + digestText(payload) + payload, error);
  }

private:
  const ManagedOutputPolicy &policy;
  std::filesystem::path root;
  std::string producer;
};
// The project owns its cache files. Only a digest recorded outside that
// directory by a successful compiler run can attest a verification result.
// One fixed-size stamp per bucket bounds storage across projects and versions.
std::optional<std::filesystem::path>
verifiedFunctionStamp(std::string_view key) {
#if defined(__APPLE__) || defined(__linux__)
  const auto uid = ::geteuid();
  // All projects of a user share these buckets, so one can cost another its
  // saved results (#1450). A test sets a directory of its own.
  const char *own = std::getenv("GTI_VERIFIED_STAMP_ROOT");
  const auto directory =
      std::filesystem::path(own && *own == '/' ? own : "/tmp") /
      ("gti-verified-functions-" + std::to_string(uid));
  if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
    return std::nullopt;
  struct stat st{};
  if (::lstat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != uid || (st.st_mode & 0777) != 0700)
    return std::nullopt;
  return directory / key.substr(0, 3);
#else
  (void)key;
  return std::nullopt;
#endif
}

// Separate pools of 256 slots for macros, constants and unit checks. The
// fixed-size attestation names the compiler/configuration, exact input key and
// byte hash. Concurrent writers can cause a miss, never acceptance of another
// payload.
class ProjectCheckedInputs final : public StagedMacroStore {
public:
  static constexpr std::string_view observedExpansionKey =
      "observed-expansions-v1";
  static constexpr std::string_view sourceRetryKey = "package-source-retry-v1";
  static constexpr std::string_view evaluationKey = "verified-evaluations-v1";
  ProjectCheckedInputs(const ManagedOutputPolicy &policy,
                       std::filesystem::path root, std::string producer)
      : policy(policy), root(std::move(root)), producer(std::move(producer)) {}
  std::optional<std::string> read(std::string_view key) const override {
    const auto id = digestText(producer + std::string(key));
    for (unsigned probe = 0; probe < ways(key); ++probe) {
      const auto slot = slotPaths(key, id, probe);
      if (!slot)
        return {};
      const auto stamp = readStamp(*slot);
      if (!stamp || !stamp->starts_with(id))
        continue;
      std::error_code ec;
      if (managedPathDiagnostic(policy, slot->path, false) ||
          !std::filesystem::is_regular_file(
              std::filesystem::symlink_status(slot->path, ec)) ||
          ec || std::filesystem::file_size(slot->path, ec) > maximumBytes || ec)
        continue;
      std::string error;
      auto bytes = readTextFile(slot->path, error, maximumBytes);
      if (!bytes || bytes->empty())
        continue;
      ProjectRecords::read(*bytes);
      if (*stamp == id + digestText(*bytes))
        return bytes;
    }
    return {};
  }
  void write(std::string_view key, std::string_view bytes) const override {
    if (bytes.empty() || bytes.size() > maximumBytes)
      return;
    const auto id = digestText(producer + std::string(key));
    std::optional<Slot> selected;
    for (unsigned probe = 0; probe < ways(key); ++probe) {
      auto slot = slotPaths(key, id, probe);
      if (!slot || managedPathDiagnostic(policy, slot->path, true))
        continue;
      if (ways(key) == 1) {
        selected = std::move(slot);
        break;
      }
      std::error_code ec;
      const auto status = std::filesystem::symlink_status(slot->path, ec);
      if (status.type() == std::filesystem::file_type::not_found) {
        selected = std::move(slot);
        break;
      }
      if (ec || !std::filesystem::is_regular_file(status))
        continue;
      // Prefer an empty slot to evicting another macro. A completed
      // program replaces its own retry hint in place.
      const auto stamp = readStamp(*slot);
      if (stamp && stamp->starts_with(id)) {
        selected = std::move(slot);
        break;
      }
      if (!selected)
        selected = std::move(slot);
    }
    std::string error;
    if (selected &&
        publishTextAtomically(selected->path, std::string(bytes), error))
      publishTextAtomically(selected->stamp, id + digestText(bytes), error);
  }

private:
  struct Slot {
    std::filesystem::path path;
    std::filesystem::path stamp;
  };
  static std::optional<std::string> readStamp(const Slot &slot) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(
            std::filesystem::symlink_status(slot.stamp, ec)) ||
        ec || std::filesystem::file_size(slot.stamp, ec) != 128 || ec)
      return {};
    std::string error;
    return readTextFile(slot.stamp, error, 128);
  }
  static unsigned ways(std::string_view key) {
    return key == sourceRetryKey || key == evaluationKey ||
                   key == observedExpansionKey ||
                   key.starts_with(constantKeyPrefix)
               ? 1
               : 4;
  }
  std::optional<Slot> slotPaths(std::string_view key, const std::string &id,
                                unsigned probe) const {
    // Partition the same 256 macro slots into 64 four-way sets. Probe
    // the original bucket first. Only the location changes: the stamp
    // always binds the complete, unmodified input identity and payload.
    auto bucket = id.substr(0, 3);
    constexpr std::string_view hex = "0123456789abcdef";
    if (probe)
      bucket[1] = hex[hex.find(bucket[1]) ^ probe];
    auto path = root / bucket.substr(0, 2);
    const auto suffix = key == sourceRetryKey                ? ".source-retry"
                        : key == observedExpansionKey        ? ".expansions"
                        : key == evaluationKey               ? ".evaluations"
                        : key.starts_with(constantKeyPrefix) ? ".constexpr"
                                                             : ".macro";
    if (ways(key) == 1)
      path += suffix;
    auto stamp = verifiedFunctionStamp(bucket);
    if (!stamp)
      return {};
    *stamp += suffix;
    return Slot{std::move(path), std::move(*stamp)};
  }
  static constexpr size_t maximumBytes = 16 * 1024 * 1024;
  const ManagedOutputPolicy &policy;
  std::filesystem::path root;
  std::string producer;
};

class ProjectFrontendSnapshot {
public:
  ProjectFrontendSnapshot(const ExecutableBuildRequest &request,
                          std::string_view producer)
      : policy(*request.managedOutput()) {
    IdentityBuilder id;
    id.add("frontend-snapshot-v3", producer);
    id.add("entry", request.compilation().entry().string());
    key = id.finish();
    path = request.cache()->root / "frontend-v3" / key;
    stamp = verifiedFunctionStamp(key);
  }
  void load(FrontendReuse &reuse) const {
    reuse.hirExpressions = std::make_shared<HirExpressionCache>();
    reuse.mir = std::make_shared<MirVerificationCache>();
    if (stamp)
      reuse.mir->setStagedMacroStore(std::make_shared<ProjectCheckedInputs>(
          policy, path.parent_path().parent_path() / "staged-macros-v1", key));
    if (stamp)
      reuse.mir->restoreVerifiedFunctionSnapshot({});
    if (managedPathDiagnostic(policy, path, false))
      return;
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) > 18 * 1024 * 1024 || ec)
      return;
    std::optional<std::string> warning;
    auto parts = readCompilationObjects(path, key, 4, warning);
    if (!parts)
      return;
    if ((*parts)[1].starts_with("H"))
      reuse.hirExpressions->restore(std::string_view((*parts)[1]).substr(1));
    const std::string_view boundaries = parts->front();
    const std::string_view functions = (*parts)[3];
    bool authenticated = false;
    if (stamp && boundaries.starts_with("M") && functions.starts_with("F") &&
        functions.size() > 1 &&
        std::filesystem::is_regular_file(
            std::filesystem::symlink_status(*stamp, ec)) &&
        std::filesystem::file_size(*stamp, ec) == key.size() + 128 && !ec) {
      std::string error;
      authenticated = readTextFile(*stamp, error) ==
                      key + digestText(boundaries) + digestText(functions);
    }
    if (authenticated)
      reuse.mir->restoreVerifiedFunctionSnapshot(functions.substr(1), true);
    if ((authenticated || !stamp) && boundaries.starts_with("M"))
      reuse.mir->restoreBoundarySnapshot(boundaries.substr(1));
  }
  void save(const FrontendReuse &reuse,
            const CompilationResult &compiled) const {
    if (!compiled.succeeded() || managedPathDiagnostic(policy, path, true))
      return;
    auto functions = std::string("F");
    if (stamp)
      functions += reuse.mir->verifiedFunctionSnapshot();
    auto boundaries = "M" + reuse.mir->boundarySnapshot();
    // Keep the v3 section layout for existing snapshots. Dispatcher names
    // come from current declarations, so the old catalog slot stays empty.
    auto payload = compilationObjectsPayload(
        {boundaries, "H" + reuse.hirExpressions->snapshot(), "T\n", functions});
    std::string error;
    if (publishTextAtomically(path, key + digestText(payload) + payload,
                              error) &&
        stamp && functions.size() > 1)
      publishTextAtomically(
          *stamp, key + digestText(boundaries) + digestText(functions), error);
  }

private:
  const ManagedOutputPolicy &policy;
  std::string key;
  std::filesystem::path path;
  std::optional<std::filesystem::path> stamp;
};
class ProjectCodegenUnitCache final : public LlvmCodegenUnitCache {
public:
  ProjectCodegenUnitCache(std::filesystem::path root,
                          const ManagedOutputPolicy &policy,
                          std::string producer)
      : root(std::move(root)), policy(policy), producer(std::move(producer)) {}

  std::optional<std::string> lookup(std::string_view bitcode,
                                    std::string &key) override {
    IdentityBuilder identity;
    identity.add("codegen-unit-producer-v1", producer);
    identity.add("bitcode", bitcode);
    key = identity.finish();
    const auto path = root / key;
    std::lock_guard lock(mutex);
    ++attempts;
    if (auto error = managedPathDiagnostic(policy, path, false)) {
      warning = std::move(error);
      return std::nullopt;
    }
    if (auto row = readCompilationObjects(path, key, 1, warning)) {
      ++hits;
      return std::move(row->front());
    }
    return std::nullopt;
  }

  void store(const std::string &key, const std::string &object) override {
    const auto path = root / key;
    std::lock_guard lock(mutex);
    if (auto error = managedPathDiagnostic(policy, path, true)) {
      warning = std::move(error);
      return;
    }
    auto payload = compilationObjectsPayload({object});
    std::string error;
    if (!publishTextAtomically(path, key + digestText(payload) + payload,
                               error))
      warning = "gti: could not cache LLVM code generation unit: " + error;
  }

  unsigned attempts = 0;
  unsigned hits = 0;
  std::optional<std::string> warning;

private:
  std::filesystem::path root;
  const ManagedOutputPolicy &policy;
  std::string producer;
  std::mutex mutex;
};

std::optional<std::string>
loadedSourceCollisionDiagnostic(const std::filesystem::path &artifact,
                                std::string_view artifactKind,
                                const SourceManager &sources) {
  const std::optional<std::filesystem::path> collision =
      findLoadedSourceCollision(artifact, sources);
  if (!collision) {
    return std::nullopt;
  }
  return "gti: refusing to overwrite loaded source '" + collision->string() +
         "' with " + std::string(artifactKind) + " '" + artifact.string() + "'";
}

// The declared native library search directories in the exact order the link
// command emits them, which is the order the linker searches them: the
// selected package's own directories first, then each dependency group's in
// composed order. `effectiveNativeInputs` builds the same sequence.
std::vector<std::filesystem::path>
nativeLibrarySearchDirectories(const NativeInputs &inputs) {
  std::vector<std::filesystem::path> directories = inputs.libraryDirectories;
  for (const NativeDependencyGroup &group : inputs.dependencyGroups) {
    append(directories, group.libraryDirectories);
  }
  return directories;
}

#if defined(__APPLE__)
// The one link input in a linker map that `matches`, which answers for `what`.
std::optional<std::filesystem::path> linkMapSelection(
    std::string_view linkMap, const std::string &what,
    const std::function<bool(const std::filesystem::path &)> &matches,
    std::string &detail) {
  std::optional<std::filesystem::path> selected;
  while (!linkMap.empty()) {
    const std::size_t newline = linkMap.find('\n');
    std::string_view line = linkMap.substr(0, newline);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line == "# Sections:") {
      break;
    }
    const std::size_t fieldEnd = line.find("] ");
    if (fieldEnd != std::string_view::npos) {
      const std::filesystem::path candidate(line.substr(fieldEnd + 2));
      if (matches(candidate)) {
        const std::filesystem::path normalized = normalizedAbsolute(candidate);
        if (selected && *selected != normalized) {
          detail = what + " resolved to multiple link inputs";
          return std::nullopt;
        }
        selected = normalized;
      }
    }
    if (newline == std::string_view::npos) {
      break;
    }
    linkMap.remove_prefix(newline + 1);
  }
  if (!selected) {
    detail = what + " did not appear in the native linker's map";
  }
  return selected;
}

// The directories that the linker says it searches for libraries.
std::vector<std::filesystem::path>
librarySearchPathsFromLinker(std::string_view output) {
  std::vector<std::filesystem::path> paths;
  bool listed = false;
  while (!output.empty()) {
    const std::size_t newline = output.find('\n');
    const std::string_view line = output.substr(0, newline);
    if (listed && !line.starts_with('\t')) {
      break;
    }
    if (listed) {
      paths.emplace_back(line.substr(1));
    }
    listed = listed || line == "Library search paths:";
    if (newline == std::string_view::npos) {
      break;
    }
    output.remove_prefix(newline + 1);
  }
  return paths;
}
#endif

// Uses the selected native compiler and linker to resolve every `-framework`
// name, and every `-l` name that no declared directory answers, exactly as the
// real link will. The emitted Apple link map names the chosen stub, archive or
// binary; that file then joins the cache key by path and content. A failed,
// missing, or ambiguous trace remains a conservative cache bypass and never
// prevents the ordinary native build from running.
std::optional<std::string>
resolveNativeLinkNames(const ExecutableBuildRequest &request,
                       const std::vector<std::string> &libraryNames,
                       const std::vector<std::string> &frameworkNames,
                       NativeLinkIdentityPlan &plan) {
  if (libraryNames.empty() && frameworkNames.empty()) {
    return std::nullopt;
  }
#if !defined(__APPLE__)
  (void)request;
  (void)plan;
  if (!libraryNames.empty()) {
    return "native library '-l" + libraryNames.front() +
           "' does not resolve inside the declared native library search "
           "directories";
  }
  return "name-resolved frameworks require an Apple linker resolution trace";
#else
  struct Name {
    std::string text;
    bool framework;
    bool operator==(const Name &) const = default;
  };
  std::vector<Name> names;
  for (const bool framework : {false, true}) {
    for (const auto &text : framework ? frameworkNames : libraryNames) {
      Name name{text, framework};
      if (std::find(names.begin(), names.end(), name) == names.end()) {
        names.push_back(std::move(name));
      }
    }
  }
  const std::vector<std::filesystem::path> declared =
      libraryNames.empty()
          ? std::vector<std::filesystem::path>{}
          : nativeLibrarySearchDirectories(request.nativeInputs());

  // The answer holds while nothing it was chosen from or by has changed.
  std::string question = "link names " + request.nativeCompiler();
  {
    std::vector<std::string> policy;
    appendNativeTargetPolicy(policy, request.nativeInputs().targetPolicy);
    for (const auto &directory : declared)
      policy.push_back("-L" + directory.string());
    for (const auto &name : names)
      policy.push_back((name.framework ? "-framework " : "-l") + name.text);
    for (const auto &part : policy)
      question.append("\x1f").append(part);
  }
  struct Answer {
    std::vector<std::filesystem::path> searched, files;
  };
  const auto answer = [&](const Answer &found) {
    std::string text;
    const auto stamp = [&](const std::filesystem::path &path) {
      const auto seen = InputStamp::of(path);
      for (const auto value :
           {seen.size, seen.modifiedNs, seen.changedNs, seen.inode})
        text.append(std::to_string(value)).push_back(' ');
    };
    if (const auto compiler =
            resolveExecutableForIdentity(request.nativeCompiler()))
      stamp(*compiler);
    for (const char *root :
         {"/var/db/xcode_select_link", "/Library/Frameworks", "/usr/local/lib",
          "/Library/Developer/CommandLineTools",
          "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk"})
      stamp(root);
    for (const auto &directory : found.searched) {
      stamp(directory);
      text.append("\x1d").append(directory.string()).append("\x1e");
    }
    for (const auto &file : found.files) {
      stamp(file);
      stamp(file.parent_path().parent_path());
      text.append("\x1f").append(file.string()).append("\x1e");
    }
    return text;
  };
  const auto accept = [&](const Answer &found) {
    for (const auto &directory : found.searched)
      BuildInputs::note(directory);
    for (std::size_t index = 0; index < names.size(); ++index) {
      if (names[index].framework)
        plan.frameworks.push_back(
            {.name = names[index].text, .file = found.files[index]});
      else
        plan.libraries.push_back(
            {.name = names[index].text, .file = found.files[index]});
    }
  };
  if (const auto known = BuildMemo::find(question)) {
    Answer found;
    std::string_view rest = *known;
    for (;;) {
      const auto begin = rest.find_first_of("\x1d\x1f");
      const auto end = rest.find('\x1e', begin);
      if (begin == std::string_view::npos || end == std::string_view::npos)
        break;
      (rest[begin] == '\x1d' ? found.searched : found.files)
          .emplace_back(rest.substr(begin + 1, end - begin - 1));
      rest.remove_prefix(end + 1);
    }
    if (found.files.size() == names.size() && answer(found) == *known) {
      accept(found);
      return std::nullopt;
    }
  }

  const std::filesystem::path source =
      temporaryArtifactPath(request.output(), ".link-probe.cpp");
  const std::filesystem::path output =
      temporaryArtifactPath(request.output(), ".link-probe");
  const std::filesystem::path linkMap =
      temporaryArtifactPath(request.output(), ".link-probe.map");
  TemporaryArtifact sourceCleanup(source, true);
  TemporaryArtifact outputCleanup(output, true);
  TemporaryArtifact linkMapCleanup(linkMap, true);
  std::string writeError;
  if (!publishTextAtomically(source, "int main() { return 0; }\n",
                             writeError)) {
    return "link name resolution probe could not create its source: " +
           writeError;
  }

  std::vector<std::string> command{request.nativeCompiler(), "-x", "c++"};
  appendNativeTargetPolicy(command, request.nativeInputs().targetPolicy);
  command.push_back(source.string());
  command.emplace_back("-x");
  command.emplace_back("none");
  for (const auto &directory : declared) {
    command.push_back("-L" + directory.string());
  }
  for (const auto &name : names) {
    if (name.framework) {
      command.emplace_back("-framework");
      command.push_back(name.text);
    } else {
      command.push_back("-l" + name.text);
    }
  }
  for (const char *option : {"-v", "-map"}) {
    command.emplace_back("-Xlinker");
    command.emplace_back(option);
  }
  command.emplace_back("-Xlinker");
  command.push_back(linkMap.string());
  command.emplace_back("-o");
  command.push_back(output.string());
  const ProcessResult probe =
      invokeProcess(command, {.outputMode = ProcessOutputMode::Capture,
                              .captureSuccessfulOutput = true,
                              .description = "native link name resolution"});
  if (!probe.succeeded()) {
    return "link name resolution probe failed with exit code " +
           std::to_string(probe.exitCode);
  }

  std::string readError;
  const std::optional<std::string> contents = readTextFile(linkMap, readError);
  if (!contents) {
    return "link name resolution probe produced no readable linker map: " +
           readError;
  }
  Answer found;
  if (!libraryNames.empty()) {
    found.searched = librarySearchPathsFromLinker(probe.output);
    if (found.searched.empty()) {
      return "the native linker did not report its library search directories";
    }
  }
  for (const auto &name : names) {
    const std::string what =
        (name.framework ? "framework '" : "native library '-l") + name.text +
        "'";
    std::string detail;
    const std::optional<std::filesystem::path> selected = linkMapSelection(
        *contents, what,
        [&](const std::filesystem::path &candidate) {
          const std::string filename = candidate.filename().string();
          if (name.framework)
            return candidate.string().find("/" + name.text + ".framework/") !=
                       std::string::npos &&
                   (filename == name.text || filename == name.text + ".tbd");
          return filename == "lib" + name.text + ".tbd" ||
                 filename == "lib" + name.text + ".dylib";
        },
        detail);
    if (!selected) {
      return detail;
    }
    std::error_code statusError;
    if (!std::filesystem::is_regular_file(*selected, statusError) ||
        statusError) {
      return what + " resolved to unreadable link input '" +
             selected->string() + "'";
    }
    // A stub is the whole of what a link reads of a system library. A dynamic
    // library also brings in the ones that it depends on.
    if (!name.framework && selected->extension() != ".tbd") {
      return what + " resolved to '" + selected->string() +
             "', which is not a text stub";
    }
    found.files.push_back(*selected);
  }
  BuildMemo::set(std::move(question), answer(found));
  accept(found);
  return std::nullopt;
#endif
}

// Returns the reason a native configuration must bypass the cache, or
// nullopt when every native input can join the identity exactly, filling
// `plan` with the concrete files that named libraries resolved to. Declared
// C and C++ sources and include directories are cacheable through dependency
// discovery and full-tree identity, including a dependency group's, because a
// group composes only validated exact `-D`/`-U` macro definitions. Declared
// library search directories join as full tree identities, so the linker's
// choice among them is a function of hashed content; a `-l` name joins only
// when it resolves to exactly one content-complete file inside them, or when
// Apple's linker names the system file it selects. The remaining bypasses are
// inputs the driver cannot resolve to exact content identities. Narrowing a
// bypass here must never widen what the key trusts: an unidentifiable input
// bypasses.
std::optional<std::string>
nativeCacheBypassDetail(const ExecutableBuildRequest &request,
                        NativeLinkIdentityPlan &plan) {
  plan = {};
  if (request.compilation().backend() != BackendKind::Cpp &&
      request.compilation().backend() != BackendKind::Llvm) {
    return "unknown backend artifact identity";
  }
  const NativeInputs &inputs = request.nativeInputs();
  if (!inputs.compilerArguments.empty() || !inputs.cCompilerArguments.empty() ||
      !inputs.linkerArguments.empty() || !inputs.trailingArguments.empty()) {
    return "opaque native argument vectors can introduce undeclared "
           "compiler and linker inputs";
  }

  // Mirror the link composition `effectiveNativeInputs` performs: the ordered
  // operand vector is authoritative once anything populates it, and the
  // category vectors are the link only when nothing does.
  const bool groupLinkContribution = std::any_of(
      inputs.dependencyGroups.begin(), inputs.dependencyGroups.end(),
      [](const NativeDependencyGroup &group) {
        return !group.linkOperands.empty() || !group.libraryDirectories.empty();
      });
  std::vector<std::filesystem::path> linkFiles;
  std::vector<std::string> namedLibraries;
  std::vector<std::string> namedFrameworks;
  const auto collectOperands =
      [&](const std::vector<NativeLinkOperand> &operands) {
        for (const NativeLinkOperand &operand : operands) {
          switch (operand.kind) {
          case NativeLinkOperandKind::File:
            linkFiles.emplace_back(operand.value);
            break;
          case NativeLinkOperandKind::Library:
            namedLibraries.push_back(operand.value);
            break;
          case NativeLinkOperandKind::Framework:
            namedFrameworks.push_back(operand.value);
            break;
          }
        }
      };
  if (inputs.orderedLinkOperands.empty() && !groupLinkContribution) {
    linkFiles = inputs.libraryFiles;
    namedLibraries = inputs.libraries;
    namedFrameworks = inputs.frameworks;
  } else {
    collectOperands(inputs.orderedLinkOperands);
    for (const NativeDependencyGroup &group : inputs.dependencyGroups) {
      collectOperands(group.linkOperands);
    }
  }

  const std::vector<std::filesystem::path> searchDirectories =
      nativeLibrarySearchDirectories(inputs);
  std::vector<std::string> systemLibraries;
  for (const std::string &library : namedLibraries) {
    const NativeLibraryResolution resolution =
        resolveNativeLibraryName(library, searchDirectories);
    switch (resolution.status) {
    case NativeLibraryResolutionStatus::Resolved:
      plan.libraries.push_back({.name = library, .file = resolution.file});
      linkFiles.push_back(resolution.file);
      break;
    case NativeLibraryResolutionStatus::Unresolved:
      plan.hasUnresolvedLibrary = true;
      systemLibraries.push_back(library);
      break;
    case NativeLibraryResolutionStatus::Ambiguous:
      return "native library '-l" + library +
             "' resolves ambiguously in native library search directory '" +
             resolution.directory.string() + "'";
    case NativeLibraryResolutionStatus::UnsupportedSpelling:
      return "native library name '" + library +
             "' is not a plain library name the driver can resolve";
    case NativeLibraryResolutionStatus::DirectoryUnreadable:
      return "native library search directory '" +
             resolution.directory.string() +
             "' cannot be enumerated for cache identity";
    }
  }

  for (const std::filesystem::path &linkFile : linkFiles) {
    switch (classifyNativeLinkInput(linkFile)) {
    case NativeLinkInputClass::StaticArchive:
    case NativeLinkInputClass::RelocatableObject:
      break;
    case NativeLinkInputClass::RequiresDependencyDiscovery:
      return "link input '" + linkFile.string() +
             "' is not a content-complete archive or object (thin archives, "
             "linker scripts, and shared libraries require link-input "
             "discovery)";
    case NativeLinkInputClass::Unreadable:
      return "link input '" + linkFile.string() +
             "' cannot be read for cache identity";
    }
  }
  if (std::optional<std::string> bypass = resolveNativeLinkNames(
          request, systemLibraries, namedFrameworks, plan)) {
    return bypass;
  }
  plan.hasUnresolvedLibrary = false;
  return std::nullopt;
}

bool hasDependencyInjectingNativeEnvironment() {
  // These variables name mutable search roots or toolchain resources. Hashing
  // only the variable spelling cannot identify headers, linker scripts,
  // archives, plugins, or sub-tools reached through the named location.
  constexpr std::array<std::string_view, 15> variables{
      "CPATH",
      "C_INCLUDE_PATH",
      "CPLUS_INCLUDE_PATH",
      "OBJC_INCLUDE_PATH",
      "LIBRARY_PATH",
      "COMPILER_PATH",
      "GCC_EXEC_PREFIX",
      "SDKROOT",
      "DEVELOPER_DIR",
      "LD_LIBRARY_PATH",
      "DYLD_LIBRARY_PATH",
      "DYLD_FRAMEWORK_PATH",
      "DYLD_FALLBACK_FRAMEWORK_PATH",
      "INCLUDE",
      "LIB",
  };
  return std::any_of(variables.begin(), variables.end(),
                     [](std::string_view name) {
                       const std::string ownedName(name);
                       const char *value = std::getenv(ownedName.c_str());
                       return value != nullptr && value[0] != '\0';
                     });
}

std::vector<std::filesystem::path>
nativeCppIncludeDirectories(const ToolchainLayout &toolchain,
                            const NativeInputs &additional) {
  std::vector<std::filesystem::path> directories{toolchain.runtimeInclude};
  append(directories, additional.includeDirectories);
  return directories;
}

// A package object holds everything its package exports. Its entries are
// hidden, so this drops the unused ones and leaves the program's own global
// symbols, which it may look up by name.
void dropUnusedPackageCode(NativeInputs &inputs, const TargetInfo &target) {
  const std::vector<std::string> arguments =
      target.os == "macos"
          ? std::vector<std::string>{"-Wl,-dead_strip", "-Wl,-export_dynamic"}
          : std::vector<std::string>{"-Wl,--gc-sections",
                                     "-Wl,--export-dynamic",
                                     "-Wl,-z,nostart-stop-gc"};
  inputs.linkerArguments.insert(inputs.linkerArguments.begin(),
                                arguments.begin(), arguments.end());
}

NativeInputs
effectiveNativeInputs(const ToolchainLayout &toolchain,
                      const NativeInputs &additional,
                      const std::vector<std::filesystem::path> &nativeObjects) {
  NativeInputs inputs;
  // The resolved cross-compilation policy is driver-owned and must survive
  // link-input assembly: without it the final link would silently run the
  // declared cross compiler in its host configuration.
  inputs.targetPolicy = additional.targetPolicy;
  inputs.instrumentation = additional.instrumentation;
  inputs.includeDirectories =
      nativeCppIncludeDirectories(toolchain, additional);
  append(inputs.compilerArguments, additional.compilerArguments);
  append(inputs.libraryDirectories, additional.libraryDirectories);
  const bool groupLinkContribution = std::any_of(
      additional.dependencyGroups.begin(), additional.dependencyGroups.end(),
      [](const NativeDependencyGroup &group) {
        return !group.linkOperands.empty() || !group.libraryDirectories.empty();
      });
  for (const NativeDependencyGroup &group : additional.dependencyGroups) {
    append(inputs.libraryDirectories, group.libraryDirectories);
  }
  if (additional.orderedLinkOperands.empty() && !groupLinkContribution) {
    append(inputs.libraryFiles, nativeObjects);
    append(inputs.libraryFiles, additional.libraryFiles);
    append(inputs.libraries, additional.libraries);
    append(inputs.frameworks, additional.frameworks);
  } else {
    for (const std::filesystem::path &object : nativeObjects) {
      inputs.orderedLinkOperands.push_back(
          {NativeLinkOperandKind::File, object.string()});
    }
    append(inputs.orderedLinkOperands, additional.orderedLinkOperands);
    // Dependency link contributions follow the application's own, in the
    // composed dependents-before-dependencies order, so a dependent's
    // libraries may resolve symbols from the packages it depends on.
    for (const NativeDependencyGroup &group : additional.dependencyGroups) {
      append(inputs.orderedLinkOperands, group.linkOperands);
    }
  }
  append(inputs.linkerArguments, additional.linkerArguments);
  append(inputs.trailingArguments, additional.trailingArguments);
  // The runtime is the last link input, after forwarded arguments too, so
  // native objects, libraries and forwarded sources may call or replace its
  // definitions under order-sensitive linkers exactly as under ld64.
  inputs.finalLibraryFiles.push_back(toolchain.runtimeLibrary);
  return inputs;
}

std::filesystem::path
nativeObjectPath(const std::filesystem::path &generatedSource,
                 const std::filesystem::path &nativeSource, std::size_t index) {
#if defined(_WIN32)
  constexpr std::string_view extension = ".obj";
#else
  constexpr std::string_view extension = ".o";
#endif
  const std::string generatedStem = generatedSource.stem().empty()
                                        ? "generated"
                                        : generatedSource.stem().string();
  const std::string nativeStem =
      nativeSource.stem().empty() ? "source" : nativeSource.stem().string();
  return generatedSource.parent_path() /
         (generatedStem + ".native-" + std::to_string(index) + "-" +
          nativeStem + std::string(extension));
}

std::optional<BuildRuntimeProvenance> captureBuildRuntimeProvenance(
    const ToolchainLayout &toolchain,
    const std::vector<std::filesystem::path> &dependencies,
    bool requireRuntimeHeaders, std::string &errorMessage) {
  BuildRuntimeProvenance provenance;
  const std::filesystem::path runtimeRoot =
      normalizedAbsolute(toolchain.runtimeInclude / "gti");
  std::vector<std::string> seen;
  for (const std::filesystem::path &dependency : dependencies) {
    const std::filesystem::path canonical = normalizedAbsolute(dependency);
    BuildRuntimeHeaderKind kind;
    std::filesystem::path relative;
    if (pathIsWithin(runtimeRoot, canonical)) {
      kind = BuildRuntimeHeaderKind::Runtime;
      relative = std::filesystem::path("gti") /
                 canonical.lexically_relative(runtimeRoot);
    } else {
      continue;
    }
    const std::string key = canonical.generic_string();
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
      continue;
    }
    seen.push_back(key);
    std::optional<BuildFileProvenance> material =
        captureFileProvenance(canonical, errorMessage);
    if (!material) {
      return std::nullopt;
    }
    provenance.headers.push_back({.kind = kind,
                                  .logicalIdentity = relative.generic_string(),
                                  .material = std::move(*material)});
  }
  std::sort(provenance.headers.begin(), provenance.headers.end(),
            [](const BuildRuntimeHeaderProvenance &left,
               const BuildRuntimeHeaderProvenance &right) {
              if (left.kind != right.kind) {
                return left.kind < right.kind;
              }
              return left.logicalIdentity < right.logicalIdentity;
            });
  if (requireRuntimeHeaders &&
      std::none_of(provenance.headers.begin(), provenance.headers.end(),
                   [](const BuildRuntimeHeaderProvenance &header) {
                     return header.kind == BuildRuntimeHeaderKind::Runtime;
                   })) {
    errorMessage = "native dependency report contains no used GTI runtime "
                   "headers";
    return std::nullopt;
  }
  std::optional<BuildFileProvenance> archive =
      captureFileProvenance(toolchain.runtimeLibrary, errorMessage);
  if (!archive) {
    return std::nullopt;
  }
  provenance.archive = std::move(*archive);

  IdentityBuilder materialsIdentity;
  materialsIdentity.add("runtime.headers",
                        static_cast<std::uint64_t>(provenance.headers.size()));
  for (const BuildRuntimeHeaderProvenance &header : provenance.headers) {
    materialsIdentity.add("runtime.kind",
                          static_cast<std::uint64_t>(header.kind));
    materialsIdentity.add("runtime.logical", header.logicalIdentity);
    materialsIdentity.add("runtime.bytes",
                          static_cast<std::uint64_t>(header.material.bytes));
    materialsIdentity.add("runtime.sha256", header.material.sha256);
  }
  materialsIdentity.add("runtime.archive.bytes",
                        static_cast<std::uint64_t>(provenance.archive.bytes));
  materialsIdentity.add("runtime.archive.sha256", provenance.archive.sha256);
  provenance.materialsSha256 = materialsIdentity.finish();
  return provenance;
}

} // namespace

std::string_view compilerSourceStateName(CompilerSourceState state) {
  switch (state) {
  case CompilerSourceState::Clean:
    return "clean";
  case CompilerSourceState::Dirty:
    return "dirty";
  case CompilerSourceState::Unavailable:
    return "unavailable";
  }
  return "unavailable";
}

CompilerBuildIdentity currentCompilerBuildIdentity() {
  const std::string_view state = GTI_COMPILER_SOURCE_STATE;
  const std::string_view commit = GTI_COMPILER_SOURCE_COMMIT;
  if (commit.size() != 40) {
    return {};
  }
  if (state == "clean") {
    return {.state = CompilerSourceState::Clean, .commit = std::string(commit)};
  }
  if (state == "dirty") {
    return {.state = CompilerSourceState::Dirty, .commit = std::string(commit)};
  }
  return {};
}

std::string_view buildRuntimeHeaderKindName(BuildRuntimeHeaderKind kind) {
  switch (kind) {
  case BuildRuntimeHeaderKind::Runtime:
    return "runtime";
  }
  return "runtime";
}

std::optional<std::vector<std::filesystem::path>>
parseNativeDependencyFile(std::string_view contents,
                          std::string &errorMessage) {
  std::vector<std::filesystem::path> dependencies;
  std::string token;
  bool sawSeparator = false;
  bool tokenEndedRule = false;

  const auto finishToken = [&]() -> bool {
    if (token.empty()) {
      tokenEndedRule = false;
      return true;
    }
    if (tokenEndedRule) {
      // A token ending in an unescaped colon after the rule separator would
      // be an additional make rule (for example -MP phony targets). The
      // driver never requests those, so refuse rather than guess.
      errorMessage = "dependency report contains an unexpected second rule";
      return false;
    }
    if (sawSeparator) {
      dependencies.emplace_back(token);
    }
    // Tokens before the separator name the rule target and carry no
    // dependency identity.
    token.clear();
    return true;
  };

  for (std::size_t index = 0; index < contents.size(); ++index) {
    const char character = contents[index];
    if (character == '\\') {
      if (index + 1 < contents.size()) {
        const char next = contents[index + 1];
        if (next == '\n') {
          ++index;
          if (!finishToken()) {
            return std::nullopt;
          }
          continue;
        }
        if (next == '\r' && index + 2 < contents.size() &&
            contents[index + 2] == '\n') {
          index += 2;
          if (!finishToken()) {
            return std::nullopt;
          }
          continue;
        }
        if (next == ' ' || next == '\t' || next == '#' || next == ':' ||
            next == '\\') {
          token.push_back(next);
          ++index;
          continue;
        }
      }
      // A lone backslash is an ordinary path character (Windows separators).
      token.push_back(character);
      continue;
    }
    if (character == '$' && index + 1 < contents.size() &&
        contents[index + 1] == '$') {
      token.push_back('$');
      ++index;
      continue;
    }
    if (character == ' ' || character == '\t' || character == '\n' ||
        character == '\r') {
      if (!finishToken()) {
        return std::nullopt;
      }
      continue;
    }
    if (character == ':' && !sawSeparator) {
      // A colon directly after a single leading letter with a path separator
      // following is a Windows drive specifier, not the rule separator.
      const bool driveColon =
          token.size() == 1 &&
          std::isalpha(static_cast<unsigned char>(token.front())) != 0 &&
          index + 1 < contents.size() &&
          (contents[index + 1] == '/' || contents[index + 1] == '\\');
      if (!driveColon) {
        token.clear();
        sawSeparator = true;
        continue;
      }
      token.push_back(character);
      continue;
    }
    if (character == ':' && sawSeparator) {
      const bool endsToken =
          index + 1 >= contents.size() || contents[index + 1] == ' ' ||
          contents[index + 1] == '\t' || contents[index + 1] == '\n' ||
          contents[index + 1] == '\r';
      const bool driveColon =
          token.size() == 1 &&
          std::isalpha(static_cast<unsigned char>(token.front())) != 0 &&
          !endsToken &&
          (contents[index + 1] == '/' || contents[index + 1] == '\\');
      if (driveColon) {
        token.push_back(character);
        continue;
      }
      token.push_back(character);
      if (endsToken) {
        token.pop_back();
        tokenEndedRule = true;
      }
      continue;
    }
    token.push_back(character);
  }
  if (!finishToken()) {
    return std::nullopt;
  }
  if (!sawSeparator) {
    errorMessage = "dependency report has no rule separator";
    return std::nullopt;
  }
  return dependencies;
}

namespace {
// Classifies the link input that starts at the stream's position.
NativeLinkInputClass classifyLinkInputHeader(std::istream &input) {
  std::array<unsigned char, 20> header{};
  input.read(reinterpret_cast<char *>(header.data()),
             static_cast<std::streamsize>(header.size()));
  const std::size_t available = static_cast<std::size_t>(input.gcount());

  const auto startsWith = [&](std::string_view magic) {
    if (available < magic.size()) {
      return false;
    }
    for (std::size_t index = 0; index < magic.size(); ++index) {
      if (header[index] != static_cast<unsigned char>(magic[index])) {
        return false;
      }
    }
    return true;
  };
  if (startsWith("!<arch>\n")) {
    return NativeLinkInputClass::StaticArchive;
  }
  if (startsWith("!<thin>\n")) {
    return NativeLinkInputClass::RequiresDependencyDiscovery;
  }

  const auto read32 = [&](std::size_t offset, bool littleEndian) {
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < 4; ++index) {
      const std::size_t position =
          littleEndian ? offset + 3 - index : offset + index;
      value = (value << 8U) | header[position];
    }
    return value;
  };
  if (available >= 18 && header[0] == 0x7fU && header[1] == 'E' &&
      header[2] == 'L' && header[3] == 'F') {
    const bool bigEndian = header[5] == 2;
    const std::uint16_t type =
        bigEndian ? static_cast<std::uint16_t>((header[16] << 8U) | header[17])
                  : static_cast<std::uint16_t>(header[16] | (header[17] << 8U));
    constexpr std::uint16_t elfRelocatable = 1;
    return type == elfRelocatable
               ? NativeLinkInputClass::RelocatableObject
               : NativeLinkInputClass::RequiresDependencyDiscovery;
  }
  if (available >= 16) {
    constexpr std::uint32_t machO32 = 0xfeedfaceU;
    constexpr std::uint32_t machO64 = 0xfeedfacfU;
    constexpr std::uint32_t machObjectFile = 1;
    for (const bool littleEndian : {true, false}) {
      const std::uint32_t magic = read32(0, littleEndian);
      if (magic == machO32 || magic == machO64) {
        return read32(12, littleEndian) == machObjectFile
                   ? NativeLinkInputClass::RelocatableObject
                   : NativeLinkInputClass::RequiresDependencyDiscovery;
      }
    }
  }
  // Text linker scripts, nested universal files, import libraries, and every
  // unrecognized format may reference inputs beyond their own bytes.
  return NativeLinkInputClass::RequiresDependencyDiscovery;
}
} // namespace

NativeLinkInputClass
classifyNativeLinkInput(const std::filesystem::path &path) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) || error) {
    return NativeLinkInputClass::Unreadable;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return NativeLinkInputClass::Unreadable;
  }
  const auto read32 = [&]() -> std::optional<std::uint32_t> {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
      const int byte = input.get();
      if (byte == std::char_traits<char>::eof())
        return std::nullopt;
      value = (value << 8U) | static_cast<std::uint32_t>(byte);
    }
    return value;
  };
  // A universal file holds one input for each architecture. It is complete
  // when every one of them is.
  constexpr std::uint32_t universal = 0xcafebabeU;
  constexpr std::uint32_t maximumArchitectures = 16;
  if (read32() == universal) {
    const auto count = read32();
    if (!count || *count == 0 || *count > maximumArchitectures)
      return NativeLinkInputClass::RequiresDependencyDiscovery;
    auto result = NativeLinkInputClass::RequiresDependencyDiscovery;
    for (std::uint32_t index = 0; index < *count; ++index) {
      // Each row is the CPU type, subtype, offset, size and alignment.
      constexpr std::uint32_t rowBytes = 20;
      input.seekg(8 + index * rowBytes + 8);
      const auto offset = read32();
      if (!offset)
        return NativeLinkInputClass::RequiresDependencyDiscovery;
      input.seekg(*offset);
      result = classifyLinkInputHeader(input);
      if (!input || (result != NativeLinkInputClass::StaticArchive &&
                     result != NativeLinkInputClass::RelocatableObject))
        return NativeLinkInputClass::RequiresDependencyDiscovery;
    }
    return result;
  }
  input.clear();
  input.seekg(0);
  return classifyLinkInputHeader(input);
}

namespace {

// The file names a linker considers for `-l<name>`, in the order it prefers
// them inside one directory. Only these spellings are modeled; anything else
// that could plausibly answer the name makes resolution ambiguous.
std::vector<std::string> nativeLibraryFileNames(std::string_view name) {
  const std::string owned(name);
#if defined(_WIN32)
  return {owned + ".lib", "lib" + owned + ".a", "lib" + owned + ".dll.a"};
#elif defined(__APPLE__)
  return {"lib" + owned + ".dylib", "lib" + owned + ".tbd",
          "lib" + owned + ".a"};
#else
  return {"lib" + owned + ".so", "lib" + owned + ".a"};
#endif
}

// Deliberately wider than the modeled candidate set: a spelling this driver
// does not model must make resolution ambiguous, never invisible.
bool namesNativeLibraryCandidate(std::string_view fileName,
                                 std::string_view library) {
  const std::string prefix = "lib" + std::string(library) + ".";
  if (fileName.size() > prefix.size() &&
      fileName.substr(0, prefix.size()) == prefix) {
    return true;
  }
#if defined(_WIN32)
  const std::string bare = std::string(library) + ".";
  if (fileName.size() > bare.size() &&
      fileName.substr(0, bare.size()) == bare) {
    return true;
  }
#endif
  return false;
}

} // namespace

NativeLibraryResolution resolveNativeLibraryName(
    std::string_view name,
    const std::vector<std::filesystem::path> &searchDirectories) {
  NativeLibraryResolution resolution;
  if (name.empty() || name.front() == ':' ||
      name.find('/') != std::string_view::npos ||
      name.find('\\') != std::string_view::npos) {
    resolution.status = NativeLibraryResolutionStatus::UnsupportedSpelling;
    return resolution;
  }
  const std::vector<std::string> candidates = nativeLibraryFileNames(name);
  for (const std::filesystem::path &directory : searchDirectories) {
    std::error_code error;
    BuildInputs::note(directory);
    std::filesystem::directory_iterator entry(directory, error);
    const std::filesystem::directory_iterator end;
    if (error) {
      resolution.status = NativeLibraryResolutionStatus::DirectoryUnreadable;
      resolution.directory = directory;
      return resolution;
    }
    std::vector<std::filesystem::path> matches;
    bool unmodelledCandidate = false;
    while (entry != end) {
      const std::filesystem::path candidate = entry->path();
      const std::string fileName = candidate.filename().string();
      if (namesNativeLibraryCandidate(fileName, name)) {
        if (std::find(candidates.begin(), candidates.end(), fileName) ==
            candidates.end()) {
          unmodelledCandidate = true;
        } else {
          matches.push_back(candidate);
        }
      }
      entry.increment(error);
      if (error) {
        resolution.status = NativeLibraryResolutionStatus::DirectoryUnreadable;
        resolution.directory = directory;
        return resolution;
      }
    }
    if (unmodelledCandidate || matches.size() > 1) {
      resolution.status = NativeLibraryResolutionStatus::Ambiguous;
      resolution.directory = directory;
      return resolution;
    }
    if (matches.size() == 1) {
      std::error_code fileError;
      if (!std::filesystem::is_regular_file(matches.front(), fileError) ||
          fileError) {
        resolution.status = NativeLibraryResolutionStatus::Ambiguous;
        resolution.directory = directory;
        return resolution;
      }
      resolution.status = NativeLibraryResolutionStatus::Resolved;
      resolution.file = matches.front();
      resolution.directory = directory;
      return resolution;
    }
  }
  resolution.status = NativeLibraryResolutionStatus::Unresolved;
  return resolution;
}

bool containsTimeSensitivePreprocessorUse(std::string_view text) {
  return text.find("__DATE__") != std::string_view::npos ||
         text.find("__TIME__") != std::string_view::npos ||
         text.find("__TIMESTAMP__") != std::string_view::npos;
}

namespace {
std::optional<NativeInstrumentationPlan>
resolveLlvmNativeRuntimeImpl(const std::string &compiler,
                             const LlvmBackendIdentity &backend,
                             LlvmInstrumentationMode mode, std::string &error) {
  NativeInstrumentationPlan plan;
  try {
    plan.mode = llvmInstrumentationModeName(mode);
  } catch (const std::invalid_argument &failure) {
    error = failure.what();
    return std::nullopt;
  }
  if (mode == LlvmInstrumentationMode::None)
    return plan;
  const auto fail =
      [&](std::string detail) -> std::optional<NativeInstrumentationPlan> {
    error = std::move(detail);
    return std::nullopt;
  };
  const auto configured = [](const char *name) {
    const char *value = std::getenv(name);
    return value && *value;
  };
  if (hasDependencyInjectingNativeEnvironment() ||
      configured("CCC_OVERRIDE_OPTIONS") ||
      configured("MACOSX_DEPLOYMENT_TARGET") ||
      configured("IPHONEOS_DEPLOYMENT_TARGET") || configured("LD_PRELOAD") ||
      configured("LD_AUDIT") || configured("DYLD_INSERT_LIBRARIES") ||
      configured("DYLD_IMAGE_SUFFIX") || configured("DYLD_ROOT_PATH") ||
      configured("DYLD_VERSIONED_LIBRARY_PATH") ||
      configured("DYLD_VERSIONED_FRAMEWORK_PATH"))
    return fail(
        "LLVM instrumentation requires an identifiable implicit host "
        "toolchain without native search, deployment or loader overrides");
  if (backend.llvmVersion.empty() || backend.triple.empty())
    return fail("LLVM instrumentation requires the producer's actual toolchain "
                "identity");
  const auto executable = resolveExecutableForIdentity(compiler);
  if (!executable)
    return fail("cannot resolve the selected instrumentation compiler");
  plan.compilerCommand = compiler;
  plan.compilerExecutable = std::filesystem::weakly_canonical(*executable);
  plan.llvmVersion = backend.llvmVersion;
  const auto probe =
      [&](std::vector<std::string> arguments,
          std::chrono::milliseconds timeout =
              std::chrono::milliseconds(30000)) -> std::optional<std::string> {
    const auto result = invokeProcess(
        arguments, {.captureSuccessfulOutput = true,
                    .description = "LLVM native runtime identity probe",
                    .timeout = timeout,
                    .isolateProcessGroup = true});
    if (!result.succeeded() || result.output.size() > 1024 * 1024) {
      error = "selected Clang could not establish a bounded native runtime "
              "identity";
      return std::nullopt;
    }
    return result.output;
  };
  const auto trim = [](std::string text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
      return std::string{};
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
  };
  const auto version = probe({compiler, "--version"});
  if (!version)
    return std::nullopt;
  const auto firstLine = version->substr(0, version->find('\n'));
  const auto marker = firstLine.find("clang version ");
  if (marker == std::string::npos || firstLine.starts_with("Apple clang"))
    return fail(
        "LLVM instrumentation requires matching upstream Clang compiler-rt; "
        "the selected native compiler is not an identified upstream Clang");
  const auto versionBegin = marker + std::string_view("clang version ").size();
  plan.compilerVersion = firstLine.substr(
      versionBegin,
      firstLine.find_first_of(" \t", versionBegin) - versionBegin);
  if (plan.compilerVersion != backend.llvmVersion)
    return fail("selected Clang version " + plan.compilerVersion +
                " does not match backend LLVM " + backend.llvmVersion);
  std::vector<std::string> prefix{compiler, "--no-default-config"};
  std::istringstream versionLines(*version);
  std::string line;
  while (std::getline(versionLines, line)) {
    constexpr std::string_view label = "Configuration file: ";
    if (!line.starts_with(label))
      continue;
    const auto path =
        std::filesystem::weakly_canonical(trim(line.substr(label.size())));
    if (!std::filesystem::is_regular_file(path) ||
        !plan.configurationFiles.empty())
      return fail(
          "cannot identify one flat selected Clang default configuration");
    BuildInputs::note(path);
    std::ifstream input(path);
    std::string contents{std::istreambuf_iterator<char>(input), {}};
    if (!input || contents.size() > 65536)
      return fail("cannot read the selected Clang default configuration");
    std::istringstream configuration(contents);
    std::string token;
    while (configuration >> std::quoted(token)) {
      if (token.starts_with('#')) {
        std::getline(configuration, line);
        continue;
      }
      if (token.starts_with('@') || token == "--config" ||
          token.starts_with("--config=") || token == "-resource-dir" ||
          token.starts_with("-resource-dir=") ||
          token.find('\\') != std::string::npos ||
          token.find('\'') != std::string::npos)
        return fail(
            "nested or redirected Clang configuration needs exact input "
            "discovery before instrumentation can be selected");
    }
    plan.configurationFiles.push_back(path);
    prefix.push_back("--config=" + path.string());
  }
  const auto query = [&](std::string option) {
    auto command = prefix;
    command.push_back(std::move(option));
    return probe(std::move(command));
  };
  const auto resource = query("--print-resource-dir");
  const auto runtime = query("--print-runtime-dir");
  const auto triple = query("-dumpmachine");
  if (!resource || !runtime || !triple)
    return std::nullopt;
  const auto nativeTarget = parseTargetTriple(trim(*triple));
  const auto producerTarget = parseTargetTriple(backend.triple);
  if (!nativeTarget || !producerTarget ||
      nativeTarget->os != producerTarget->os ||
      nativeTarget->arch != producerTarget->arch ||
      nativeTarget->dataLayout != producerTarget->dataLayout ||
      !((producerTarget->os == "macos" && producerTarget->arch == "arm64") ||
        (producerTarget->os == "linux" && producerTarget->arch == "x86_64")))
    return fail("selected Clang runtime target does not match the supported "
                "LLVM host ABI");
  plan.resourceDirectory = std::filesystem::weakly_canonical(trim(*resource));
  plan.runtimeDirectory = std::filesystem::weakly_canonical(trim(*runtime));
  const auto below = [](const std::filesystem::path &root,
                        const std::filesystem::path &path) {
    const auto relative = path.lexically_relative(root);
    return !relative.empty() && !relative.is_absolute() &&
           *relative.begin() != "..";
  };
  if (!std::filesystem::is_directory(plan.resourceDirectory) ||
      (producerTarget->os == "macos" &&
       !std::filesystem::is_directory(plan.runtimeDirectory)) ||
      !below(plan.resourceDirectory, plan.runtimeDirectory))
    return fail("selected compiler-rt directory is unavailable or outside "
                "Clang's resource root");
  plan.compileArguments.assign(prefix.begin() + 1, prefix.end());
  plan.linkArguments = plan.compileArguments;
  std::string compileMode;
  std::string linkMode;
  switch (mode) {
  case LlvmInstrumentationMode::None:
    break;
  case LlvmInstrumentationMode::Address:
    compileMode = linkMode = "address";
    break;
  case LlvmInstrumentationMode::UndefinedMemory:
    compileMode = "null,alignment";
    linkMode = "undefined";
    break;
  case LlvmInstrumentationMode::AddressAndUndefinedMemory:
    compileMode = "address,null,alignment";
    linkMode = "address,undefined";
    break;
  case LlvmInstrumentationMode::Thread:
    compileMode = linkMode = "thread";
    break;
  }
  for (auto *arguments : {&plan.compileArguments, &plan.linkArguments}) {
    arguments->emplace_back("-fno-sanitize=all");
    arguments->emplace_back("-fno-sanitize-recover=all");
    arguments->emplace_back("-fno-sanitize-trap=all");
  }
  plan.compileArguments.push_back("-fsanitize=" + compileMode);
  plan.compileArguments.emplace_back("-fno-sanitize-ignorelist");
  plan.linkArguments.push_back("-fsanitize=" + linkMode);
  if (producerTarget->os == "macos") {
    append(plan.linkArguments,
           std::vector<std::string>{"-Xlinker", "-rpath", "-Xlinker",
                                    plan.runtimeDirectory.string()});
  }
  if (mode == LlvmInstrumentationMode::Address ||
      mode == LlvmInstrumentationMode::AddressAndUndefinedMemory)
    plan.compileArguments.emplace_back("-fno-sanitize-address-use-after-scope");
  if (mode == LlvmInstrumentationMode::Thread) {
    plan.compileArguments.emplace_back("-fPIE");
    plan.linkArguments.push_back(producerTarget->os == "macos" ? "-Wl,-pie"
                                                               : "-pie");
  }
  struct ProbeDirectory {
    std::filesystem::path path;
    ~ProbeDirectory() {
      std::error_code ignored;
      if (!path.empty())
        std::filesystem::remove_all(path, ignored);
    }
  } temporary;
  const auto directory = stagedArtifactPath(
      std::filesystem::temp_directory_path() / "gti-native-runtime-probe");
  if (!std::filesystem::create_directory(directory))
    return fail("cannot create isolated native runtime probe directory");
  temporary.path = directory;
  const auto source = directory / "probe.c";
  const auto object = directory / "probe.o";
  const auto output = directory / "probe";
  std::string program;
  std::vector<std::string> hooks;
  if (mode == LlvmInstrumentationMode::Address ||
      mode == LlvmInstrumentationMode::AddressAndUndefinedMemory) {
    program += "extern void __asan_init(void);\n";
    hooks.emplace_back("__asan_init");
  }
  if (mode == LlvmInstrumentationMode::UndefinedMemory ||
      mode == LlvmInstrumentationMode::AddressAndUndefinedMemory) {
    program += "extern void __ubsan_handle_type_mismatch_v1_abort(void*, "
               "unsigned long);\n";
    hooks.emplace_back("__ubsan_handle_type_mismatch_v1_abort");
  }
  if (mode == LlvmInstrumentationMode::Thread) {
    program += "extern void __tsan_init(void);\n";
    hooks.emplace_back("__tsan_init");
  }
  for (std::size_t index = 0; index < hooks.size(); ++index) {
    const auto parameters =
        hooks[index] == "__ubsan_handle_type_mismatch_v1_abort"
            ? "void*, unsigned long"
            : "void";
    program += "void (*volatile hook" + std::to_string(index) + ")(" +
               parameters + ") = &" + hooks[index] + ";\n";
  }
  program += "int main(void) { return ";
  for (std::size_t index = 0; index < hooks.size(); ++index)
    program +=
        (index ? " || " : "") + std::string("!hook") + std::to_string(index);
  program += "; }\n";
  {
    std::ofstream file(source);
    file << program;
    if (!file)
      return fail("cannot stage native runtime probe");
  }
  std::vector<std::string> compile{compiler};
  append(compile, plan.compileArguments);
  append(compile,
         std::vector<std::string>{"-x", "c", "-std=c17", "-c", source.string(),
                                  "-o", object.string()});
  auto compileTraceCommand = compile;
  compileTraceCommand.emplace_back("-###");
  const auto compileTrace = probe(compileTraceCommand);
  if (!compileTrace || !probe(compile, std::chrono::milliseconds(60000)))
    return std::nullopt;
  std::vector<std::string> link{compiler};
  append(link, plan.linkArguments);
  append(link,
         std::vector<std::string>{object.string(), "-o", output.string()});
  auto traceCommand = link;
  traceCommand.emplace_back("-###");
  const auto trace = probe(traceCommand);
  if (!trace)
    return std::nullopt;
  const auto quotedCommands = [&](const std::string &text) {
    std::vector<std::vector<std::string>> commands;
    std::istringstream lines(text);
    std::string row;
    while (std::getline(lines, row)) {
      row = trim(std::move(row));
      if (row.empty() || row.front() != '"')
        continue;
      std::istringstream input(row);
      std::vector<std::string> arguments;
      while (input >> std::ws && !input.eof()) {
        std::string argument;
        if (input.peek() != '"' || !(input >> std::quoted(argument)))
          return std::vector<std::vector<std::string>>{};
        arguments.push_back(std::move(argument));
      }
      if (!arguments.empty())
        commands.push_back(std::move(arguments));
    }
    return commands;
  };
  const auto compilers = quotedCommands(*compileTrace);
  const auto linkers = quotedCommands(*trace);
  if (compilers.size() != 1 || linkers.size() != 1 ||
      std::find(compilers.front().begin(), compilers.front().end(), "-cc1") ==
          compilers.front().end())
    return fail(
        "cannot establish exact Clang frontend and linker command identity");
  plan.linkTrace = linkers.front();
  if (producerTarget->os == "linux") {
    // Some distribution Clang drivers report a nonexistent per-target runtime
    // directory while selecting the installed compiler-rt layout at link time.
    // The driver's concrete link plan, not a guessed directory name, owns that
    // choice. Retain one exact resource-contained root for hashing and checks.
    std::set<std::filesystem::path> selectedRuntimeRoots;
    const auto resourceLibraries = plan.resourceDirectory / "lib";
    for (const auto &argument : plan.linkTrace) {
      const std::filesystem::path path(argument);
      if (!path.is_absolute() || !std::filesystem::is_regular_file(path))
        continue;
      const auto canonical = std::filesystem::weakly_canonical(path);
      if (below(resourceLibraries, path)) {
        if (!below(resourceLibraries, canonical))
          return fail(
              "selected compiler-rt link escapes Clang's resource root");
        selectedRuntimeRoots.insert(canonical.parent_path());
      }
    }
    if (selectedRuntimeRoots.size() != 1)
      return fail("Clang's native link plan requires one exact installed "
                  "compiler-rt directory");
    plan.runtimeDirectory = *selectedRuntimeRoots.begin();
  }
  const auto frontend =
      std::filesystem::weakly_canonical(compilers.front().front());
  if (!std::filesystem::equivalent(plan.compilerExecutable, frontend))
    return fail("opaque Clang launchers require explicit transitive toolchain "
                "provenance");
  if (producerTarget->os == "macos") {
    const auto first =
        std::find(plan.linkTrace.begin(), plan.linkTrace.end(), "-rpath");
    if (first == plan.linkTrace.end() ||
        std::next(first) == plan.linkTrace.end() ||
        std::filesystem::weakly_canonical(*std::next(first)) !=
            plan.runtimeDirectory)
      return fail("native runtime loader policy does not prioritize the "
                  "identified compiler-rt root");
  }
  std::set<std::filesystem::path> files{plan.compilerExecutable};
  files.insert(std::filesystem::weakly_canonical(compilers.front().front()));
  // Frontend resource files (for example an explicitly selected forced include)
  // can change native instrumentation without changing preprocessed user code.
  for (const auto &argument : compilers.front()) {
    std::filesystem::path path(argument);
    if (!path.is_absolute()) {
      const auto equals = argument.find('=');
      if (equals == std::string::npos)
        continue;
      path = argument.substr(equals + 1);
    }
    if (!path.is_absolute() || !std::filesystem::is_regular_file(path))
      continue;
    const auto canonical = std::filesystem::weakly_canonical(path);
    if (!below(std::filesystem::weakly_canonical(directory), canonical))
      files.insert(canonical);
  }
  for (auto &argument : plan.linkTrace) {
    if (argument == object.string()) {
      argument = "<native-runtime-probe-object>";
      continue;
    }
    if (argument == output.string()) {
      argument = "<native-runtime-probe-output>";
      continue;
    }
    const std::filesystem::path path(argument);
    if (!path.is_absolute() || !std::filesystem::is_regular_file(path))
      continue;
    const auto canonical = std::filesystem::weakly_canonical(path);
    const std::filesystem::path reportedRuntime(trim(*runtime));
    if ((below(reportedRuntime, path) || below(plan.runtimeDirectory, path)) &&
        !below(plan.runtimeDirectory, canonical))
      return fail(
          "selected compiler-rt link escapes Clang's identified runtime root");
    files.insert(canonical);
    if (below(plan.runtimeDirectory, canonical))
      plan.runtimeFiles.push_back(canonical);
  }
  if (plan.runtimeFiles.empty())
    return fail("Clang's native link plan did not select concrete matching "
                "compiler-rt files");
  for (std::size_t index = 0; index + 1 < plan.linkTrace.size(); ++index) {
    if (plan.linkTrace[index] == "-syslibroot" ||
        plan.linkTrace[index] == "--sysroot") {
      const auto sdk =
          std::filesystem::weakly_canonical(plan.linkTrace[index + 1]);
      if (!std::filesystem::is_directory(sdk / "usr/lib") ||
          !std::filesystem::is_regular_file(sdk / "SDKSettings.json"))
        return fail(
            "selected native SDK library/settings identity is unavailable");
      plan.sdkDirectories.push_back(sdk);
    }
  }
  // Ask the actual linker for its selected file closure, including SDK tbd
  // reexports. Unselected SDK directory aliases cannot affect this link.
  auto tracedLink = link;
  tracedLink.emplace_back("-Wl,-t");
  const auto loaded = probe(tracedLink, std::chrono::milliseconds(60000));
  if (loaded && producerTarget->os == "macos") {
    // Clang also supplies @executable_path. An unrelated library beside the
    // probe must not shadow the identified matching runtime directory.
    for (const auto &file : plan.runtimeFiles) {
      if (file.extension() != ".dylib")
        continue;
      std::ofstream shadow(directory / file.filename());
      shadow << "unrelated compiler-rt shadow must not load\n";
      if (!shadow)
        return fail("cannot establish isolated native runtime loader control");
    }
  }
  if (!loaded || !probe({output.string()}))
    return fail(
        "matching compiler-rt could not link and start on the selected host; "
        "no instrumentation profile was admitted");
  std::istringstream loadedFiles(*loaded);
  const auto probeRoot = std::filesystem::weakly_canonical(directory);
  while (std::getline(loadedFiles, line)) {
    line = trim(std::move(line));
    if (line.empty() || !std::filesystem::path(line).is_absolute())
      continue;
    std::filesystem::path path(line);
    if (!std::filesystem::is_regular_file(path) && line.ends_with(')')) {
      auto member = line.rfind('(');
      while (member != std::string::npos) {
        const std::filesystem::path archive(line.substr(0, member));
        if (std::filesystem::is_regular_file(archive)) {
          path = archive;
          break;
        }
        member = member == 0 ? std::string::npos : line.rfind('(', member - 1);
      }
    }
    if (!std::filesystem::is_regular_file(path))
      return fail(
          "cannot establish an exact native linker input from its file trace");
    const auto canonical = std::filesystem::weakly_canonical(path);
    if (below(probeRoot, canonical))
      continue;
    const std::filesystem::path reportedRuntime(trim(*runtime));
    if ((below(reportedRuntime, path) || below(plan.runtimeDirectory, path)) &&
        !below(plan.runtimeDirectory, canonical))
      return fail(
          "selected compiler-rt link escapes Clang's identified runtime root");
    for (std::size_t index = 0; index + 1 < plan.linkTrace.size(); ++index) {
      if (plan.linkTrace[index] != "-syslibroot" &&
          plan.linkTrace[index] != "--sysroot")
        continue;
      const std::filesystem::path reportedSdk(plan.linkTrace[index + 1]);
      const auto sdk = std::filesystem::weakly_canonical(reportedSdk);
      if ((below(reportedSdk, path) || below(sdk, path)) &&
          !below(sdk, canonical))
        return fail("selected native SDK library alias escapes its identified "
                    "SDK root");
    }
    files.insert(canonical);
    if (below(plan.runtimeDirectory, canonical))
      plan.runtimeFiles.push_back(canonical);
  }
  plan.implementationFiles.assign(files.begin(), files.end());
  std::sort(plan.runtimeFiles.begin(), plan.runtimeFiles.end());
  plan.runtimeFiles.erase(
      std::unique(plan.runtimeFiles.begin(), plan.runtimeFiles.end()),
      plan.runtimeFiles.end());
  IdentityBuilder identity;
  identity.add("schema", "gti-native-instrumentation-v1");
  identity.add("mode", plan.mode);
  identity.add("llvm.version", backend.llvmVersion);
  identity.add("target", backend.triple);
  identity.add("compiler.command", compiler);
  identity.add("compiler.version", *version);
  identity.add("resource", plan.resourceDirectory.generic_string());
  identity.add("runtime", plan.runtimeDirectory.generic_string());
  for (const auto &path : plan.configurationFiles)
    if (!addFileIdentity(identity, "configuration", path, true, error))
      return std::nullopt;
  for (const auto &path : plan.implementationFiles)
    if (!addFileIdentity(identity, "implementation", path, true, error))
      return std::nullopt;
  for (const auto &sdk : plan.sdkDirectories)
    if (!addFileIdentity(identity, "sdk.settings", sdk / "SDKSettings.json",
                         true, error))
      return std::nullopt;
  for (const auto &argument : plan.compileArguments)
    identity.add("compile.argument", argument);
  for (const auto &argument : plan.linkArguments)
    identity.add("link.argument", argument);
  for (const auto &argument : plan.linkTrace)
    identity.add("resolved.link.argument", argument);
  plan.identity = identity.finish();
  return plan;
}

} // namespace

std::optional<NativeInstrumentationPlan>
resolveLlvmNativeRuntime(const std::string &compiler,
                         const LlvmBackendIdentity &backend,
                         LlvmInstrumentationMode mode, std::string &error) {
  try {
    return resolveLlvmNativeRuntimeImpl(compiler, backend, mode, error);
  } catch (const std::exception &failure) {
    error = "cannot inspect selected Clang runtime resources: " +
            std::string(failure.what());
    return std::nullopt;
  }
}

ExecutableBuildRequest::ExecutableBuildRequest(
    CompilationRequest compilation, ToolchainLayout toolchain,
    std::filesystem::path generatedSource, std::filesystem::path output,
    std::string nativeCompiler, NativeInputs nativeInputs,
    bool keepGeneratedSource, bool createParentDirectories,
    bool captureSuccessfulNativeOutput,
    std::optional<ManagedOutputPolicy> managedOutput,
    std::optional<std::string> cCompiler, std::optional<BuildCachePolicy> cache,
    std::optional<BuildReportRequest> buildReport,
    std::optional<CompiledLibraryTarget> compiledLibrary,
    std::optional<CompiledLibraryImport> compiledImport,
    std::vector<CompiledLibraryImport> compiledImports, unsigned nativeJobs)
    : compilationRequest(compiledLibrary ? compilation
                                         : compilation.forExecutable()),
      toolchainLayout(std::move(toolchain)),
      generatedSourcePath(std::move(generatedSource)),
      outputPath(std::move(output)),
      compilerExecutable(std::move(nativeCompiler)),
      cCompilerExecutable(std::move(cCompiler)),
      additionalNativeInputs(std::move(nativeInputs)),
      nativeJobLimit(std::max(1u, nativeJobs)),
      retainGeneratedSource(keepGeneratedSource),
      createParents(createParentDirectories),
      captureSuccessfulOutput(captureSuccessfulNativeOutput),
      managedOutputPolicy(std::move(managedOutput)),
      buildCachePolicy(std::move(cache)),
      requestedBuildReport(std::move(buildReport)),
      libraryTarget(std::move(compiledLibrary)),
      libraryImports(normalizeCompiledLibraryImports(
          std::move(compiledImport), std::move(compiledImports))) {
  if (libraryImports.size() == 1)
    libraryImport = libraryImports.front();
}

const std::optional<CompiledLibraryImport> &
ExecutableBuildRequest::compiledImport() const {
  if (libraryImports.size() > 1)
    throw std::logic_error(
        "use compiledImports() for multiple compiled libraries");
  return libraryImport;
}

const CompilationRequest &ExecutableBuildRequest::compilation() const {
  return compilationRequest;
}

const ToolchainLayout &ExecutableBuildRequest::toolchain() const {
  return toolchainLayout;
}

const std::filesystem::path &ExecutableBuildRequest::generatedSource() const {
  return generatedSourcePath;
}

const std::filesystem::path &ExecutableBuildRequest::output() const {
  return outputPath;
}

const std::string &ExecutableBuildRequest::nativeCompiler() const {
  return compilerExecutable;
}

const std::optional<std::string> &ExecutableBuildRequest::cCompiler() const {
  return cCompilerExecutable;
}

const NativeInputs &ExecutableBuildRequest::nativeInputs() const {
  return additionalNativeInputs;
}

bool ExecutableBuildRequest::keepGeneratedSource() const {
  return retainGeneratedSource;
}

bool ExecutableBuildRequest::createParentDirectories() const {
  return createParents;
}

bool ExecutableBuildRequest::captureSuccessfulNativeOutput() const {
  return captureSuccessfulOutput;
}

const std::optional<ManagedOutputPolicy> &
ExecutableBuildRequest::managedOutput() const {
  return managedOutputPolicy;
}

const std::optional<BuildCachePolicy> &ExecutableBuildRequest::cache() const {
  return buildCachePolicy;
}

const std::optional<BuildReportRequest> &
ExecutableBuildRequest::buildReport() const {
  return requestedBuildReport;
}

namespace {
// Runs processes a few at a time, in order, while the caller goes on.
class NativeProcesses {
public:
  explicit NativeProcesses(unsigned limit) : limit_(std::max(1u, limit)) {}
  NativeProcesses(const NativeProcesses &) = delete;
  NativeProcesses &operator=(const NativeProcesses &) = delete;
  // Starts nothing more, and waits for what is running.
  ~NativeProcesses() {
    {
      const std::lock_guard lock(mutex_);
      waiting_.clear();
    }
    for (auto &worker : workers_)
      worker.join();
  }

  std::future<ProcessResult> start(std::vector<std::string> command,
                                   ProcessInvocationOptions options) {
#if defined(_WIN32)
    // Starting a process there redirects this one's own output.
    return std::async(
        std::launch::deferred,
        [command = std::move(command), options = std::move(options)]() mutable {
          return startProcess(command, std::move(options)).wait();
        });
#else
    std::packaged_task<ProcessResult()> task(
        [command = std::move(command), options = std::move(options)]() mutable {
          return startProcess(command, std::move(options)).wait();
        });
    auto result = task.get_future();
    const std::lock_guard lock(mutex_);
    waiting_.push_back(std::move(task));
    if (running_ < limit_) {
      ++running_;
      workers_.emplace_back([this] { work(); });
    }
    return result;
#endif
  }

private:
  void work() {
    for (;;) {
      std::packaged_task<ProcessResult()> task;
      {
        const std::lock_guard lock(mutex_);
        if (waiting_.empty()) {
          --running_;
          return;
        }
        task = std::move(waiting_.front());
        waiting_.pop_front();
      }
      task();
    }
  }

  const unsigned limit_;
  std::mutex mutex_;
  std::deque<std::packaged_task<ProcessResult()>> waiting_;
  unsigned running_ = 0;
  std::vector<std::thread> workers_;
};

// The logical slot remains stable across edits. Keep the exact build key in
// a private cache receipt, since it may encode checkout-specific inputs.
std::optional<TrackedOutputPlan>
trackedPlan(const ExecutableBuildRequest &request) {
  const auto &c = request.compilation();
  const auto &selection = c.generation();
  if (!selection.plan || !selection.plan->appliesOutputsTo(selection.target))
    return std::nullopt;
  IdentityBuilder slot;
  slot.add("schema", "outputs-v1");
  slot.add("package", selection.plan->packageName);
  slot.add("target", selection.target);
  slot.add("profile", selection.profile);
  slot.add("environment", c.program().environment.selected);
  slot.add("arch", c.target().arch);
  slot.add("os", c.target().os);
  slot.add("vendor", c.target().vendor);
  for (const auto &flag : c.configurationFlags())
    slot.add("flag", flag);
  const auto key = slot.finish();
  IdentityBuilder plan;
  plan.add("slot", key);
  plan.add("optimization", static_cast<std::uint64_t>(c.optimization()));
  plan.add("debug", static_cast<std::uint64_t>(c.debugInfo()));
  plan.add("limits", compileLimitsIdentity(c.compileLimits()));
  IdentityBuilder compiler;
  compiler.add("commit", GTI_COMPILER_SOURCE_COMMIT);
  compiler.add("state", GTI_COMPILER_SOURCE_STATE);
  if (request.cache())
    compiler.add("version", request.cache()->compilerIdentity);
  return TrackedOutputPlan{key, plan.finish(), compiler.finish()};
}

std::string outputReceipt(std::string_view cacheKey,
                          const TrackedOutputPublication &p) {
  IdentityBuilder id;
  id.add("build", cacheKey);
  id.add("generation", p.generation);
  id.add("binary", p.executable.digest);
  for (const auto &file : p.files) {
    id.add("path", file.name);
    id.add("owner", file.owner);
    id.add("digest", file.digest);
  }
  for (const auto &producer : p.producers) {
    id.add("owner", producer.owner);
    id.add("producer", producer.producer);
    id.add("snapshot", producer.publicSnapshot);
    for (const auto &input : producer.inputs) {
      id.add("input", input.name);
      id.add("digest", input.digest);
    }
  }
  return id.finish();
}

ExecutableBuildResult
buildResolvedExecutable(const ExecutableBuildRequest &request,
                        ProgressObserver *progress) {
  const PhaseTimeScope buildTime("gti-build-executable");
  ExecutableBuildResult result;
  const bool library = embeddingBuild(request);
  const auto outputs = trackedPlan(request);
  const auto outputRoot = request.output().parent_path();
  if (outputs && (library || request.compiledLibrary())) {
    result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
    result.driverDiagnostic =
        "gti: tracked outputs require an executable target";
    return result;
  }
  if (library && request.compilation().backend() != BackendKind::Llvm) {
    result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
    result.driverDiagnostic =
        "gti: shared-library generation requires the LLVM backend";
    return result;
  }
  result.generatedSource = request.generatedSource();
  result.nativeInstrumentation = request.nativeInputs().instrumentation;
  const auto hasObjectiveCpp = [](const auto &sources) {
    return std::any_of(sources.begin(), sources.end(), [](const auto &source) {
      return source.extension() == ".mm";
    });
  };
  if (request.compilation().target().os != "macos" &&
      (hasObjectiveCpp(request.nativeInputs().cppSources) ||
       std::any_of(request.nativeInputs().dependencyGroups.begin(),
                   request.nativeInputs().dependencyGroups.end(),
                   [&](const auto &group) {
                     return hasObjectiveCpp(group.cppSources);
                   }))) {
    result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
    result.driverDiagnostic =
        "gti: Objective-C++ '.mm' sources require a macOS target";
    return result;
  }
  if (request.buildReport()) {
    const std::filesystem::path report =
        normalizedAbsolute(request.buildReport()->output);
    const auto conflictsWith = [&](const std::filesystem::path &path) {
      return artifactPathsAlias(report, path);
    };
    if (conflictsWith(request.output()) ||
        (library && conflictsWith(embeddingHeader(request))) ||
        conflictsWith(request.generatedSource()) ||
        conflictsWith(request.buildReport()->producerExecutable)) {
      result.status = ExecutableBuildStatus::ArtifactPathConflict;
      result.driverDiagnostic =
          "gti: --build-report must not overwrite the executable, generated "
          "backend representation, or compiler executable";
      return result;
    }
  }
  const std::vector<NativeDependencyGroup> &dependencyGroups =
      request.nativeInputs().dependencyGroups;
  std::vector<std::filesystem::path> nativeObjects;
  for (std::size_t index = 0; index < request.nativeInputs().cSources.size();
       ++index) {
    nativeObjects.push_back(
        nativeObjectPath(request.generatedSource(),
                         request.nativeInputs().cSources[index], index));
  }
  const std::size_t cppObjectOffset = nativeObjects.size();
  for (std::size_t index = 0; index < request.nativeInputs().cppSources.size();
       ++index) {
    nativeObjects.push_back(nativeObjectPath(
        request.generatedSource(), request.nativeInputs().cppSources[index],
        cppObjectOffset + index));
  }
  // Dependency-group objects follow the application's own objects with one
  // continuous index, so object names stay unique and deterministic across
  // packages that reuse source stems.
  struct GroupObjectRange {
    std::size_t cBegin = 0;
    std::size_t cppBegin = 0;
  };
  std::vector<GroupObjectRange> groupObjectRanges;
  groupObjectRanges.reserve(dependencyGroups.size());
  bool groupCSources = false;
  for (const NativeDependencyGroup &group : dependencyGroups) {
    GroupObjectRange range{.cBegin = nativeObjects.size(), .cppBegin = 0};
    for (const std::filesystem::path &source : group.cSources) {
      nativeObjects.push_back(nativeObjectPath(request.generatedSource(),
                                               source, nativeObjects.size()));
      groupCSources = true;
    }
    range.cppBegin = nativeObjects.size();
    for (const std::filesystem::path &source : group.cppSources) {
      nativeObjects.push_back(nativeObjectPath(request.generatedSource(),
                                               source, nativeObjects.size()));
    }
    groupObjectRanges.push_back(range);
  }
  if ((!request.nativeInputs().cSources.empty() || groupCSources) &&
      (!request.cCompiler() || request.cCompiler()->empty())) {
    result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
    result.driverDiagnostic =
        "gti: native C sources require a selected C compiler";
    return result;
  }
  if (request.managedOutput()) {
    if (const std::optional<std::string> diagnostic = managedPathDiagnostic(
            *request.managedOutput(), request.generatedSource(), false)) {
      result.status = ExecutableBuildStatus::OutputDirectoryFailure;
      result.driverDiagnostic = diagnostic;
      return result;
    }
    if (const std::optional<std::string> diagnostic = managedPathDiagnostic(
            *request.managedOutput(), request.output(), false)) {
      result.status = ExecutableBuildStatus::OutputDirectoryFailure;
      result.driverDiagnostic = diagnostic;
      return result;
    }
    for (const std::filesystem::path &nativeObject : nativeObjects) {
      if (const std::optional<std::string> diagnostic = managedPathDiagnostic(
              *request.managedOutput(), nativeObject, false)) {
        result.status = ExecutableBuildStatus::OutputDirectoryFailure;
        result.driverDiagnostic = diagnostic;
        return result;
      }
    }
    // A managed build that keeps no C++ representation leaves none behind.
    // One that an earlier C++ build kept beside this target's intermediate no
    // longer describes the executable once another backend builds it.
    if (!request.keepGeneratedSource() &&
        request.compilation().backend() != BackendKind::Cpp) {
      std::filesystem::path retained = request.generatedSource();
      retained.replace_extension(".cpp");
      if (const std::optional<std::string> diagnostic = managedPathDiagnostic(
              *request.managedOutput(), retained, false)) {
        result.status = ExecutableBuildStatus::OutputDirectoryFailure;
        result.driverDiagnostic = diagnostic;
        return result;
      }
      std::error_code removeError;
      std::filesystem::remove(retained, removeError);
      if (removeError) {
        result.artifactWriteStatus = ArtifactWriteStatus::WriteFailure;
        result.driverDiagnostic =
            "gti: failed to remove a stale C++ representation: " +
            removeError.message();
        result.status = ExecutableBuildStatus::GeneratedArtifactFailure;
        return result;
      }
    }
  }

  const bool compiledLibrary = request.compiledLibrary().has_value();
  const bool compiledImport = !request.compiledImports().empty();
  const auto codegen = request.compilation().llvmCodegenUnits();
  if (codegen.units == 0 || codegen.units > maxLlvmCodegenUnits ||
      ((codegen.units > 1 || codegen.threads > 0) &&
       request.compilation().backend() != BackendKind::Llvm) ||
      (codegen.units > 1 && (library || compiledLibrary ||
                             request.compilation().llvmInstrumentation() !=
                                 LlvmInstrumentationMode::None))) {
    result.status = ExecutableBuildStatus::CompilationFailure;
    result.driverDiagnostic = "gti: multiple LLVM code generation units "
                              "require an uninstrumented hosted executable";
    return result;
  }

  // What the native inputs are does not depend on the sources, so it is found
  // out while they load. The first build of a project leaves the inputs' own
  // identity until it knows that the sources are there.
  NativeLinkIdentityPlan linkIdentityPlan;
  detail::NativeDependencyFingerprints fingerprints;
  std::vector<NativeObjectInput> nativeKeys;
  std::vector<NativeObjectInput> *const wantedNativeKeys =
      codegen.incremental && !request.compilation().debugInfo() &&
              !request.nativeInputs().instrumentation
          ? &nativeKeys
          : nullptr;
  std::optional<std::string> nativeIdentity;
  std::future<std::optional<std::string>> cacheBypass;
  if (request.cache())
    ProjectRecords::open(request.cache()->root);
  if (request.cache() && !compiledLibrary && !request.buildReport()) {
    const bool tracing = llvm::timeTraceProfilerEnabled();
    cacheBypass = std::async(std::launch::async, [&, tracing] {
      if (tracing)
        llvm::timeTraceProfilerInitialize(0, "gti-native-identity");
      struct FinishTrace {
        bool enabled;
        ~FinishTrace() {
          if (enabled)
            llvm::timeTraceProfilerFinishThread();
        }
      } finishTrace{tracing};
      const PhaseTimeScope identityTime("gti-build-native-identity");
      auto bypass = nativeCacheBypassDetail(request, linkIdentityPlan);
      std::error_code missing;
      if (!bypass && request.managedOutput() &&
          !request.cache()->root.empty() &&
          !hasDependencyInjectingNativeEnvironment() &&
          std::filesystem::is_directory(
              request.cache()->root / nativeDiscoveryDirectory, missing)) {
        std::string error, policyDetail;
        nativeIdentity = nativeInputsIdentity(
            fingerprints, request, *request.cache(), linkIdentityPlan, error,
            policyDetail, wantedNativeKeys);
        // The cache key asks again, and reports what is wrong.
        if (!nativeIdentity)
          nativeKeys.clear();
      }
      return bypass;
    });
  }

  std::string compiledBundle;
  std::vector<LibraryBundleMember> importedObjects;
  CompilationInputs compilationInputs;
  std::vector<CompiledScalarImport> standardImports;
  std::vector<CompiledModuleImport> moduleImports;
  if (compiledLibrary) {
    try {
      CompiledLibrarySnapshot reused;
      if (request.cache() && !regionCheckRequested()) {
        const detail::CheckedLibrary checked(request);
        if (auto found = checked.find()) {
          reused = std::move(found->bytes);
          result.compiledSourceFiles = std::move(found->sourceFiles);
          result.compiledPackageProof = std::move(found->packageProof);
        } else {
          reused = reusableCompiledScalarLibrarySnapshot(
              request.compilation(), *request.compiledLibrary(),
              request.compiledImports(), request.toolchain().runtimeLibrary,
              request.output(), &result.compiledSourceFiles,
              &result.compiledPackageProof);
          if (reused)
            checked.save({reused, result.compiledSourceFiles,
                          result.compiledPackageProof});
        }
      }
      if (reused) {
        result.status = ExecutableBuildStatus::Success;
        result.compilation.status = CompilationStatus::Success;
        result.cache.status = BuildCacheStatus::Hit;
        result.cache.entry = request.output();
        result.cache.detail =
            "compiled library source/configuration/dependency fingerprints "
            "match";
        result.compiledLibrarySnapshot = std::move(reused);
        return result;
      }
      auto built = buildCompiledScalarLibraryTarget(
          request.compilation(), *request.compiledLibrary(),
          request.toolchain().runtimeLibrary, request.compiledImports());
      result.libraryInterfaceNeedsSource = built.interfaceNeedsSource;
      result.compiledSourceFiles = std::move(built.sourceFiles);
      result.compiledPackageProof = std::move(built.packageProof);
      result.compilation = std::move(built.compilation);
      compiledBundle = std::move(built.bundle);
    } catch (const CompiledLibrarySourceConflict &conflict) {
      result.status = ExecutableBuildStatus::CompilationFailure;
      result.sourceFallbackManifest = conflict.sourceManifest;
      result.driverDiagnostic = conflict.what();
      return result;
    } catch (const std::exception &error) {
      result.status = ExecutableBuildStatus::CompilationFailure;
      result.driverDiagnostic =
          "gti: compiled library: " + std::string(error.what());
      return result;
    }
    if (!result.compilation.succeeded()) {
      if (result.compilation.backendFailureDetails)
        result.backendDiagnosticLog =
            writeDiagnosticLog(*result.compilation.backendFailureDetails);
      result.status = ExecutableBuildStatus::CompilationFailure;
      return result;
    }
    compilationInputs.sources = result.compilation.sources;
    compilationInputs.sourceValid = true;
  } else {
    try {
      const PhaseTimeScope sourceTime("gti-build-source-inputs");
      auto prepared =
          compiledImport
              ? loadProjectLibraryInputs(
                    request.compilation(), request.compiledImports(),
                    request.toolchain().runtimeLibrary, progress)
              : loadStandardLibraryInputs(
                    request.compilation(), request.toolchain().runtimeLibrary,
                    progress, request.managedOutput().has_value());
      compilationInputs = std::move(prepared.compilation);
      standardImports = std::move(prepared.imports);
      moduleImports = std::move(prepared.moduleImports);
      importedObjects = std::move(prepared.objects);
      result.cache.unusedToolchainPackage =
          std::move(prepared.unusedToolchainPackage);
    } catch (const CompiledLibrarySourceConflict &conflict) {
      result.status = ExecutableBuildStatus::CompilationFailure;
      result.sourceFallbackManifest = conflict.sourceManifest;
      result.driverDiagnostic = conflict.what();
      return result;
    } catch (const std::exception &error) {
      result.status = ExecutableBuildStatus::CompilationFailure;
      result.driverDiagnostic =
          (compiledImport ? std::string("gti: compiled library: ")
                          : std::string("gti: compiled standard library: ")) +
          error.what();
      return result;
    }
  }
  if (request.cache() && !compiledLibrary) {
    auto names = compilationInputs.sources.names();
    std::ranges::sort(names);
    std::string loaded;
    for (const auto &name : names)
      loaded.append(name).push_back('\x1e');
    BuildMemo::set("sources " + request.output().string(), std::move(loaded));
  }
  if (!compilationInputs.succeeded()) {
    result.compilation = compileToSelectedBackend(
        request.compilation(), std::move(compilationInputs), progress);
    result.status = ExecutableBuildStatus::CompilationFailure;
    return result;
  }
  if (const std::optional<std::string> diagnostic =
          loadedSourceCollisionDiagnostic(request.output(), "executable output",
                                          compilationInputs.sources)) {
    result.status = ExecutableBuildStatus::ArtifactPathConflict;
    result.driverDiagnostic = diagnostic;
    return result;
  }
  if (const std::optional<std::string> diagnostic =
          loadedSourceCollisionDiagnostic(request.generatedSource(),
                                          "backend representation output",
                                          compilationInputs.sources)) {
    result.status = ExecutableBuildStatus::ArtifactPathConflict;
    result.driverDiagnostic = diagnostic;
    return result;
  }
  if (request.compilation().debugInfo() &&
      request.compilation().target().os == "macos") {
    const std::filesystem::path symbols(request.output().string() + ".dSYM");
    if (const auto collision = debugBundleSourceCollision(
            symbols, compilationInputs.sources, request.generatedSource())) {
      result.status = ExecutableBuildStatus::ArtifactPathConflict;
      result.driverDiagnostic = "gti: " + *collision;
      return result;
    }
    if (const auto failure =
            DebugBundlePublication::validateDestination(symbols)) {
      result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
      result.driverDiagnostic =
          "gti: failed to validate debug companion: " + *failure;
      return result;
    }
  }
  std::optional<BuildProvenance> buildProvenance;
  if (request.buildReport()) {
    const auto &path = request.buildReport()->output;
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(path, ec);
    const auto reserved = [](const auto &name) {
      return std::ranges::any_of(name, [](const auto &component) {
        auto part = component.string();
        for (auto &c : part)
          if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        return part == ".gti-outputs";
      });
    };
    if (ec || reserved(path) || reserved(resolved)) {
      result.status = ExecutableBuildStatus::ArtifactPathConflict;
      result.driverDiagnostic = "gti: invalid build report path or conflict "
                                "with tracked output storage";
      return result;
    }
    if (const std::optional<std::string> diagnostic =
            loadedSourceCollisionDiagnostic(request.buildReport()->output,
                                            "build report",
                                            compilationInputs.sources)) {
      result.status = ExecutableBuildStatus::ArtifactPathConflict;
      result.driverDiagnostic = diagnostic;
      return result;
    }
    std::string provenanceError;
    std::optional<BuildSourceProvenance> source = captureBuildSourceProvenance(
        request.compilation(), compilationInputs, provenanceError);
    if (!source) {
      result.status = ExecutableBuildStatus::BuildReportCaptureFailure;
      result.driverDiagnostic =
          "gti: failed to capture build source provenance: " + provenanceError;
      return result;
    }
    buildProvenance = BuildProvenance{
        .debugInfo = request.compilation().debugInfo(),
        .rawPointerAudit = request.compilation().rawPointerAudit(),
        .rawPointerAuditLibraryFindings =
            request.compilation().rawPointerAuditLibraryFindings(),
        .compileLimits = request.compilation().compileLimits(),
        .compilerBuild = currentCompilerBuildIdentity(),
        .project = request.buildReport()->project,
        .source = std::move(*source),
    };
  }

  const auto prepareOutputDirectories = [&]() {
    if (!request.createParentDirectories()) {
      return true;
    }
    const std::optional<std::string> generatedDiagnostic =
        request.managedOutput()
            ? managedPathDiagnostic(*request.managedOutput(),
                                    request.generatedSource(), true)
            : createParent(request.generatedSource());
    if (generatedDiagnostic) {
      result.status = ExecutableBuildStatus::OutputDirectoryFailure;
      result.driverDiagnostic = generatedDiagnostic;
      return false;
    }
    const auto outputPath =
        library ? request.output().parent_path() : request.output();
    const std::optional<std::string> outputDiagnostic =
        request.managedOutput()
            ? managedPathDiagnostic(*request.managedOutput(), outputPath, true)
            : createParent(outputPath);
    if (outputDiagnostic) {
      result.status = ExecutableBuildStatus::OutputDirectoryFailure;
      result.driverDiagnostic = outputDiagnostic;
      return false;
    }
    return true;
  };

  // Project-package admission bound all imported object bytes into the cache
  // key before reaching this point. Keep the admitted objects for the final
  // link even when the app can reuse its checked runtime-text plan.
  const bool linksPackageCode =
      compilationInputs.packageCode && !importedObjects.empty();
  const bool packageObjects =
      compilationInputs.packageCode &&
      (!compiledImport ||
       !compilationInputs.projectLibraryBundleDigest.empty()) &&
      std::ranges::all_of(request.compiledImports(),
                          [](const auto &input) { return input.packageCode; });
  const bool reusesChecks =
      codegen.incremental && request.managedOutput() &&
      compilationInputs.generationIdentity.empty() &&
      !request.keepGeneratedSource() && !library && !compiledLibrary &&
      standardImports.empty() && moduleImports.empty() &&
      ((!compiledImport && importedObjects.empty()) || packageObjects) &&
      nativeObjectCache(request) && !request.nativeInputs().instrumentation &&
      !request.buildReport() &&
      !request.compilation().optimizationOutputs().requested() &&
      !request.compilation().debugInfo() &&
      request.compilation().llvmInstrumentation() ==
          LlvmInstrumentationMode::None;
  const bool mayReplaceParts =
      reusesChecks &&
      request.compilation().optimization() == OptimizationLevel::O0 &&
      (!request.compilation().program().testSuite ||
       request.compilation().rawPointerAudit() == RawPointerAuditMode::Off);
  const bool keepsRecords = mayReplaceParts && request.cache();
  detail::EditableInputs editableInputs;
  bool hasEditObject = false;
  std::optional<std::filesystem::path> cacheEntry;
  IdentityBuilder objectIdentity;
  std::optional<std::filesystem::path> objectEntry;
  // Names the cache entry whose objects this program's GTI sources have.
  std::optional<std::filesystem::path> objectReference;
  std::string unitProducer;
  bool reusedObject = false;
  bool corruptCacheEntry = false;
  // RFC 0018: procedural macros may read files the source graph does not
  // name. The target remembers which ones its last build read; their current
  // state joins every cache key computed before compilation, and a build that
  // reads a different set publishes nothing under the keys it was given.
  bool macroInputsHeld = true;
  std::optional<std::filesystem::path> macroInputRecord;
  std::vector<MacroHostInput> keyedMacroInputs;
  bool keyedMacroInputsReadable = true;
  std::string macroInputIdentity;
  if (request.cache() && request.managedOutput()) {
    IdentityBuilder name;
    name.add("output", request.output().string());
    const auto file = request.cache()->root / "macro-inputs-v2" / name.finish();
    if (!managedPathDiagnostic(*request.managedOutput(), file, true)) {
      macroInputRecord = file;
      std::error_code missing;
      std::string ignored;
      const auto text = std::filesystem::exists(file, missing)
                            ? readTextFile(file, ignored)
                            : std::nullopt;
      const bool found = text && !text->empty();
      if (found)
        ProjectRecords::read(*text);
      const auto recorded = found ? parseMacroHostInputs(*text) : std::nullopt;
      const BuildInputs::Unnoted unnoted;
      for (const auto &input :
           recorded.value_or(std::vector<MacroHostInput>{})) {
        if (auto current = currentMacroHostInput(input.root, input.path)) {
          keyedMacroInputs.push_back(std::move(*current));
        } else {
          keyedMacroInputsReadable = false;
          macroInputIdentity += "unreadable " + input.root.generic_string() +
                                "\n" + input.path + "\n";
        }
      }
      if (!keyedMacroInputs.empty())
        macroInputIdentity += renderMacroHostInputs(keyedMacroInputs);
    }
  }
  if (request.cache()) {
    const PhaseTimeScope cacheTime("gti-build-cache-validation");
    const ProgressScope cacheProgress(progress, ProgressPhase::Cache,
                                      "checking build cache");
    if (compiledLibrary) {
      result.cache.status = BuildCacheStatus::Bypassed;
      result.cache.detail =
          request.compiledLibrary()->packageCode
              ? "building the compiled package"
              : "compiled-library artifacts are explicitly selected; automatic "
                "artifact caching is not enabled";
    } else if (request.buildReport()) {
      result.cache.status = BuildCacheStatus::Bypassed;
      result.cache.detail =
          "build-report capture requires a real native invocation";
    } else if (const std::optional<std::string> bypassDetail =
                   cacheBypass.get()) {
      result.cache.status = BuildCacheStatus::Bypassed;
      result.cache.detail = bypassDetail;
      // An unresolved -l prevents reusing the executable. GTI object
      // generation consumes no link inputs. Always rebuild native inputs and
      // relink a reused object; a requested report/catalog must remain
      // complete.
      if (!outputs && linkIdentityPlan.hasUnresolvedLibrary &&
          nativeObjectCache(request) && request.managedOutput() && !library &&
          !request.compilation().program().testSuite &&
          !request.compilation().optimizationOutputs().requested()) {
        std::string error, policyDetail;
        if (const auto key = buildCacheKey(
                fingerprints, request, compilationInputs, *request.cache(),
                linkIdentityPlan, error, policyDetail, &objectIdentity,
                &unitProducer, nullptr,
                reusesChecks ? &editableInputs : nullptr, macroInputIdentity)) {
          objectEntry = request.cache()->root / "compile-object-v2" / *key;
          if (const auto diagnostic = managedPathDiagnostic(
                  *request.managedOutput(), *objectEntry, false)) {
            result.status = ExecutableBuildStatus::OutputDirectoryFailure;
            result.driverDiagnostic = diagnostic;
            return result;
          }
          // The key is noted with the RFC 0021 check too; what it leads to was
          // not judged.
          if (auto object = regionCheckRequested()
                                ? std::nullopt
                                : readCompilationObjects(*objectEntry, *key,
                                                         codegen.units,
                                                         result.cache.warning,
                                                         false, keepsRecords)) {
            result.compilation.artifact =
                BackendArtifact{.kind = BackendArtifactKind::Object,
                                .extension = ".o",
                                .objects = std::move(*object)};
            result.compilation.sources = std::move(compilationInputs.sources);
            result.compilation.diagnostics =
                std::move(compilationInputs.diagnostics);
            result.compilation.status = CompilationStatus::Success;
            reusedObject = true;
            *result.cache.detail += "; reused compiled GTI object; relinking";
            cacheProgress.update("reused compiled GTI object; relinking");
          }
        }
      }
    } else if (hasDependencyInjectingNativeEnvironment()) {
      result.cache.status = BuildCacheStatus::Bypassed;
      result.cache.detail =
          "native environment search paths require compiler/linker dependency "
          "discovery";
    } else if (!request.managedOutput()) {
      result.cache.status = BuildCacheStatus::Bypassed;
      result.cache.detail = "cache requires a managed project output policy";
    } else {
      const bool object = nativeObjectCache(request);
      const std::filesystem::path versionRoot =
          request.cache()->root / (library  ? "embedding-v1"
                                   : object ? "v6"
                                            : "v4");
      const std::filesystem::path cacheProbe = versionRoot / "probe/metadata";
      if (const std::optional<std::string> diagnostic = managedPathDiagnostic(
              *request.managedOutput(), cacheProbe, false)) {
        result.status = ExecutableBuildStatus::OutputDirectoryFailure;
        result.driverDiagnostic = diagnostic;
        return result;
      }

      std::string cacheIdentityError;
      std::string cachePolicyBypass;
      const std::optional<std::string> key = buildCacheKey(
          fingerprints, request, compilationInputs, *request.cache(),
          linkIdentityPlan, cacheIdentityError, cachePolicyBypass, nullptr,
          &unitProducer, wantedNativeKeys,
          reusesChecks ? &editableInputs : nullptr, macroInputIdentity,
          std::move(nativeIdentity));
      if (!key) {
        result.cache.status = BuildCacheStatus::Bypassed;
        result.cache.detail =
            cachePolicyBypass.empty()
                ? "identity unavailable: " + cacheIdentityError
                : cachePolicyBypass;
      } else {
        result.cache.key = *key;
        cacheEntry = versionRoot / *key;
        result.cache.entry = *cacheEntry;
        if (const std::optional<std::string> diagnostic = managedPathDiagnostic(
                *request.managedOutput(), *cacheEntry / "metadata", false)) {
          result.status = ExecutableBuildStatus::OutputDirectoryFailure;
          result.driverDiagnostic = diagnostic;
          return result;
        }

        CacheLookupResult lookup = lookupCacheEntry(
            *cacheEntry, *key, object,
            request.compilation().debugInfo() &&
                request.compilation().target().os == "macos",
            library, request.compilation().llvmCodegenUnits().units,
            keepsRecords);
        if (outputs && lookup.status == CacheLookupStatus::Hit) {
          std::string error;
          auto publication =
              readTrackedOutputPublication(outputRoot, outputs->key, error);
          const auto receiptPath = *cacheEntry / "outputs-v1";
          const auto receipt = managedPathDiagnostic(*request.managedOutput(),
                                                     receiptPath, false)
                                   ? std::nullopt
                                   : readTextFile(receiptPath, error, 128);
          if (!publication || publication->plan != *outputs ||
              publication->executable.digest != lookup.executableDigest.hash ||
              !receipt || *receipt != outputReceipt(*key, *publication)) {
            lookup.status = CacheLookupStatus::Miss;
            lookup.detail = "tracked outputs missing, changed or corrupt";
          } else {
            publication->cacheHit = true;
            result.publication = std::move(publication);
          }
        }
        // A result from the cache is not analysed, so it would not be judged.
        if (lookup.status == CacheLookupStatus::Hit &&
            !regionCheckRequested()) {
          cacheProgress.update("hit; restoring executable");
          result.cache.status = BuildCacheStatus::Hit;
          result.cache.detail = lookup.detail;
          result.resourceError = validateToolchainLayout(request.toolchain());
          if (result.resourceError) {
            result.status =
                ExecutableBuildStatus::ToolchainConfigurationFailure;
            return result;
          }
          if (!prepareOutputDirectories()) {
            return result;
          }

          result.compilation.status = CompilationStatus::Success;
          result.compilation.testCases = std::move(lookup.testCases);
          result.compilation.sources = std::move(compilationInputs.sources);
          result.compilation.diagnostics =
              std::move(compilationInputs.diagnostics);
          result.compilation.artifact =
              BackendArtifact{.kind = object ? BackendArtifactKind::Object
                                             : BackendArtifactKind::Source,
                              .contents = std::move(lookup.generated),
                              .extension = object ? ".o" : ".cpp",
                              .embedding = std::move(lookup.embedding),
                              .objects = std::move(lookup.objects)};
          // The compilation result now owns the verified cache payload. Restore
          // requested files from it without retaining a second copy of the
          // objects.
          const auto &artifact = *result.compilation.artifact;
          if (request.keepGeneratedSource()) {
            std::string writeError;
            if (!publishTextAtomically(request.generatedSource(),
                                       object ? artifact.objects.front()
                                              : artifact.contents,
                                       writeError)) {
              result.artifactWriteStatus = ArtifactWriteStatus::WriteFailure;
              result.driverDiagnostic = "gti: failed to restore cached "
                                        "backend representation: " +
                                        writeError;
              result.status = ExecutableBuildStatus::GeneratedArtifactFailure;
              return result;
            }
            result.artifactWriteStatus = ArtifactWriteStatus::Success;
          } else if (!outputs) {
            std::error_code removeError;
            std::filesystem::remove(request.generatedSource(), removeError);
            if (removeError) {
              result.artifactWriteStatus = ArtifactWriteStatus::WriteFailure;
              result.driverDiagnostic = "gti: failed to remove backend "
                                        "representation after cache hit: " +
                                        removeError.message();
              result.status = ExecutableBuildStatus::GeneratedArtifactFailure;
              return result;
            }
          }

          std::string restoreError;
          if (library) {
            const auto staging =
                stagedArtifactPath(request.output().parent_path());
            std::error_code error;
            if (!std::filesystem::create_directory(staging, error) || error) {
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              result.driverDiagnostic =
                  "gti: cannot stage cached library generation: " +
                  error.message();
              return result;
            }
            TemporaryArtifact directoryCleanup(staging, true);
            const auto binary = staging / request.output().filename();
            const auto header = staging / embeddingHeader(request).filename();
            TemporaryArtifact binaryCleanup(binary, true),
                headerCleanup(header, true);
            const auto symbols =
                std::filesystem::path(binary.string() + ".dSYM");
            StagedDebugBundleCleanup symbolsCleanup{symbols};
            const auto copied = copyFileAtomically(
                *cacheEntry / "executable", binary, restoreError,
                lookup.executableDigest, lookup.executablePermissions);
            if (!copied.succeeded() ||
                !writeBinaryFile(header, artifact.embedding->header,
                                 restoreError) ||
                (lookup.symbols &&
                 !copyTree(*lookup.symbols, symbols, restoreError))) {
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              result.driverDiagnostic =
                  "gti: cannot restore embedding generation: " + restoreError;
              return result;
            }
            result.artifactPublishResult = publishEmbeddingGeneration(
                staging, request.output().parent_path());
            if (!result.artifactPublishResult->succeeded()) {
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              result.driverDiagnostic =
                  "gti: cannot publish cached embedding generation: " +
                  result.artifactPublishResult->error.message();
              return result;
            }
          } else if (lookup.symbols) {
            const std::filesystem::path symbols(request.output().string() +
                                                ".dSYM");
            if (const auto collision = debugBundleSourceCollision(
                    symbols, result.compilation.sources,
                    request.generatedSource())) {
              result.status = ExecutableBuildStatus::ArtifactPathConflict;
              result.driverDiagnostic = "gti: " + *collision;
              return result;
            }
            const auto stagedExecutable = stagedArtifactPath(request.output());
            TemporaryArtifact executableCleanup(stagedExecutable, true);
            const auto stagedSymbols = stagedArtifactPath(symbols);
            StagedDebugBundleCleanup symbolsCleanup{stagedSymbols};
            const auto copied = copyFileAtomically(
                *cacheEntry / "executable", stagedExecutable, restoreError,
                lookup.executableDigest, lookup.executablePermissions);
            if (!copied.succeeded() ||
                !copyTree(*lookup.symbols, stagedSymbols, restoreError)) {
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              result.driverDiagnostic =
                  "gti: failed to stage cached debug pair: " + restoreError;
              return result;
            }
            DebugBundlePublication publication;
            if (const auto failure =
                    publication.publish(stagedSymbols, symbols)) {
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              result.driverDiagnostic =
                  "gti: failed to publish cached debug bundle: " + *failure;
              return result;
            }
            result.artifactPublishResult =
                publishArtifact(stagedExecutable, request.output());
            if (!result.artifactPublishResult->succeeded()) {
              const auto restore = publication.rollback();
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              result.driverDiagnostic =
                  "gti: failed to restore cached executable: " +
                  result.artifactPublishResult->error.message() +
                  (restore ? "; " + *restore : "");
              return result;
            }
            if (const auto warning = publication.commit())
              result.driverDiagnostic = "gti: warning: " + *warning;
          } else {
            result.artifactPublishResult = copyFileAtomically(
                *cacheEntry / "executable", request.output(), restoreError,
                lookup.executableDigest, lookup.executablePermissions);
            if (!result.artifactPublishResult->succeeded()) {
              result.driverDiagnostic =
                  "gti: failed to restore cached executable: " + restoreError;
              result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
              return result;
            }
          }
          result.generatedSourceRetained = request.keepGeneratedSource();
          result.status = ExecutableBuildStatus::Success;
          return result;
        }

        result.cache.status = BuildCacheStatus::Miss;
        result.cache.detail = lookup.detail;
        if (lookup.status == CacheLookupStatus::Corrupt) {
          corruptCacheEntry = true;
          result.cache.warning = "gti: ignored corrupt build cache entry '" +
                                 cacheEntry->string() + "': " + lookup.detail;
        }

        // A changed native source or library leaves the GTI objects of an
        // earlier entry valid. Compile the native inputs and link them again.
        const auto &native = request.nativeInputs();
        const bool relinks =
            !outputs && object && !library &&
            !request.compilation().program().testSuite &&
            !request.compilation().optimizationOutputs().requested() &&
            (!native.cSources.empty() || !native.cppSources.empty() ||
             !native.libraryFiles.empty() || !native.libraries.empty() ||
             !native.frameworks.empty() ||
             !native.orderedLinkOperands.empty() ||
             !native.dependencyGroups.empty());
        std::string error, policyDetail;
        const auto objects =
            relinks ? buildCacheKey(fingerprints, request, compilationInputs,
                                    *request.cache(), linkIdentityPlan, error,
                                    policyDetail, &objectIdentity, nullptr,
                                    nullptr, nullptr, macroInputIdentity)
                    : std::nullopt;
        if (objects) {
          objectReference =
              request.cache()->root / "object-entry-v1" / *objects;
          std::error_code missing;
          const bool reuses = !regionCheckRequested();
          const auto producer =
              reuses &&
                      !managedPathDiagnostic(*request.managedOutput(),
                                             *objectReference, false) &&
                      std::filesystem::is_regular_file(*objectReference,
                                                       missing)
                  ? readTextFile(*objectReference, error)
                  : std::nullopt;
          std::optional<std::vector<std::string>> earlier;
          if (producer && *producer != *key && producer->size() == 64 &&
              producer->find_first_not_of("0123456789abcdef") ==
                  std::string::npos) {
            auto entry = lookupCacheEntry(
                versionRoot / *producer, *producer, object,
                request.compilation().debugInfo() &&
                    request.compilation().target().os == "macos",
                library, codegen.units, keepsRecords);
            if (entry.status == CacheLookupStatus::Hit)
              earlier = std::move(entry.objects);
          }
          // A build that read other macro files than its key covered kept
          // only its objects.
          const auto bare =
              request.cache()->root / "compile-object-v2" / *objects;
          if (reuses && !earlier &&
              !managedPathDiagnostic(*request.managedOutput(), bare, false))
            earlier = readCompilationObjects(bare, *objects, codegen.units,
                                             result.cache.warning, false,
                                             keepsRecords);
          if (earlier) {
            hasEditObject = earlier->size() != codegen.units;
            result.compilation.artifact =
                BackendArtifact{.kind = BackendArtifactKind::Object,
                                .extension = ".o",
                                .objects = std::move(*earlier)};
            result.compilation.sources = std::move(compilationInputs.sources);
            result.compilation.diagnostics =
                std::move(compilationInputs.diagnostics);
            result.compilation.status = CompilationStatus::Success;
            reusedObject = true;
            *result.cache.detail += "; reused compiled GTI object; relinking";
            cacheProgress.update("reused compiled GTI object; relinking");
          }
        }
      }
    }
  }

  const NativeToolchain nativeToolchain;
  std::size_t nativeIndex = 0;
  // Children write only invocation-specific staging files. Reap, record
  // diagnostics, and publish in manifest order, including on cache hits.
  struct NativeCompileJob {
    std::filesystem::path source, object, staged, row;
    std::vector<std::string> command;
    std::string key;
    const NativeObjectInput *input = nullptr;
    ExecutableBuildStatus compilerFailure;
    std::optional<TemporaryArtifact> cleanup;
    // Invalid for a reused object.
    std::future<ProcessResult> process;
    std::string cachedOutput;
  };
  std::deque<NativeCompileJob> jobs;
  // Reaps running children before the jobs remove their outputs.
  NativeProcesses nativeProcesses(request.nativeJobs());
  const auto compileNative = [&](const auto &compileRequest,
                                 const std::filesystem::path &object,
                                 ExecutableBuildStatus compilerFailure) {
    auto &job = jobs.emplace_back();
    job.source = compileRequest.source();
    job.object = object;
    job.staged = compileRequest.output();
    job.cleanup.emplace(job.staged, true);
    job.command = nativeToolchain.command(compileRequest);
    job.compilerFailure = compilerFailure;
    const std::size_t index = nativeIndex++;
    if (cacheEntry && index < nativeKeys.size() &&
        nativeKeys[index].source == job.source) {
      job.input = &nativeKeys[index];
      IdentityBuilder identity;
      identity.add("native-object-v2", job.input->memo.filename().string());
      // The native compiler may localize or color the captured diagnostics.
      for (const char *name :
           {"LANG", "LC_ALL", "LC_MESSAGES", "LANGUAGE", "GCC_COLORS",
            "CLANG_FORCE_COLOR_DIAGNOSTICS", "NO_COLOR", "TERM"}) {
        if (const char *value = std::getenv(name))
          identity.add(name, value);
      }
      identity.add("translation-unit", job.input->digest);
      for (const auto &argument : job.command)
        identity.add("compile.arg", argument == job.staged.string()
                                        ? std::string_view("<object>")
                                        : std::string_view(argument));
      job.key = identity.finish();
      job.row = request.cache()->root / "native-object-v2" / job.key;
      if (managedPathDiagnostic(*request.managedOutput(), job.row, false))
        job.input = nullptr;
    }
    bool reused = false;
    if (job.input) {
      ++result.cache.nativeSources;
      if (auto bytes = readCompilationObjects(job.row, job.key, 2,
                                              result.cache.warning, true)) {
        std::string error;
        reused = writeBinaryFile(job.staged, bytes->front(), error);
        if (reused) {
          ++result.cache.reusedNativeSources;
          if (request.captureSuccessfulNativeOutput())
            job.cachedOutput = std::move(bytes->back());
          job.command.clear();
        }
      }
    }
    if (!reused)
      job.process = nativeProcesses.start(
          job.command,
          {.captureSuccessfulOutput =
               job.input || request.captureSuccessfulNativeOutput(),
           .description = "native source compiler"});
  };
  const auto compileNativeCSource =
      [&](const std::filesystem::path &source,
          const std::filesystem::path &object, CStandard standard,
          const std::vector<std::filesystem::path> &includes,
          const std::vector<std::string> &arguments) {
        compileNative(
            NativeCCompileRequest(
                *request.cCompiler(), source, stagedArtifactPath(object),
                standard, request.compilation().optimization(), includes,
                nativeSourceArguments(arguments, request.nativeInputs(),
                                      request.compilation().debugInfo(),
                                      request.compilation().target().build),
                request.nativeInputs().targetPolicy),
            object, ExecutableBuildStatus::NativeCCompilerFailure);
      };
  const auto compileNativeCppSource =
      [&](const std::filesystem::path &source,
          const std::filesystem::path &object,
          const std::vector<std::filesystem::path> &includes,
          const std::vector<std::string> &arguments) {
        compileNative(
            NativeCppCompileRequest(
                request.nativeCompiler(), source, stagedArtifactPath(object),
                request.compilation().cppStandard(),
                request.compilation().optimization(), includes,
                nativeSourceArguments(arguments, request.nativeInputs(),
                                      request.compilation().debugInfo(),
                                      request.compilation().target().build),
                request.nativeInputs().targetPolicy),
            object, ExecutableBuildStatus::NativeCppCompilerFailure);
      };

  const auto compileNativeSources = [&] {
    std::vector<std::filesystem::path> cIncludeDirectories{
        request.toolchain().runtimeInclude};
    append(cIncludeDirectories, request.nativeInputs().includeDirectories);
    for (std::size_t index = 0; index < cppObjectOffset; ++index) {
      compileNativeCSource(
          request.nativeInputs().cSources[index], nativeObjects[index],
          request.nativeInputs().cStandard.value_or(CStandard::C17),
          cIncludeDirectories, request.nativeInputs().cCompilerArguments);
    }

    const std::vector<std::filesystem::path> cppIncludeDirectories =
        nativeCppIncludeDirectories(request.toolchain(),
                                    request.nativeInputs());
    for (std::size_t index = 0;
         index < request.nativeInputs().cppSources.size(); ++index) {
      compileNativeCppSource(request.nativeInputs().cppSources[index],
                             nativeObjects[cppObjectOffset + index],
                             cppIncludeDirectories,
                             request.nativeInputs().compilerArguments);
    }

    // Dependency-group sources compile with only their own include
    // directories and validated macro definitions; nothing leaks between
    // packages or into the generated translation unit.
    for (std::size_t groupIndex = 0; groupIndex < dependencyGroups.size();
         ++groupIndex) {
      const NativeDependencyGroup &group = dependencyGroups[groupIndex];
      const GroupObjectRange &range = groupObjectRanges[groupIndex];
      std::vector<std::filesystem::path> groupCIncludes{
          request.toolchain().runtimeInclude};
      append(groupCIncludes, group.includeDirectories);
      for (std::size_t index = 0; index < group.cSources.size(); ++index) {
        compileNativeCSource(
            group.cSources[index], nativeObjects[range.cBegin + index],
            group.cStandard, groupCIncludes, group.cMacroDefinitions);
      }
      std::vector<std::filesystem::path> groupCppIncludes{
          request.toolchain().runtimeInclude};
      append(groupCppIncludes, group.includeDirectories);
      for (std::size_t index = 0; index < group.cppSources.size(); ++index) {
        compileNativeCppSource(group.cppSources[index],
                               nativeObjects[range.cppBegin + index],
                               groupCppIncludes, group.cppMacroDefinitions);
      }
    }
  };
  // Native sources compile while the application does.
  if (!compiledLibrary && !nativeObjects.empty()) {
    if (!prepareOutputDirectories())
      return result;
    if (!validateToolchainLayout(request.toolchain()))
      compileNativeSources();
  }
  if (!compiledLibrary && !reusedObject) {
    auto compilation = request.compilation();
    std::optional<ProjectFrontendSnapshot> frontendSnapshot;
    if (codegen.incremental && !unitProducer.empty() &&
        (cacheEntry || objectEntry)) {
      frontendSnapshot.emplace(request, unitProducer);
      auto reuse = compilation.frontendReuse();
      frontendSnapshot->load(reuse);
      reuse.bodyStore =
          std::make_shared<ProjectParsedBodies>(request, unitProducer);
      compilation = compilation.withFrontendReuse(std::move(reuse));
    }
    std::optional<detail::ApplicationRecords> records;
    const bool testSuite = compilation.program().testSuite;
    if (keepsRecords && (cacheEntry || objectEntry) && !unitProducer.empty() &&
        !editableInputs.key.empty() && macroInputRecord &&
        keyedMacroInputsReadable) {
      IdentityBuilder name;
      name.add("output", request.output().string());
      IdentityBuilder producer;
      producer.add("objects", unitProducer);
      if (testSuite || objectEntry) {
        producer.add("checked inputs", editableInputs.recordKey);
        for (const auto &unit : editableInputs.materials.units)
          if (!editableInputs.localById.at(unit.id)) {
            producer.add("dependency source", unit.logicalIdentity);
            producer.add("dependency contents", unit.sha256);
          }
      }
      for (const auto &group : compilation.warnings().disabledGroups())
        producer.add("hidden warning", group);
      const auto &packages = compilation.packageWarnings();
      producer.add("dependency warnings",
                   std::to_string(packages.dependencyWarnings()));
      producer.add("package", packages.selectedPackage());
      for (const auto &package : packages.dependencyPackages())
        producer.add("dependency", package);
      const auto file = request.cache()->root / "records-v1" / name.finish();
      if (!managedPathDiagnostic(*request.managedOutput(), file, true))
        records.emplace(file, producer.finish(), testSuite, keyedMacroInputs);
    } else if (mayReplaceParts) {
      records.emplace();
    }
    std::optional<ProjectCodegenUnitCache> units;
    if (!unitProducer.empty() && (cacheEntry || objectEntry))
      units.emplace(request.cache()->root / "codegen-unit-v1",
                    *request.managedOutput(), std::move(unitProducer));
    auto packageCode = compilationInputs.packageCode;
    std::optional<ProjectCheckedInputs> unitStore, expansionStore;
    detail::VerifiedUnitQueries unitQueries{.inputs = editableInputs};
    if ((cacheEntry || objectEntry) && !editableInputs.key.empty() &&
        !corruptCacheEntry && !compilation.applicationBodies() && !testSuite &&
        compilation.rawPointerAudit() == RawPointerAuditMode::Off) {
      unitStore.emplace(*request.managedOutput(),
                        request.cache()->root / "verified-units-v1",
                        editableInputs.key);
      if (auto mir = compilation.frontendReuse().mir) {
        unitQueries.previousEvaluations =
            unitStore->read(ProjectCheckedInputs::evaluationKey).value_or("");
        // These rows validate the ordered observations of each expansion,
        // so a different macro's file edit need not discard them all.
        expansionStore.emplace(*request.managedOutput(),
                               request.cache()->root / "verified-expansions-v1",
                               editableInputs.recordKey);
        unitQueries.previousSourceRetry =
            expansionStore->read(ProjectCheckedInputs::sourceRetryKey)
                .value_or("");
        unitQueries.previousObservedExpansions =
            expansionStore->read(ProjectCheckedInputs::observedExpansionKey)
                .value_or("");
        unitQueries.evaluations = std::make_shared<StagedDependencyCache>();
        mir->stagedDependencies = unitQueries.evaluations;
      }
      compilationInputs.unitQueries = &unitQueries;
    }
    const auto macroSnapshot =
        compilationInputs.sourceGraph.sharedMacroInputs();
    try {
      const PhaseTimeScope compileTime("gti-build-frontend-backend");
      if (standardImports.empty() && moduleImports.empty())
        result.compilation = compileToSelectedBackend(
            compilation, std::move(compilationInputs), progress,
            units ? &*units : nullptr, records ? &*records : nullptr);
      else
        result.compilation = compileWithLibraryImports(
            compilation, std::move(compilationInputs),
            std::move(standardImports), progress, units ? &*units : nullptr,
            std::move(moduleImports));
    } catch (const std::invalid_argument &error) {
      // Project template recipes are validated against the ordinary syntax
      // during parsing, after the archive and object have been admitted.
      if (!compiledImport)
        throw;
      result.status = ExecutableBuildStatus::CompilationFailure;
      result.driverDiagnostic =
          "gti: compiled library: " + std::string(error.what());
      return result;
    }
    hasEditObject = records && result.compilation.succeeded() &&
                    result.compilation.artifact->objects.size() > codegen.units;
    if (macroInputRecord && macroSnapshot && result.compilation.succeeded()) {
      // A partial build can omit the macros that read these files.
      // The edit validated the complete observations before reusing code.
      const auto observed =
          hasEditObject ? records->macroInputs() : macroSnapshot->hostInputs();
      if (!keyedMacroInputsReadable || observed != keyedMacroInputs) {
        // The keys above did not cover what this build read. Remember the
        // new set for the next build and publish nothing under them.
        macroInputsHeld = false;
        std::string error;
        const auto record = renderMacroHostInputs(observed);
        if (!publishTextAtomically(*macroInputRecord, record, error)) {
          result.cache.warning =
              "gti: could not record procedural macro file inputs: " + error;
          objectEntry.reset();
        } else if (objectEntry || objectReference) {
          // Only the bare object has an independent key. Use the digests of
          // the bytes actually compiled, never a second read after codegen.
          const auto key = compilationObjectKey(
              objectIdentity, observed.empty() ? std::string_view{} : record);
          objectEntry = request.cache()->root / "compile-object-v2" / key;
        }
      }
    }
    if (records)
      result.cache.edit = records->outcome();
    if (unitStore && result.compilation.succeeded() &&
        result.compilation.diagnostics.empty() &&
        !unitQueries.sourceOutline.empty()) {
      result.cache.preferredPackageSources = unitQueries.preferredSources;
      if (expansionStore && unitQueries.retriedSources &&
          unitQueries.sourceOutline != unitQueries.previousSourceRetry)
        expansionStore->write(ProjectCheckedInputs::sourceRetryKey,
                              unitQueries.sourceOutline);
      if (unitQueries.evaluations) {
        if (expansionStore)
          expansionStore->write(
              ProjectCheckedInputs::observedExpansionKey,
              unitQueries.evaluations->observedExpansionSnapshot());
        if (macroInputsHeld)
          unitStore->write(ProjectCheckedInputs::evaluationKey,
                           unitQueries.evaluations->snapshot());
        result.cache.rerunDependencyPrograms =
            unitQueries.evaluations->programs;
        result.cache.restoredExpansions = unitQueries.evaluations->expansions;
        result.cache.restoredEvaluations = unitQueries.evaluations->constants;
      }
    }
    if (packageCode) {
      result.cache.packageCalls = packageCode->reusedCalls;
      result.cache.verifiedPackageUnits = packageCode->verifiedUnits;
      result.cache.checkedPackageFunctions = packageCode->checkedFunctions;
      result.cache.importedPackageInstances =
          packageCode->checkedEntries.size() +
          packageCode->checkedConstructors.size() +
          packageCode->checkedDestructors.size();
      result.cache.toolchainFunctions = packageCode->toolchainFunctions;
      result.cache.sourceCompiledPackageBodies = packageCode->sourceCompiled;
      result.cache.packageObjectUnits = packageCode->objectUnits;
      result.cache.reusedPackageObjectUnits = packageCode->reusedObjectUnits;
    }
    if (frontendSnapshot) {
      const auto &reuse = compilation.frontendReuse();
      frontendSnapshot->save(reuse, result.compilation);
      result.cache.reusedHirExpressions = reuse.hirExpressions->restoredHits();
      result.cache.reusedParsedUnits = reuse.bodyStore->reusedUnits;
      result.cache.restoredMirBoundaryChecks =
          reuse.mir->restoredBoundaryHits();
      result.cache.reusedVerifiedFunctions = reuse.mir->restoredFunctionHits();
      result.cache.reusedProceduralBodies =
          reuse.mir->restoredProceduralBodyHits();
      result.cache.restoredStagedConstantPrograms =
          reuse.mir->restoredStagedConstantPrograms();
      result.cache.restoredExpansions += reuse.mir->packageExpansionHits;
      result.cache.restoredStagedMacroPrograms =
          reuse.mir->restoredStagedMacroPrograms();
      result.cache.reusedVerifiedLoanChecks =
          reuse.mir->restoredFunctionLoanHits();
      result.cache.reusedMirRoundBodies = reuse.mir->reusedLowerings();
    }
    if (units && units->attempts) {
      result.cache.codegenUnits = units->attempts;
      result.cache.reusedCodegenUnits = units->hits;
      if (units->warning)
        result.cache.warning = std::move(units->warning);
    }
  }
  if (!result.compilation.succeeded()) {
    if (result.compilation.backendFailureDetails) {
      result.backendDiagnosticLog =
          writeDiagnosticLog(*result.compilation.backendFailureDetails);
    }
    result.status = ExecutableBuildStatus::CompilationFailure;
    return result;
  }

  if (!prepareOutputDirectories()) {
    return result;
  }

  if (compiledLibrary) {
    auto snapshot =
        std::make_shared<const std::string>(std::move(compiledBundle));
    std::string error;
    if (!publishTextAtomically(request.output(), *snapshot, error)) {
      result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
      result.driverDiagnostic =
          "gti: cannot publish compiled library: " + error;
      return result;
    }
    result.artifactPublishResult = ArtifactPublishResult{};
    result.compiledLibrarySnapshot = std::move(snapshot);
    if (request.cache()) {
      BuildInputs::noteWritten(request.output());
      detail::CheckedLibrary(request).save({result.compiledLibrarySnapshot,
                                            result.compiledSourceFiles,
                                            result.compiledPackageProof});
    }
    result.status = ExecutableBuildStatus::Success;
    return result;
  }

  const BackendArtifactKind backendArtifactKind =
      result.compilation.artifact->kind;
  if (library && !result.compilation.artifact->embedding) {
    result.status = ExecutableBuildStatus::CompilationFailure;
    result.driverDiagnostic =
        "gti: selected backend did not produce the embedding companion";
    return result;
  }

  const auto &backendArtifact = *result.compilation.artifact;
  const bool nativeArtifact =
      backendArtifactKind == BackendArtifactKind::Object;
  if (nativeArtifact && backendArtifact.objects.empty()) {
    result.status = ExecutableBuildStatus::CompilationFailure;
    result.driverDiagnostic =
        "gti: the LLVM backend produced no native objects";
    return result;
  }
  const std::string_view primaryRepresentation =
      nativeArtifact ? backendArtifact.objects.front()
                     : backendArtifact.contents;
  // The native linker derives output-identity metadata from the output
  // basename (for example the macOS ad-hoc code-signature identifier), so
  // the staged link output keeps the final filename inside a unique staging
  // directory. Staging under a uniquely named file would make otherwise
  // identical builds produce different bytes.
  const std::filesystem::path stagedOutputDirectory = stagedArtifactPath(
      library ? request.output().parent_path() : request.output());
  std::error_code stagedDirectoryError;
  if (!std::filesystem::create_directory(stagedOutputDirectory,
                                         stagedDirectoryError)) {
    result.driverDiagnostic =
        "gti: failed to create staged output directory '" +
        stagedOutputDirectory.string() + "': " + stagedDirectoryError.message();
    result.status = ExecutableBuildStatus::OutputDirectoryFailure;
    return result;
  }
  TemporaryArtifact stagedDirectoryCleanup(stagedOutputDirectory, true);
  // A mutable intermediate can be replaced between launching the linker and
  // its first read. Keep every link operand produced by this invocation private
  // until the executable and its data have committed together.
  const auto privateInputs = stagedOutputDirectory / "tracked-inputs";
  if (outputs &&
      !std::filesystem::create_directory(privateInputs, stagedDirectoryError)) {
    result.status = ExecutableBuildStatus::OutputDirectoryFailure;
    result.driverDiagnostic = "gti: cannot stage tracked link inputs: " +
                              stagedDirectoryError.message();
    return result;
  }
  TemporaryArtifact inputsCleanup(privateInputs, outputs.has_value());
  std::vector<std::unique_ptr<TemporaryArtifact>> nativeCleanup;
  if (outputs) {
    for (auto &path : nativeObjects) {
      path = privateInputs / path.filename();
      nativeCleanup.push_back(std::make_unique<TemporaryArtifact>(path, true));
    }
    std::size_t index = 0;
    for (auto &job : jobs)
      job.object = nativeObjects.at(index++);
  }
  const auto primaryInput =
      outputs ? privateInputs / request.generatedSource().filename()
              : request.generatedSource();
  TemporaryArtifact privateCleanup(primaryInput, outputs.has_value());
  std::string generatedWriteError;
  if (!publishTextAtomically(primaryInput, primaryRepresentation,
                             generatedWriteError) ||
      (outputs && request.keepGeneratedSource() &&
       !publishTextAtomically(request.generatedSource(), primaryRepresentation,
                              generatedWriteError))) {
    result.artifactWriteStatus = ArtifactWriteStatus::WriteFailure;
    result.driverDiagnostic =
        "gti: failed to publish backend representation '" +
        request.generatedSource().string() + "': " + generatedWriteError;
    result.status = ExecutableBuildStatus::GeneratedArtifactFailure;
    return result;
  }
  result.artifactWriteStatus = ArtifactWriteStatus::Success;

  TemporaryArtifact generatedArtifact(
      request.generatedSource(), !outputs && !request.keepGeneratedSource());
  const auto retainRepresentation = [&] {
    generatedArtifact.keep();
    result.generatedSourceRetained =
        !outputs || request.keepGeneratedSource() ||
        publishTextAtomically(request.generatedSource(), primaryRepresentation,
                              generatedWriteError);
  };
  result.resourceError = validateToolchainLayout(request.toolchain());
  if (result.resourceError) {
    result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
    return result;
  }

  const auto finishNext = [&]() {
    auto &job = jobs.front();
    std::string error;
    std::optional<ProcessResult> process;
    if (job.process.valid()) {
      const PhaseTimeScope nativeWaitTime("gti-build-native-source-wait");
      const ProgressScope compileProgress(progress, ProgressPhase::NativeSource,
                                          job.source.string());
      process = job.process.get();
      // A cached object must reproduce all observable compiler diagnostics and
      // still match the inputs that were discovered before compilation.
      if (job.input && process->succeeded() &&
          process->output.find(job.staged.string()) == std::string::npos &&
          !managedPathDiagnostic(*request.managedOutput(), job.row, true)) {
        auto record = readNativeDiscoveryRecord(job.input->memo);
        bool repaired = false;
        SeenStamps seen;
        if (record &&
            nativeDiscoveryRecordHolds(*record, repaired, fingerprints, seen)) {
          IdentityBuilder current;
          addNativeDiscoveryIdentity(current, job.input->label, job.source,
                                     *record);
          if (current.finish() == job.input->digest) {
            if (auto bytes = readTextFile(job.staged, error)) {
              auto payload = compilationObjectsPayload(
                  {std::move(*bytes), process->output});
              if (!publishTextAtomically(
                      job.row, job.key + digestText(payload) + payload, error))
                result.cache.warning =
                    "gti: could not cache native source object: " + error;
            }
          }
        }
      }
      if (process->succeeded() && !request.captureSuccessfulNativeOutput())
        process->output.clear();
    } else if (!job.cachedOutput.empty()) {
      process.emplace();
      process->exitCode = 0;
      process->output = std::move(job.cachedOutput);
    }
    const bool compiled = !process || process->succeeded();
    std::optional<ArtifactPublishResult> published;
    if (compiled)
      published = publishArtifact(job.staged, job.object);
    if (process) {
      const auto record = [&](auto &compilations) {
        compilations.push_back({.source = job.source,
                                .object = job.object,
                                .command = std::move(job.command),
                                .process = std::move(*process),
                                .artifactPublishResult = published});
      };
      if (job.compilerFailure == ExecutableBuildStatus::NativeCCompilerFailure)
        record(result.cCompilations);
      else
        record(result.cppCompilations);
    }
    if (!compiled || !published->succeeded()) {
      result.status =
          compiled ? ExecutableBuildStatus::NativeObjectPublicationFailure
                   : job.compilerFailure;
      if (compiled)
        result.driverDiagnostic = "gti: failed to publish native object '" +
                                  job.object.string() +
                                  "': " + published->error.message();
      retainRepresentation();
      return false;
    }
    jobs.pop_front();
    return true;
  };
  while (!jobs.empty())
    if (!finishNext())
      return result;

  const auto stagedGeneration = stagedOutputDirectory / "generation";
  TemporaryArtifact generationCleanup(stagedGeneration, library);
  const std::filesystem::path stagedOutput =
      (library ? stagedGeneration : stagedOutputDirectory) /
      request.output().filename();
  TemporaryArtifact stagedArtifact(stagedOutput, true);
  TemporaryArtifact headerCleanup(
      stagedGeneration / embeddingHeader(request).filename(), library);
  const StagedDebugBundleCleanup stagedSymbolsCleanup{
      std::filesystem::path(stagedOutput.string() + ".dSYM")};
  const std::filesystem::path nativeDependencyFile =
      request.buildReport() &&
              backendArtifactKind == BackendArtifactKind::Source
          ? temporaryArtifactPath(request.output(), ".build-report.d")
          : std::filesystem::path{};
  TemporaryArtifact nativeDependencyCleanup(
      nativeDependencyFile,
      request.buildReport().has_value() &&
          backendArtifactKind == BackendArtifactKind::Source);
  std::vector<std::unique_ptr<TemporaryArtifact>> importedObjectCleanup;
  for (const auto &member : importedObjects) {
    const auto object =
        stagedOutputDirectory /
        ("compiled-library-" + std::to_string(importedObjectCleanup.size()) +
         ".gtilib.o");
    importedObjectCleanup.push_back(
        std::make_unique<TemporaryArtifact>(object, true));
    if (writeArtifact(object, member.bytes) != ArtifactWriteStatus::Success) {
      result.status = ExecutableBuildStatus::GeneratedArtifactFailure;
      result.driverDiagnostic = "gti: cannot stage compiled library object";
      return result;
    }
    nativeObjects.push_back(object);
  }
  const NativeInputs effectiveInputs = effectiveNativeInputs(
      request.toolchain(), request.nativeInputs(), nativeObjects);
  std::optional<TemporaryArtifact> codegenDirectoryCleanup;
  std::vector<std::unique_ptr<TemporaryArtifact>> codegenObjectCleanup;
  ProgressScope nativeProgress(progress, ProgressPhase::NativeLink,
                               request.nativeCompiler());
  if (library) {
    const PhaseTimeScope nativeLinkTime("gti-build-native-link");
    const auto &artifact = *result.compilation.artifact;
    const auto &companion = *artifact.embedding;
    const LlvmEmbeddingArtifacts bundle{
        .object = artifact,
        .header = {BackendArtifactKind::Source, companion.header, ".h"},
        .target = request.compilation().target(),
        .publicSymbols = companion.publicSymbols};
    const auto published = publishEmbeddingLibrary(
        bundle, {.compiler = request.nativeCompiler(),
                 .runtimeArchive = request.toolchain().runtimeLibrary,
                 .generationDirectory = stagedGeneration,
                 .name = embeddingName(request),
                 .nativeInputs = effectiveInputs,
                 .debugInfo = request.compilation().debugInfo(),
                 .forwardedSources = ForwardedSourcePolicy{
                     request.compilation().cppStandard(),
                     request.compilation().optimization()}});
    result.nativeCommand = published.command;
    result.nativeProcess = published.process;
    if (!published.succeeded()) {
      result.status = ExecutableBuildStatus::NativeCompilerFailure;
      result.driverDiagnostic = "gti: " + published.error;
      result.backendDiagnosticLog =
          writeDiagnosticLog(published.error + "\n" + published.process.output);
      return result;
    }
  } else if (backendArtifactKind == BackendArtifactKind::Source) {
    const PhaseTimeScope nativeLinkTime("gti-build-native-link");
    const NativeCompileRequest nativeRequest(
        request.nativeCompiler(), primaryInput, stagedOutput,
        request.compilation().cppStandard(),
        request.compilation().optimization(), effectiveInputs,
        request.buildReport()
            ? std::optional<std::filesystem::path>(nativeDependencyFile)
            : std::nullopt,
        request.compilation().debugInfo());
    result.nativeCommand = nativeToolchain.command(nativeRequest);
    result.nativeProcess = nativeToolchain.invoke(
        nativeRequest,
        {.captureSuccessfulOutput = request.captureSuccessfulNativeOutput()});
  } else {
    std::vector<std::filesystem::path> objects{primaryInput};
    auto unitDirectory = stagedOutputDirectory / "codegen-units";
    if (unitDirectory == stagedOutput)
      unitDirectory = stagedOutputDirectory / "codegen-inputs";
    if (backendArtifact.objects.size() > 1) {
      std::error_code error;
      if (!std::filesystem::create_directory(unitDirectory, error)) {
        result.status = ExecutableBuildStatus::OutputDirectoryFailure;
        result.driverDiagnostic =
            "gti: cannot stage LLVM objects: " + error.message();
        return result;
      }
      codegenDirectoryCleanup.emplace(unitDirectory, true);
    }
    for (std::size_t index = 1; index < backendArtifact.objects.size();
         ++index) {
      const auto path = unitDirectory / cacheObjectFile(index);
      codegenObjectCleanup.push_back(
          std::make_unique<TemporaryArtifact>(path, true));
      if (writeArtifact(path, backendArtifact.objects[index]) !=
          ArtifactWriteStatus::Success) {
        result.status = ExecutableBuildStatus::GeneratedArtifactFailure;
        result.driverDiagnostic =
            "gti: cannot stage LLVM object unit " + std::to_string(index);
        return result;
      }
      objects.push_back(path);
    }
    auto linkInputs = effectiveInputs;
    if (linksPackageCode)
      dropUnusedPackageCode(linkInputs, request.compilation().target());
    const NativeLinkRequest nativeRequest(
        request.nativeCompiler(), std::move(objects), stagedOutput,
        std::move(linkInputs), request.compilation().debugInfo(),
        ForwardedSourcePolicy{request.compilation().cppStandard(),
                              request.compilation().optimization()});
    const PhaseTimeScope nativeLinkTime("gti-build-native-link");
    result.nativeCommand = nativeToolchain.command(nativeRequest);
    result.nativeProcess = nativeToolchain.invoke(
        nativeRequest,
        {.captureSuccessfulOutput = request.captureSuccessfulNativeOutput()});
  }
  nativeProgress.finish();
  if (result.nativeProcess->driverDiagnostic) {
    result.driverDiagnostic = result.nativeProcess->driverDiagnostic;
  }
  if (!result.nativeProcess->succeeded()) {
    retainRepresentation();
    result.status = ExecutableBuildStatus::NativeCompilerFailure;
    std::ostringstream evidence;
    evidence << "GTI backend build failure\nBackend: "
             << backendKindName(request.compilation().backend())
             << "\nBackend representation: "
             << (backendArtifactKind == BackendArtifactKind::Source
                     ? "source"
                     : "native object")
             << "\nStage: native compilation and linking\nRepresentation: "
             << (result.generatedSourceRetained
                     ? request.generatedSource().string()
                     : "unavailable: " + generatedWriteError)
             << "\nCommand: " << renderCommand(result.nativeCommand)
             << "\nExit code: " << result.nativeProcess->exitCode << '\n';
    if (result.nativeProcess->driverDiagnostic) {
      evidence << "Driver diagnostic: "
               << *result.nativeProcess->driverDiagnostic << '\n';
    }
    evidence << "Tool output:\n" << result.nativeProcess->output;
    result.backendDiagnosticLog = writeDiagnosticLog(evidence.str());
    return result;
  }

  if (buildProvenance) {
    std::string provenanceError;
    std::vector<std::filesystem::path> dependencies;
    if (backendArtifactKind == BackendArtifactKind::Source) {
      const std::optional<std::string> depfile =
          readTextFile(nativeDependencyFile, provenanceError);
      if (!depfile) {
        retainRepresentation();
        result.status = ExecutableBuildStatus::BuildReportCaptureFailure;
        result.driverDiagnostic =
            "gti: failed to read native build-report dependencies: " +
            provenanceError;
        return result;
      }
      std::optional<std::vector<std::filesystem::path>> parsedDependencies =
          parseNativeDependencyFile(*depfile, provenanceError);
      if (!parsedDependencies) {
        retainRepresentation();
        result.status = ExecutableBuildStatus::BuildReportCaptureFailure;
        result.driverDiagnostic =
            "gti: failed to parse native build-report dependencies: " +
            provenanceError;
        return result;
      }
      dependencies = std::move(*parsedDependencies);
    }
    std::optional<BuildRuntimeProvenance> runtime =
        captureBuildRuntimeProvenance(request.toolchain(), dependencies,
                                      backendArtifactKind ==
                                          BackendArtifactKind::Source,
                                      provenanceError);
    const std::optional<std::filesystem::path> nativeCompiler =
        resolveExecutableForIdentity(request.nativeCompiler());
    std::optional<BuildFileProvenance> producer = captureFileProvenance(
        request.buildReport()->producerExecutable, provenanceError);
    std::optional<BuildFileProvenance> nativeCompilerIdentity =
        nativeCompiler ? captureFileProvenance(*nativeCompiler, provenanceError)
                       : std::nullopt;
    if (!runtime || !producer || !nativeCompilerIdentity) {
      retainRepresentation();
      result.status = ExecutableBuildStatus::BuildReportCaptureFailure;
      if (!nativeCompiler) {
        provenanceError = "cannot resolve native compiler executable '" +
                          request.nativeCompiler() + "'";
      }
      result.driverDiagnostic =
          "gti: failed to capture build provenance: " + provenanceError;
      return result;
    }
    buildProvenance->producerExecutable = std::move(*producer);
    buildProvenance->nativeCompilerExecutable =
        std::move(*nativeCompilerIdentity);
    buildProvenance->nativeCommand = result.nativeCommand;
    buildProvenance->runtime = std::move(*runtime);
    result.provenance = std::move(buildProvenance);
  }

  DebugBundlePublication debugPublication;
  if (request.compilation().debugInfo() &&
      request.compilation().target().os == "macos") {
    const ProgressScope symbolProgress(progress, ProgressPhase::Symbols);
    const std::filesystem::path stagedSymbols(stagedOutput.string() + ".dSYM");
    const std::filesystem::path symbols(request.output().string() + ".dSYM");
    if (const auto collision = debugBundleSourceCollision(
            symbols, result.compilation.sources, request.generatedSource())) {
      result.status = ExecutableBuildStatus::ArtifactPathConflict;
      result.driverDiagnostic = "gti: " + *collision;
      return result;
    }
    std::error_code symbolError;
    if (!std::filesystem::is_directory(stagedSymbols, symbolError)) {
      // Clang normally creates this during its compile/link invocation. A
      // native toolchain that does not must provide the standard DWARF tool.
      const ProcessResult symbolProcess = invokeProcess(
          {"dsymutil", stagedOutput.string(), "-o", stagedSymbols.string()},
          {.captureSuccessfulOutput = request.captureSuccessfulNativeOutput()});
      if (!symbolProcess.succeeded()) {
        retainRepresentation();
        result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
        result.driverDiagnostic =
            "gti: failed to collect native debug symbols: " +
            symbolProcess.output;
        return result;
      }
    }
    if (backendArtifact.objects.size() > 1) {
      // dsymutil has consumed the Mach-O debug map. Its OSO records still
      // name the unique object staging paths, so remove that map before
      // publishing. The UUID and adjacent dSYM continue to identify the
      // executable, including after the temporary objects are removed.
      const ProcessResult stripProcess = invokeProcess(
          {"/usr/bin/strip", "-S", stagedOutput.string()},
          {.captureSuccessfulOutput = request.captureSuccessfulNativeOutput()});
      if (!stripProcess.succeeded()) {
        result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
        result.driverDiagnostic = "gti: failed to remove staged object paths "
                                  "from debug executable: " +
                                  stripProcess.output;
        return result;
      }
    }
    if (const auto diagnostic =
            library ? std::optional<std::string>{}
                    : debugPublication.publish(stagedSymbols, symbols)) {
      retainRepresentation();
      result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
      result.driverDiagnostic = "gti: failed to publish debug bundle '" +
                                symbols.string() + "': " + *diagnostic;
      return result;
    }
  }

  // Retain our own link result until all fallible native publication steps
  // finish. A concurrent build can replace the conventional target path.
  const auto outputCopy = privateInputs / "tracked-linked-image";
  TemporaryArtifact cleanupOutputCopy(outputCopy, outputs.has_value());
  if (outputs) {
    std::error_code ec;
    if (!std::filesystem::copy_file(stagedOutput, outputCopy, ec)) {
      result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
      result.driverDiagnostic =
          "gti: cannot stage tracked executable: " + ec.message();
      return result;
    }
  }
  const ProgressScope publicationProgress(
      progress, ProgressPhase::Publishing,
      cacheEntry && !result.cache.key.empty() ? "executable and build cache"
                                              : "executable");
  result.artifactPublishResult =
      library ? publishEmbeddingGeneration(stagedGeneration,
                                           request.output().parent_path())
              : publishArtifact(stagedOutput, request.output());
  if (!result.artifactPublishResult->succeeded()) {
    const auto restore = debugPublication.rollback();
    retainRepresentation();
    result.driverDiagnostic =
        "gti: failed to publish executable '" + request.output().string() +
        "': " + result.artifactPublishResult->error.message() +
        (restore ? "; " + *restore : "");
    result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
    return result;
  }

  if (const auto warning = debugPublication.commit())
    result.driverDiagnostic = "gti: warning: " + *warning;

  // The produced artifact's identity is captured from the published
  // executable, so the record describes the exact bytes a consumer holds
  // rather than the staged copy's path.
  if (result.provenance) {
    std::string artifactError;
    std::optional<BuildFileProvenance> artifact =
        captureFileProvenance(request.output(), artifactError);
    if (!artifact) {
      result.status = ExecutableBuildStatus::BuildReportCaptureFailure;
      result.driverDiagnostic =
          "gti: failed to capture built artifact provenance: " + artifactError;
      return result;
    }
    result.provenance->artifact = std::move(*artifact);
    if (library) {
      result.provenance->embeddingHeader =
          captureFileProvenance(embeddingHeader(request), artifactError);
      if (!result.provenance->embeddingHeader) {
        result.status = ExecutableBuildStatus::BuildReportCaptureFailure;
        result.driverDiagnostic =
            "gti: cannot capture embedding header: " + artifactError;
        return result;
      }
    }
  }

  if (outputs) {
    std::string error;
    const auto &set = result.compilation.trackedOutputs;
    if (request.buildReport() && request.buildReport()->verifyOnly) {
      // A reproduction compares data but cannot replace the evidence it checks.
      for (const auto &file : set.files)
        result.provenance->outputs.push_back(
            {file.name, file.owner, file.bytes.size(), digestText(file.bytes)});
      std::ranges::sort(result.provenance->outputs, {},
                        &TrackedOutputEntry::name);
    } else {
      const auto report = [&](const TrackedOutputPublication &candidate,
                              std::string &failure) {
        if (!result.provenance)
          return true;
        auto &capture = *result.provenance;
        capture.outputs = candidate.files;
        capture.outputsReused = candidate.cacheHit;
        capture.artifact.sha256 = candidate.executable.digest;
        capture.artifact.bytes = candidate.executable.size;
        return publishTextAtomically(request.buildReport()->output,
                                     serializeBuildProvenanceJson(capture),
                                     failure);
      };
      if (!set.files.empty())
        result.publication =
            publishTrackedOutputs(outputRoot, *outputs, outputCopy,
                                  set.producers, set.files, error, report);
      if (!result.publication) {
        result.status = ExecutableBuildStatus::ArtifactPublicationFailure;
        result.driverDiagnostic =
            "gti: tracked output publication failed: " +
            (error.empty() ? std::string("missing producer results") : error);
        return result;
      }
    }
  }

  // Only a diagnostic-free ordinary program can be replayed from bare object
  // bytes. Preserve warning output and test catalogs by recompiling others.
  if (objectEntry && !reusedObject && macroInputRecord &&
      result.compilation.diagnostics.empty() &&
      result.compilation.testCases.empty()) {
    const auto object =
        compilationObjectsPayload(result.compilation.artifact->objects);
    const auto pathError =
        managedPathDiagnostic(*request.managedOutput(), *objectEntry, true);
    std::string error;
    if (pathError || !publishTextAtomically(*objectEntry,
                                            objectEntry->filename().string() +
                                                digestText(object) + object,
                                            error))
      result.cache.warning = "gti: could not cache compiled GTI object: " +
                             pathError.value_or(error);
  }

  if (cacheEntry && !result.cache.key.empty() && macroInputsHeld &&
      (!outputs || result.publication)) {
    std::string cacheStoreError;
    if (storeCacheEntry(
            request, outputs ? outputCopy : request.output(), *cacheEntry,
            result.cache.key, *result.compilation.artifact,
            result.compilation.testCases, hasEditObject, cacheStoreError)) {
      if (result.publication) {
        const auto receiptPath = *cacheEntry / "outputs-v1";
        if (managedPathDiagnostic(*request.managedOutput(), receiptPath,
                                  true) ||
            !publishTextAtomically(
                receiptPath,
                outputReceipt(result.cache.key, *result.publication),
                cacheStoreError))
          result.cache.warning =
              "gti: could not record tracked output cache receipt: " +
              cacheStoreError;
      }
      // Without this row, a later native change only compiles more.
      if (std::string ignored; objectReference &&
                               result.compilation.diagnostics.empty() &&
                               result.compilation.testCases.empty() &&
                               !managedPathDiagnostic(*request.managedOutput(),
                                                      *objectReference, true))
        (void)publishTextAtomically(*objectReference, result.cache.key,
                                    ignored);
      if (corruptCacheEntry) {
        result.cache.status = BuildCacheStatus::RecoveredCorruption;
        result.cache.detail =
            "replaced a corrupt entry after a successful rebuild";
      }
    } else {
      result.cache.warning =
          "gti: build succeeded but cache publication failed for '" +
          cacheEntry->string() + "': " + cacheStoreError;
      if (corruptCacheEntry) {
        result.cache.status = BuildCacheStatus::Bypassed;
      }
    }
  }

  result.generatedSourceRetained = request.keepGeneratedSource();
  result.status = ExecutableBuildStatus::Success;
  return result;
}

} // namespace

// Package source may live in a writable checkout. Only receipts created by a
// successful compiler run outside it permit reuse of package machine code.
class CompiledPackageProof final {
public:
  explicit CompiledPackageProof(std::string_view verified) : digest(verified) {}
  const std::string digest;
};

bool compiledPackageMatches(const LocalPackageProof &proof,
                            std::string_view digest) {
  return proof && proof->digest == digest;
}

static std::optional<std::filesystem::path>
packageStamp(const std::string &key) {
  if (auto slot = verifiedFunctionStamp(key))
    return slot->parent_path() / ("packages-" + slot->filename().string());
  return {};
}

// A slot holds its newest receipts. With only one, two packages of the same
// program that share a slot would replace each other's in every build.
static std::string packageReceipts(const std::filesystem::path &stamp) {
  constexpr std::size_t receiptBytes = 64, receipts = 16;
  std::error_code ec;
  std::string error;
  if (!std::filesystem::is_regular_file(
          std::filesystem::symlink_status(stamp, ec)) ||
      ec)
    return {};
  auto text = readTextFile(stamp, error, receiptBytes * receipts);
  return text && text->size() % receiptBytes == 0 ? std::move(*text)
                                                  : std::string();
}

LocalPackageProof findLocalCompiledPackage(std::string_view digest) {
  if (digest.size() != 64)
    return {};
  const auto key = digestText("gti.local-package.1:" + std::string(digest));
  const auto stamp = packageStamp(key);
  if (!stamp)
    return {};
  const auto receipts = packageReceipts(*stamp);
  for (std::size_t at = 0; at < receipts.size(); at += key.size())
    if (receipts.compare(at, key.size(), key) == 0) {
      ProjectRecords::read(digest);
      return std::make_shared<CompiledPackageProof>(digest);
    }
  return {};
}
LocalPackageProof recordLocalCompiledPackage(std::string_view digest) {
  ProjectRecords::wrote(digest);
  const auto key = digestText("gti.local-package.1:" + std::string(digest));
  if (const auto stamp = packageStamp(key)) {
    const auto known = packageReceipts(*stamp);
    auto receipts = key;
    for (std::size_t at = 0;
         at < known.size() && receipts.size() < 16 * key.size();
         at += key.size())
      if (known.compare(at, key.size(), key) != 0)
        receipts.append(known, at, key.size());
    std::string error;
    publishTextAtomically(*stamp, receipts, error);
  }
  // Keep this build's exact admission alive even if a different process
  // replaces the bounded on-disk slot before the consumer runs.
  return std::make_shared<CompiledPackageProof>(digest);
}

ExecutableBuildResult buildExecutable(const ExecutableBuildRequest &request,
                                      ProgressObserver *progress) {
  ExecutableBuildResult result;
  result.generatedSource = request.generatedSource();
  if (request.compiledLibrary() || !request.compiledImports().empty()) {
    const auto rejectCompiled = [&](std::string reason) {
      result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
      result.driverDiagnostic = "gti: compiled library: " + std::move(reason);
      return result;
    };
    if (request.compilation().backend() != BackendKind::Llvm ||
        request.compilation().debugInfo() || request.keepGeneratedSource() ||
        request.buildReport() ||
        request.compilation().llvmInstrumentation() !=
            LlvmInstrumentationMode::None ||
        request.compilation().program().kind != ProgramKind::Executable ||
        request.compilation().program().testSuite)
      return rejectCompiled(
          "requires LLVM without debug, retained C++, instrumentation, "
          "embedding, tests, or build reports");
    for (const auto &input : request.compiledImports()) {
      for (const auto &path : {request.output(), request.generatedSource()})
        if (artifactPathsAlias(input.artifact, path) ||
            (input.interfaceRequired &&
             artifactPathsAlias(input.interfacePath, path)))
          return rejectCompiled("output must not overwrite the selected "
                                "artifact or virtual interface");
    }
    if (request.compiledLibrary() && !request.compiledLibrary()->packageCode) {
      if (auto diagnostic =
              compiledScalarProducerInputDiagnostic(request.nativeInputs())) {
        result.libraryInterfaceNeedsSource = true;
        return rejectCompiled(*diagnostic);
      }
    }
  }
  if (nativeObjectCache(request)) {
    const auto configured = [](const char *name) {
      const char *value = std::getenv(name);
      return value != nullptr && *value != '\0';
    };
    const auto &policy = request.nativeInputs().targetPolicy;
    const auto hasDeploymentArgument = [](const auto &arguments) {
      return std::any_of(arguments.begin(), arguments.end(),
                         darwinDeploymentArgument);
    };
    const bool darwinPolicy =
        request.compilation().target().os == "macos" &&
        (configured("MACOSX_DEPLOYMENT_TARGET") || configured("SDKROOT") ||
         configured("DEVELOPER_DIR") ||
         hasDeploymentArgument(request.nativeInputs().linkerArguments) ||
         hasDeploymentArgument(request.nativeInputs().trailingArguments));
    if (!policy.triple.empty() || !policy.sysroot.empty() || darwinPolicy) {
      result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
      result.driverDiagnostic =
          "gti: explicit LLVM native target, sysroot or deployment policy "
          "requires coordinated backend target options and a matching "
          "target-built runtime; the current profile supports implicit host "
          "policy only";
      if (request.cache()) {
        result.cache.status = BuildCacheStatus::Bypassed;
        result.cache.detail = "LLVM native target/runtime identity unavailable";
      }
      return result;
    }
  }

  const auto reject = [&](std::string reason) {
    result.status = ExecutableBuildStatus::ToolchainConfigurationFailure;
    result.driverDiagnostic = "gti: " + std::move(reason);
    if (request.cache()) {
      result.cache.status = BuildCacheStatus::Bypassed;
      result.cache.detail = "LLVM instrumentation configuration unavailable";
    }
    return result;
  };
  if (request.nativeInputs().instrumentation)
    return reject(
        "native instrumentation plans are resolved by the build driver");
  const auto mode = request.compilation().llvmInstrumentation();
  if (mode == LlvmInstrumentationMode::None)
    return buildResolvedExecutable(request, progress);
  const auto &native = request.nativeInputs();
  if (!native.compilerArguments.empty() || !native.cCompilerArguments.empty() ||
      !native.linkerArguments.empty() || !native.trailingArguments.empty())
    return reject("LLVM instrumentation requires structured native arguments; "
                  "opaque compiler/linker policy is not admitted");
  const auto externalLink = [](const NativeDependencyGroup &group) {
    return !group.linkOperands.empty() || !group.libraryDirectories.empty();
  };
  if (!native.finalLibraryFiles.empty() || !native.libraryFiles.empty() ||
      !native.libraries.empty() || !native.frameworks.empty() ||
      !native.orderedLinkOperands.empty() ||
      !native.libraryDirectories.empty() ||
      std::any_of(native.dependencyGroups.begin(),
                  native.dependencyGroups.end(), externalLink))
    return reject("LLVM diagnostic native link dependencies need matching "
                  "instrumentation provenance before admission");
  if (mode == LlvmInstrumentationMode::Thread)
    return reject("LLVM Thread instrumentation requires verified communicating "
                  "GTI runtime and native-provider instrumentation provenance");
  if (request.buildReport())
    return reject("LLVM instrumented build reports require a matching recorded "
                  "policy and verifier replay contract");
  std::string reason;
  // This is a toolchain-only query of the already implemented default policy,
  // not an identity for the requested instrumented object. Full object policy
  // is independently preflighted below and used by generation/cache lookup.
  const auto toolchain =
      queryLlvmBackendIdentity(request.compilation().target(), {}, reason);
  if (!toolchain)
    return reject(reason);
  auto runtime = resolveLlvmNativeRuntime(request.nativeCompiler(), *toolchain,
                                          mode, reason);
  if (!runtime)
    return reject(reason);
  const bool cSources =
      !native.cSources.empty() ||
      std::any_of(native.dependencyGroups.begin(),
                  native.dependencyGroups.end(),
                  [](const auto &group) { return !group.cSources.empty(); });
  if (cSources) {
    if (!request.cCompiler())
      return reject(
          "instrumented native C sources require an explicit matching Clang");
    const auto cRuntime = resolveLlvmNativeRuntime(*request.cCompiler(),
                                                   *toolchain, mode, reason);
    if (!cRuntime || cRuntime->runtimeDirectory != runtime->runtimeDirectory ||
        cRuntime->compilerVersion != runtime->compilerVersion)
      return reject(
          "native C compiler-rt does not match the selected C++/LLVM runtime");
    IdentityBuilder combined;
    combined.add("native-cxx.runtime", runtime->identity);
    combined.add("native-cc.runtime", cRuntime->identity);
    runtime->identity = combined.finish();
    append(runtime->implementationFiles, cRuntime->implementationFiles);
    std::sort(runtime->implementationFiles.begin(),
              runtime->implementationFiles.end());
    runtime->implementationFiles.erase(
        std::unique(runtime->implementationFiles.begin(),
                    runtime->implementationFiles.end()),
        runtime->implementationFiles.end());
  }
  result.nativeInstrumentation = *runtime;
  const auto object = queryLlvmBackendIdentity(
      request.compilation().target(), llvmBackendOptions(request.compilation()),
      reason);
  if (!object)
    return reject(reason);
  ExecutableBuildRequest resolved = request;
  resolved.additionalNativeInputs.instrumentation = std::move(runtime);
  return buildResolvedExecutable(resolved, progress);
}

} // namespace lang::driver
