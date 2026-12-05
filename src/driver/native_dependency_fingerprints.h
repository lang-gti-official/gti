// Invocation-local observations of files opened during native include
// discovery.
#pragma once

#include "file_digest.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

namespace lang::driver::detail {

struct NativeFileStamp {
  std::uint64_t size = 0;
  std::uint64_t modifiedNs = 0;
  std::uint64_t inode = 0;
  std::uint64_t changedNs = 0;
  std::uint64_t device = 0;
  bool operator==(const NativeFileStamp &) const = default;
  bool settledBefore(std::uint64_t observationNs) const;
};

std::optional<NativeFileStamp>
nativeFileStamp(const std::filesystem::path &path);

struct NativeHeaderFingerprint {
  FileDigest digest;
  bool usesTimeMacro = false;
  NativeFileStamp stamp;
};

// The driver consumes completed probe results serially, including when their
// compiler processes run concurrently. Each build owns one of these tables.
class NativeDependencyFingerprints {
public:
  explicit NativeDependencyFingerprints(
      std::chrono::system_clock::time_point started =
          std::chrono::system_clock::now());

  std::optional<NativeHeaderFingerprint>
  header(const std::filesystem::path &path);
  std::optional<std::string> directory(const std::filesystem::path &path);

private:
  template <class Value> struct Entry {
    NativeFileStamp stamp;
    Value value;
  };
  std::uint64_t startedNs_;
  std::unordered_map<std::filesystem::path, Entry<NativeHeaderFingerprint>>
      headers_;
  std::unordered_map<std::filesystem::path, Entry<std::string>> directories_;
};

} // namespace lang::driver::detail
