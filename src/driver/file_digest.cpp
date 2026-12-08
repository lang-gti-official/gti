#include "file_digest.h"
#include "gti/build_inputs.h"
#include <array>
#include <fstream>
#include <map>
#include <mutex>
#include <string_view>
#if defined(__APPLE__)
#include "sha256.h"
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
  auto digest = digestFile(path, errorMessage);
  if (digest)
    digests.emplace(path, *digest);
  return digest;
}

} // namespace lang::driver
