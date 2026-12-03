// Registry metadata round-trips publication fields and accepts older packages.
#include "gti/driver/registry.h"
#include "unit_test.h"

#include <iostream>

GTI_UNIT_TEST(package_publication_metadata) {
  using namespace lang::driver;
  RegistryPackageMetadata metadata{.key = {"official", "sample"},
                                   .name = "sample",
                                   .version = "1.0.0",
                                   .checksum = packageChecksum("archive")};
  auto decode = [&](std::string text) {
    return parseRegistryMetadata(text, metadata.key, metadata.version);
  };
  const auto old = decode(renderRegistryMetadata(metadata));
  if (old.description || old.license || old.licenseFile) {
    std::cerr
        << "Absent fields must remain absent for existing publications.\n";
    return 1;
  }
  metadata.description = "A \"quoted\" description\nwith a second line";
  metadata.license = "LicenseRef-Custom OR MIT";
  metadata.licenseFile = "legal/LICENSE";
  const auto decoded = decode(renderRegistryMetadata(metadata));
  if (decoded.description != metadata.description ||
      decoded.license != metadata.license ||
      decoded.licenseFile != metadata.licenseFile) {
    std::cerr
        << "Publication fields must survive TOML serialization exactly.\n";
    return 1;
  }
  for (const auto *field : {"description", "license", "license-file"}) {
    const auto invalid = "registry-version = 1\n[package]\nname = 'sample'\n"
                         "registry-name = 'sample'\nversion = '1.0.0'\n" +
                         std::string(field) +
                         " = 42\n[archive]\nfile = 'source.gtipkg'\n"
                         "checksum = '" +
                         metadata.checksum + "'\n";
    try {
      (void)decode(invalid);
      std::cerr << "Non-string registry metadata must be rejected.\n";
      return 1;
    } catch (const RegistryError &error) {
      if (error.code != "GTI-B1714") {
        return 1;
      }
    }
  }
  return 0;
}
