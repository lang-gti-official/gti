#include "gti/driver/manifest.h"
#include "gti/driver/registry.h"
#include "sha256.h"
#define TOML_EXCEPTIONS 0
#include "toml.hpp"

#include <algorithm>
#include <sstream>

namespace lang::driver {
RegistryError::RegistryError(std::string id, std::string message)
    : std::runtime_error(std::move(message)), code(std::move(id)) {}
std::string RegistryPackageKey::identity() const {
  return registry + ":" + package;
}
bool validRegistryTag(std::string_view tag) {
  const auto letter = [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
  };
  return !tag.empty() && tag.size() <= 64 && letter(tag.front()) &&
         std::all_of(tag.begin(), tag.end(), [&](char c) {
           return letter(c) || (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                  c == '_';
         });
}

std::map<std::string, std::string> Registry::tags(std::string_view,
                                                  std::string_view) {
  throw RegistryError("GTI-B1720",
                      "This registry does not support package tags.");
}
void Registry::setTag(std::string_view, std::string_view, std::string_view) {
  throw RegistryError("GTI-B1720",
                      "This registry does not support package tags.");
}

bool validRegistryName(std::string_view name) {
  return name.size() <= 64 && isPortableProjectName(name) &&
         std::all_of(name.begin(), name.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '-';
         });
}
// Shelf identities qualify a package with exactly one publisher. Each component
// retains the portable registry-name policy; separators and traversal cannot
// enter a registry backend or cache path as unchecked data.
bool validRegistryPackage(std::string_view package) {
  const auto slash = package.find('/');
  if (slash == std::string_view::npos)
    return false;
  return slash <= 63 && package.size() - slash - 1 <= 63 &&
         validRegistryName(package.substr(0, slash)) &&
         validRegistryName(package.substr(slash + 1));
}
bool validRegistryPackage(std::string_view registry, std::string_view package) {
  return validRegistryName(registry) &&
         (registry == "shelf" ? validRegistryPackage(package)
                              : validRegistryName(package));
}
std::string packageChecksum(std::string_view bytes) {
  Sha256 hash;
  hash.update(bytes);
  return "sha256:" + hash.finishHex();
}
bool validPackageChecksum(std::string_view checksum) {
  return checksum.size() == 71 && checksum.starts_with("sha256:") &&
         std::all_of(checksum.begin() + 7, checksum.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

RegistryPackageMetadata parseRegistryMetadata(std::string_view text,
                                              const RegistryPackageKey &key,
                                              std::string_view version) {
  const auto fail = []() -> void {
    throw RegistryError("GTI-B1714",
                        "Malformed or unsupported GTI registry metadata.");
  };
  if (text.size() > 1024U * 1024U) {
    fail();
  }
  auto parsed = toml::parse(text);
  if (!parsed) {
    fail();
  }
  const auto &doc = parsed.table();
  for (const auto &[field, value] : doc) {
    if (field.str() != "registry-version" && field.str() != "package" &&
        field.str() != "archive" && field.str() != "dependencies" &&
        field.str() != "build-dependencies") {
      fail();
    }
  }
  if (!doc["registry-version"].is_integer() ||
      doc["registry-version"].value<std::int64_t>() != 1) {
    fail();
  }
  const auto *package = doc["package"].as_table(),
             *archive = doc["archive"].as_table();
  if (!package || !archive) {
    fail();
  }
  RegistryPackageMetadata result{.key = key};
  const auto string = [&](const toml::table &table, std::string_view field) {
    auto value = table[field].value<std::string>();
    if (!value || value->empty()) {
      fail();
    }
    return *value;
  };
  for (const auto &[field, value] : *package) {
    if (field.str() != "name" && field.str() != "version" &&
        field.str() != "registry-name" && field.str() != "description" &&
        field.str() != "license" && field.str() != "license-file") {
      fail();
    }
  }
  for (const auto &[field, value] : *archive) {
    if (field.str() != "file" && field.str() != "checksum") {
      fail();
    }
  }
  result.name = string(*package, "name");
  result.version = string(*package, "version");
  // Optional for existing registry publications. New publication requirements
  // are enforced by the command before it acquires credentials or uploads.
  for (const auto &[field, destination] :
       {std::pair{"description", &result.description},
        std::pair{"license", &result.license},
        std::pair{"license-file", &result.licenseFile}}) {
    if (package->get(field)) {
      *destination = string(*package, field);
    }
  }
  result.archive = string(*archive, "file");
  result.checksum = string(*archive, "checksum");
  if (!validRegistryPackage(key.registry, key.package) ||
      string(*package, "registry-name") != key.package ||
      result.version != version || !isPortableProjectName(result.name) ||
      !parsePackageVersion(result.version) ||
      result.archive != "source.gtipkg" ||
      !validPackageChecksum(result.checksum)) {
    fail();
  }
  for (bool build : {false, true}) {
    const auto *node = doc.get(build ? "build-dependencies" : "dependencies");
    if (!node)
      continue;
    const auto *deps = node->as_table();
    if (!deps || result.dependencies.size() + deps->size() > 256) {
      fail();
    }
    for (const auto &[alias, value] : *deps) {
      RegistryDependency dep{
          .alias = std::string(alias.str()),
          .key = {.registry = "official", .package = std::string(alias.str())}};
      const auto validAlias = [](std::string_view name) {
        if (name.empty() || name == "std" ||
            (name.front() >= '0' && name.front() <= '9')) {
          return false;
        }
        return std::all_of(name.begin(), name.end(), [](char c) {
          return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_';
        });
      };
      if (!validAlias(dep.alias)) {
        fail();
      }
      if (auto range = value.value<std::string>()) {
        dep.requirement = *range;
      } else if (const auto *table = value.as_table()) {
        for (const auto &[field, item] : *table) {
          if (field.str() != "version" && field.str() != "registry" &&
              field.str() != "package" &&
              (field.str() != "optional" || build)) {
            fail();
          }
        }
        if (const auto *node = table->get("optional")) {
          const auto value = node->value_exact<bool>();
          if (!value)
            fail();
          dep.optional = *value;
        }
        dep.requirement = string(*table, "version");
        if (table->get("registry")) {
          dep.key.registry = string(*table, "registry");
        }
        if (table->get("package")) {
          dep.key.package = string(*table, "package");
        }
      } else {
        fail();
      }
      if (!validRegistryPackage(dep.key.registry, dep.key.package) ||
          (!PackageVersionRequirement::parse(dep.requirement) &&
           !validRegistryTag(dep.requirement))) {
        fail();
      }
      dep.build = build;
      result.dependencies.push_back(std::move(dep));
    }
  }
  return result;
}

std::string renderRegistryMetadata(const RegistryPackageMetadata &metadata) {
  toml::table doc;
  doc.insert("registry-version", 1);
  doc.insert("package", toml::table{{"name", metadata.name},
                                    {"registry-name", metadata.key.package},
                                    {"version", metadata.version}});
  auto &package = *doc["package"].as_table();
  if (metadata.description) {
    package.insert("description", *metadata.description);
  }
  if (metadata.license) {
    package.insert("license", *metadata.license);
  }
  if (metadata.licenseFile) {
    package.insert("license-file", *metadata.licenseFile);
  }
  doc.insert("archive", toml::table{{"file", metadata.archive},
                                    {"checksum", metadata.checksum}});
  toml::table deps, buildDeps;
  for (const auto &dep : metadata.dependencies) {
    toml::table definition{{"version", dep.requirement},
                           {"registry", dep.key.registry},
                           {"package", dep.key.package}};
    if (dep.optional)
      definition.insert("optional", true);
    (dep.build ? buildDeps : deps).insert(dep.alias, std::move(definition));
  }
  doc.insert("dependencies", std::move(deps));
  if (!buildDeps.empty())
    doc.insert("build-dependencies", std::move(buildDeps));
  std::ostringstream output;
  output << doc << '\n';
  return output.str();
}
} // namespace lang::driver
