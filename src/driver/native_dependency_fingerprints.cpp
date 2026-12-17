#include "native_dependency_fingerprints.h"

#include "build_source_identity.h"
#include "gti/build_inputs.h"
#include "gti/driver/build.h"
#include "sha256.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fstream>
#include <memory>
#include <vector>

#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lang::driver::detail {
namespace {
NativeHeaderFingerprint fingerprint(std::string_view bytes) {
  Sha256 hash;
  hash.update(bytes);
  return {.digest = {hash.finishHex(), bytes.size()},
          .usesTimeMacro = containsTimeSensitivePreprocessorUse(bytes)};
}

std::string namesDigest(std::vector<std::string> names) {
  std::sort(names.begin(), names.end());
  IdentityBuilder identity;
  identity.add("names", static_cast<std::uint64_t>(names.size()));
  for (const auto &name : names)
    identity.add("name", name);
  return identity.finish();
}

#if !defined(_WIN32)
struct DirectoryCloser {
  void operator()(DIR *dir) const { ::closedir(dir); }
};

struct Descriptor {
  int value;
  ~Descriptor() {
    if (value >= 0)
      ::close(value);
  }
};
#endif
} // namespace

NativeDependencyFingerprints::NativeDependencyFingerprints(
    std::chrono::system_clock::time_point started)
    : startedNs_(static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              started.time_since_epoch())
              .count())) {}

#if !defined(_WIN32)
namespace {
std::optional<NativeFileStamp> stamp(const std::filesystem::path &path,
                                     int descriptor, bool directory) {
  struct stat s{};
  if ((descriptor < 0 ? ::stat(path.c_str(), &s) : ::fstat(descriptor, &s)) !=
          0 ||
      !(directory ? S_ISDIR(s.st_mode) : S_ISREG(s.st_mode)))
    return std::nullopt;
#if defined(__APPLE__)
  const auto mtime = s.st_mtimespec;
  const auto ctime = s.st_ctimespec;
#else
  const auto mtime = s.st_mtim;
  const auto ctime = s.st_ctim;
#endif
  const auto ns = [](timespec t) {
    return static_cast<std::uint64_t>(t.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(t.tv_nsec);
  };
  return NativeFileStamp{.size = static_cast<std::uint64_t>(s.st_size),
                         .modifiedNs = ns(mtime),
                         .inode = static_cast<std::uint64_t>(s.st_ino),
                         .changedNs = ns(ctime),
                         .device = static_cast<std::uint64_t>(s.st_dev)};
}
} // namespace
#endif

std::optional<NativeFileStamp>
nativeFileStamp(const std::filesystem::path &path) {
#if defined(_WIN32)
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error)
    return std::nullopt;
  const auto modified = std::filesystem::last_write_time(path, error);
  if (error)
    return std::nullopt;
  return NativeFileStamp{.size = size,
                         .modifiedNs = static_cast<std::uint64_t>(
                             modified.time_since_epoch().count())};
#else
  return stamp(path, -1, false);
#endif
}

bool NativeFileStamp::settledBefore(std::uint64_t observationNs) const {
#if defined(_WIN32)
  // File IDs and POSIX change times are unavailable through std::filesystem.
  (void)observationNs;
  return false;
#else
  constexpr std::uint64_t settleNs = 2000000000ULL;
  return observationNs > settleNs && modifiedNs < observationNs - settleNs &&
         changedNs < observationNs - settleNs;
#endif
}

std::optional<NativeHeaderFingerprint>
NativeDependencyFingerprints::header(const std::filesystem::path &path) {
  BuildInputs::note(path);
#if defined(_WIN32)
  // No verified Windows file-ID/change-time backend yet. Read on every lookup.
  const auto before = nativeFileStamp(path);
  std::ifstream input(path, std::ios::binary);
  if (!before || !input)
    return std::nullopt;
  std::array<char, 65536> buffer;
  std::string bytes;
  while (input) {
    input.read(buffer.data(), buffer.size());
    bytes.append(buffer.data(), static_cast<std::size_t>(input.gcount()));
  }
  if (input.bad() || !input.eof() || bytes.size() != before->size ||
      nativeFileStamp(path) != before)
    return std::nullopt;
  auto value = fingerprint(bytes);
  value.stamp = *before;
  return value;
#else
  const auto before = stamp(path, -1, false);
  if (!before)
    return std::nullopt;
  if (auto found = headers_.find(path);
      found != headers_.end() && found->second.stamp == *before)
    return found->second.value;
  // O_NONBLOCK also avoids hanging if a path was exchanged with a FIFO.
  const Descriptor file{
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
  if (file.value < 0 || stamp(path, file.value, false) != before)
    return std::nullopt;
  std::string bytes;
  std::array<char, 65536> buffer;
  for (;;) {
    const auto n = ::read(file.value, buffer.data(), buffer.size());
    if (n > 0) {
      bytes.append(buffer.data(), static_cast<std::size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      return std::nullopt;
    }
  }
  if (bytes.size() != before->size ||
      stamp(path, file.value, false) != before ||
      stamp(path, -1, false) != before)
    return std::nullopt;
  auto value = fingerprint(bytes);
  value.stamp = *before;
  if (before->settledBefore(startedNs_))
    headers_.insert_or_assign(path, Entry{*before, value});
  return value;
#endif
}

std::optional<std::string>
NativeDependencyFingerprints::directory(const std::filesystem::path &path) {
  BuildInputs::note(path);
  std::vector<std::string> names;
#if defined(_WIN32)
  std::error_code error;
  std::filesystem::directory_iterator it(path, error), end;
  if (error == std::errc::no_such_file_or_directory ||
      error == std::errc::not_a_directory)
    return "absent";
  while (!error && it != end) {
    names.push_back(it->path().filename().string());
    it.increment(error);
  }
  return error ? std::nullopt : std::optional(namesDigest(std::move(names)));
#else
  const auto before = stamp(path, -1, true);
  if (!before) {
    // Negative observations are never cached. A newly created include
    // directory can change which header the preprocessor selects.
    struct stat s{};
    if (::stat(path.c_str(), &s) == 0)
      return S_ISDIR(s.st_mode) ? std::nullopt
                                : std::optional<std::string>("absent");
    if (errno == ENOENT || errno == ENOTDIR)
      return "absent";
    return std::nullopt;
  }
  if (auto found = directories_.find(path);
      found != directories_.end() && found->second.stamp == *before)
    return found->second.value;
  const std::unique_ptr<DIR, DirectoryCloser> dir(::opendir(path.c_str()));
  const int descriptor = dir ? ::dirfd(dir.get()) : -1;
  if (descriptor < 0 || stamp(path, descriptor, true) != before)
    return std::nullopt;
  errno = 0;
  while (const auto *entry = ::readdir(dir.get())) {
    const std::string_view name(entry->d_name);
    if (name != "." && name != "..")
      names.emplace_back(name);
    errno = 0;
  }
  if (errno != 0 || stamp(path, descriptor, true) != before ||
      stamp(path, -1, true) != before)
    return std::nullopt;
  auto value = namesDigest(std::move(names));
  if (before->settledBefore(startedNs_))
    directories_.insert_or_assign(path, Entry{*before, value});
  return value;
#endif
}
} // namespace lang::driver::detail
