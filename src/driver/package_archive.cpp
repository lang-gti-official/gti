#include "gti/driver/registry.h"
#include "package_archive_codec.h"

namespace lang::driver {
std::string encodePackageArchive(std::vector<PackageArchiveEntry> entries) {
  try {
    std::vector<gtipkg::Entry> archive;
    archive.reserve(entries.size());
    for (auto &entry : entries)
      archive.push_back(
          {std::move(entry.path), std::move(entry.contents), entry.executable});
    return gtipkg::encode(std::move(archive));
  } catch (const std::runtime_error &error) {
    throw RegistryError("GTI-B1718", "Rejected package archive: " +
                                         std::string(error.what()) + ".");
  }
}
std::vector<PackageArchiveEntry> decodePackageArchive(std::string_view bytes) {
  try {
    auto decoded = gtipkg::decode(bytes);
    std::vector<PackageArchiveEntry> entries;
    entries.reserve(decoded.size());
    for (auto &entry : decoded)
      entries.push_back(
          {std::move(entry.path), std::move(entry.contents), entry.executable});
    return entries;
  } catch (const std::runtime_error &error) {
    throw RegistryError("GTI-B1718", "Rejected package archive: " +
                                         std::string(error.what()) + ".");
  }
}
} // namespace lang::driver
