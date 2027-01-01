#include "file_digest.h"
#include "gti/build_inputs.h"
#include "gti/driver/build_memo.h"
#include <array>
#include <fstream>
#include <map>
#include <mutex>
#include <string_view>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include "sha256.h"
#include <libproc.h>
#else
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#endif

namespace lang::driver {

std::optional<FileDigest> digestFile(const std::filesystem::path &path,
                                     std::string &errorMessage) {
  BuildInputs::note(path);
  std::error_code error;
  const auto expectedSize = std::filesystem::file_size(path, error);
  if (error) {
    errorMessage = "cannot inspect '" + path.string() + "': " + error.message();
    return std::nullopt;
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    errorMessage = "cannot read '" + path.string() + "'";
    return std::nullopt;
  }
#if defined(__APPLE__)
  Sha256 hash;
#else
  llvm::SHA256 hash;
#endif
  std::uintmax_t bytes = 0;
  std::array<char, 64 * 1024> buffer;
  while (input) {
    input.read(buffer.data(), buffer.size());
    const auto count = static_cast<size_t>(input.gcount());
    if (count == 0)
      break;
    bytes += count;
    hash.update(std::string_view(buffer.data(), count));
  }
  if (input.bad() || !input.eof() || bytes != expectedSize) {
    errorMessage = "cannot finish reading '" + path.string() + "'";
    return std::nullopt;
  }
#if defined(__APPLE__)
  return FileDigest{hash.finishHex(), bytes};
#else
  return FileDigest{llvm::toHex(hash.final(), true), bytes};
#endif
}

std::optional<FileDigest> digestCompilerImage(const std::filesystem::path &path,
                                              std::string &errorMessage) {
  static std::mutex mutex;
  static std::map<std::filesystem::path, FileDigest> digests;
  BuildInputs::note(path);
  const std::lock_guard lock(mutex);
  if (const auto found = digests.find(path); found != digests.end())
    return found->second;
  // As Cargo asks rustc about itself again only when its file changes.
  const auto stamp = InputStamp::of(path);
  std::string key = "compiler " + path.string();
  std::string prefix;
  for (const auto value :
       {stamp.size, stamp.modifiedNs, stamp.changedNs, stamp.inode})
    prefix += std::to_string(value) + ' ';
  std::optional<FileDigest> digest;
  if (const auto known = BuildMemo::find(key);
      known && stamp != InputStamp{} && known->starts_with(prefix) &&
      known->size() == prefix.size() + 64)
    digest = FileDigest{known->substr(prefix.size()), stamp.size};
  else if ((digest = digestFile(path, errorMessage)))
    BuildMemo::set(std::move(key), prefix + digest->hash);
  if (digest)
    digests.emplace(path, *digest);
  return digest;
}

std::optional<std::pair<std::uint64_t, std::uint64_t>>
runningImage([[maybe_unused]] std::int64_t process) {
#if defined(__APPLE__)
  // The lowest mapped file is the main executable.
  proc_regionwithpathinfo region{};
  if (proc_pidinfo(static_cast<pid_t>(process), PROC_PIDREGIONPATHINFO, 0,
                   &region, sizeof(region)) != sizeof(region))
    return std::nullopt;
  const auto &file = region.prp_vip.vip_vi.vi_stat;
  // No file has inode zero. Two unknown images must never compare equal.
  if (!file.vst_ino)
    return std::nullopt;
  return std::pair<std::uint64_t, std::uint64_t>(file.vst_dev, file.vst_ino);
#elif defined(__linux__)
  struct stat file{};
  if (::stat(("/proc/" + std::to_string(process) + "/exe").c_str(), &file) ||
      !file.st_ino)
    return std::nullopt;
  return std::pair<std::uint64_t, std::uint64_t>(file.st_dev, file.st_ino);
#else
  return std::nullopt;
#endif
}

std::optional<FileDigest> digestRunningImage(const std::filesystem::path &path,
                                             std::string &errorMessage) {
#if defined(__APPLE__) || defined(__linux__)
  const auto running = runningImage(::getpid());
  const auto holds = [&] {
    struct stat file{};
    return running && !::stat(path.c_str(), &file) &&
           *running == std::pair<std::uint64_t, std::uint64_t>(file.st_dev,
                                                               file.st_ino);
  };
  if (holds())
    if (auto digest = digestFile(path, errorMessage); !digest || holds())
      return digest;
  errorMessage = "'" + path.string() + "' is not the running compiler";
  return std::nullopt;
#else
  return digestFile(path, errorMessage);
#endif
}

} // namespace lang::driver
