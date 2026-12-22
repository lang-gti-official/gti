#include "gti/driver/project_records.h"
#include "sha256.h"

#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <utility>

namespace lang::driver {
namespace {
std::string digest(std::string_view record) {
  Sha256 hash;
  hash.update(record);
  return hash.finishHex();
}
std::atomic<bool> foreign = false;
std::mutex mutex;
std::set<std::filesystem::path> opened, caches;
std::set<std::string, std::less<>> written;
} // namespace

void ProjectRecords::open(const std::filesystem::path &cache) {
  const auto path = cache.lexically_normal();
  const std::scoped_lock lock(mutex);
  caches.insert(path);
  // Compiled packages lie beside the cache and are reused without it. This
  // look is secondary, as the cache can be elsewhere: the guard for packages
  // is the report in findLocalCompiledPackage.
  for (const auto &place : {path, path.parent_path() / "packages"}) {
    if (!opened.insert(place).second)
      continue;
    std::error_code error;
    const auto status = std::filesystem::symlink_status(place, error);
    // An error other than a missing directory leaves the question open.
    if (status.type() != std::filesystem::file_type::not_found)
      foreign = true;
  }
}

void ProjectRecords::wrote(std::string_view record) {
  auto name = digest(record);
  const std::scoped_lock lock(mutex);
  written.insert(std::move(name));
}

void ProjectRecords::read(std::string_view record) {
  if (foreign)
    return;
  const auto name = digest(record);
  const std::scoped_lock lock(mutex);
  if (!written.contains(name))
    foreign = true;
}

bool ProjectRecords::ownOnly() { return !foreign; }

std::filesystem::path ProjectRecords::directory() {
  const std::scoped_lock lock(mutex);
  if (caches.size() != 1)
    return {};
  std::error_code error;
  auto path = std::filesystem::canonical(*caches.begin(), error);
  return error ? std::filesystem::path() : path;
}
} // namespace lang::driver
