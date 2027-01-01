#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

namespace lang::driver {

struct FileDigest {
  std::string hash;
  std::uintmax_t size = 0;
  bool operator==(const FileDigest &) const = default;
};

// The lowercase SHA-256 and byte count of the exact file contents read.
std::optional<FileDigest> digestFile(const std::filesystem::path &path,
                                     std::string &errorMessage);

// digestFile for the running compiler's own executable. Its bytes identify
// the implementation in this process, so one process hashes it once.
std::optional<FileDigest> digestCompilerImage(const std::filesystem::path &path,
                                              std::string &errorMessage);

// The device and inode a process was started from, which stay its own when
// another file takes the path. Empty when the host cannot tell.
std::optional<std::pair<std::uint64_t, std::uint64_t>>
runningImage(std::int64_t process);

// digestFile for the running compiler, or nothing when the path no longer
// holds the image this process was started from.
std::optional<FileDigest> digestRunningImage(const std::filesystem::path &path,
                                             std::string &errorMessage);

} // namespace lang::driver
