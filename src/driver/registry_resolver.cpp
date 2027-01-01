#include "gti/driver/manifest.h"
#include "gti/driver/registry.h"
#include "registry_cache.h"

#include <algorithm>
#include <functional>
#include <set>

namespace lang::driver {
std::map<RegistryPackageKey, RegistrySelection> resolveRegistryPackages(
    const std::vector<RegistryDependency> &roots, const DependencyLock &lock,
    RegistryProvider &registries, bool lockedOnly, bool offline,
    const std::optional<RegistryPackageKey> &preferLatest,
    const std::vector<std::string> &reservedCanonicalNames) {
  struct Requirement {
    std::optional<PackageVersionRequirement> range;
    std::string tag;
    std::string target;
    bool accepts(const PackageVersion &version) const {
      return range ? range->accepts(version) : version.text() == target;
    }
  };
  using Constraints = std::map<RegistryPackageKey, std::vector<Requirement>>;
  using Selected = std::map<RegistryPackageKey, RegistrySelection>;
  // Resolve each mutable name once, independently of solver backtracking.
  std::map<std::pair<RegistryPackageKey, std::string>, std::string> targets;
  const auto constrain = [&](Constraints &constraints,
                             const RegistryDependency &dep) {
    const auto &key = dep.key;
    const auto &tag = dep.requirement;
    auto range = PackageVersionRequirement::parse(tag);
    if ((!range && !validRegistryTag(tag)) ||
        !validRegistryPackage(key.registry, key.package))
      throw RegistryError("GTI-B1710",
                          "Invalid registry package identity or requirement.");
    if (range) {
      auto lower = std::string_view(tag);
      if (!lower.empty() && (lower.front() == '=' || lower.front() == '^' ||
                             lower.front() == '~'))
        lower.remove_prefix(1);
      constraints[key].push_back(
          {range,
           {},
           parsePackageVersion(lower) ? std::string(lower) : std::string{}});
      return;
    }
    auto [it, fresh] = targets.try_emplace({key, tag});
    if (fresh) {
      if (targets.size() > 1024)
        throw RegistryError("GTI-B1721", "Too many registry tag lookups.");
      const auto *entry = lock.findRegistry(key.registry, key.package);
      const bool pinned = entry && std::binary_search(entry->tags.begin(),
                                                      entry->tags.end(), tag);
      if (lockedOnly || offline ||
          (preferLatest && key != *preferLatest && pinned)) {
        if (pinned)
          it->second = entry->version;
      } else {
        auto tags = registries.get(key.registry).tags(key.package, tag);
        if (auto found = tags.find(tag); found != tags.end()) {
          if (!parsePackageVersion(found->second))
            throw RegistryError("GTI-B1714", "Invalid registry tag target.");
          it->second = found->second;
        }
      }
    }
    constraints[key].push_back({std::nullopt, tag, it->second});
  };
  Constraints rootConstraints;
  for (const auto &root : roots) {
    constrain(rootConstraints, root);
    const auto &req = rootConstraints.at(root.key).back();
    if (!lockedOnly && !offline && !req.range && req.target.empty())
      throw RegistryError("GTI-B1711", "Tag '" + req.tag +
                                           "' was not found for '" +
                                           root.key.identity() + "'.");
  }
  std::map<std::pair<RegistryPackageKey, std::string>,
           std::optional<RegistrySelection>>
      metadata;
  std::map<RegistryPackageKey, std::vector<std::string>> available;
  std::map<RegistryPackageKey, RegistryError> deniedListings;
  std::optional<RegistryPackageKey> missing;
  std::size_t metadataBytes = 0;
  const auto getMetadata =
      [&](const RegistryPackageKey &key,
          const std::string &version) -> std::optional<RegistrySelection> {
    const auto cacheKey = std::make_pair(key, version);
    if (auto it = metadata.find(cacheKey); it != metadata.end()) {
      return it->second;
    }
    if (metadata.size() >= 1024) {
      throw RegistryError(
          "GTI-B1721", "Package resolution exceeds its metadata-query budget.");
    }
    const auto *locked = lock.findRegistry(key.registry, key.package);
    auto text = detail::readCachedRegistryMetadata(key, version);
    const bool cached = text.has_value();
    if (!text) {
      if (offline) {
        throw RegistryError("GTI-B1703",
                            "Registry metadata is not cached; run `gti fetch` "
                            "before offline builds or editor analysis.");
      }
      text = registries.get(key.registry).metadata(key.package, version);
    }
    if (!text) {
      if (locked && locked->version == version) {
        throw RegistryError("GTI-B1714", "Locked package metadata is missing "
                                         "or its publication is incomplete.");
      }
      metadata.emplace(cacheKey, std::nullopt);
      return std::nullopt;
    }
    if (locked && locked->version == version &&
        packageChecksum(*text) != locked->metadataChecksum) {
      throw RegistryError("GTI-B1717",
                          "Locked package metadata changed under the same "
                          "version; refusing registry mutation.");
    }
    RegistrySelection selection{parseRegistryMetadata(*text, key, version),
                                *text};
    metadataBytes += text->size();
    if (metadataBytes > 32U * 1024U * 1024U) {
      throw RegistryError(
          "GTI-B1721",
          "Package resolution exceeds its metadata memory budget.");
    }
    if (locked && locked->version == version &&
        selection.metadata.checksum != locked->checksum) {
      throw RegistryError(
          "GTI-B1717",
          "Locked package archive checksum changed under the same version.");
    }
    if (!cached) {
      detail::storeCachedRegistryMetadata(key, version, *text);
    }
    metadata.emplace(cacheKey, selection);
    return selection;
  };
  const auto getVersions =
      [&](const RegistryPackageKey &key) -> const std::vector<std::string> & {
    if (auto it = available.find(key); it != available.end()) {
      return it->second;
    }
    auto versions = registries.get(key.registry).listVersions(key.package);
    // A missing dependency on one candidate is a backtracking failure, not
    // permission to abort before trying an older compatible parent version.
    if (versions.empty()) {
      missing = key;
    }
    if (versions.size() > 10000) {
      throw RegistryError(
          "GTI-B1721", "Registry version count exceeds the bootstrap limit.");
    }
    std::erase_if(versions, [](const auto &version) {
      return !parsePackageVersion(version);
    });
    std::sort(versions.begin(), versions.end(),
              [](const auto &a, const auto &b) {
                const auto comparison =
                    *parsePackageVersion(a) <=> *parsePackageVersion(b);
                return comparison == 0 ? a > b : comparison > 0;
              });
    versions.erase(std::unique(versions.begin(), versions.end()),
                   versions.end());
    return available.emplace(key, std::move(versions)).first->second;
  };
  std::size_t attempts = 0;
  std::function<std::optional<Selected>(Constraints, Selected, bool)> solve;
  solve = [&](Constraints constraints, Selected selected,
              bool onlyLock) -> std::optional<Selected> {
    if (++attempts > 8192 || constraints.size() > 256) {
      throw RegistryError(
          "GTI-B1721",
          "Package resolution exceeds the bounded bootstrap resource limit.");
    }
    for (const auto &[key, selection] : selected) {
      const auto version = *parsePackageVersion(selection.metadata.version);
      for (const auto &range : constraints[key]) {
        if (!range.accepts(version)) {
          return std::nullopt;
        }
      }
    }
    auto next = std::find_if(
        constraints.begin(), constraints.end(),
        [&](const auto &item) { return !selected.contains(item.first); });
    if (preferLatest && !onlyLock && !selected.contains(*preferLatest)) {
      if (auto target = constraints.find(*preferLatest);
          target != constraints.end()) {
        next = target;
      }
    }
    if (next == constraints.end()) {
      std::set<std::string> names;
      for (const auto &name : reservedCanonicalNames) {
        names.insert(portableProjectNameKey(name));
      }
      for (const auto &[key, package] : selected) {
        if (!names.insert(portableProjectNameKey(package.metadata.name))
                 .second) {
          return std::nullopt;
        }
      }
      // Package cycles are an ordinary graph incompatibility. Reject them at
      // the metadata boundary so older acyclic candidates can be considered
      // before any source archive is acquired. The workspace still verifies
      // the final materialized graph independently.
      std::map<RegistryPackageKey, int> colors;
      std::function<bool(const RegistryPackageKey &)> visit =
          [&](const auto &key) {
            if (colors[key] == 1) {
              return false;
            }
            if (colors[key] == 2) {
              return true;
            }
            colors[key] = 1;
            for (const auto &dependency :
                 selected.at(key).metadata.dependencies) {
              if (!visit(dependency.key)) {
                return false;
              }
            }
            colors[key] = 2;
            return true;
          };
      for (const auto &[key, package] : selected) {
        if (!visit(key)) {
          return std::nullopt;
        }
      }
      for (auto &[key, package] : selected) {
        std::set<std::string> tags;
        for (const auto &req : constraints.at(key))
          if (!req.range)
            tags.insert(req.tag);
        package.tags.assign(tags.begin(), tags.end());
      }
      return selected;
    }
    const auto key = next->first;
    const auto tryVersion =
        [&](const std::string &text) -> std::optional<Selected> {
      auto version = parsePackageVersion(text);
      if (!version) {
        return std::nullopt;
      }
      for (const auto &range : next->second) {
        if (!range.accepts(*version)) {
          return std::nullopt;
        }
      }
      auto candidate = getMetadata(key, text);
      if (!candidate) {
        return std::nullopt;
      }
      auto expanded = constraints;
      for (const auto &dep : candidate->metadata.dependencies) {
        constrain(expanded, dep);
      }
      auto assigned = selected;
      assigned.emplace(key, *candidate);
      return solve(std::move(expanded), std::move(assigned), onlyLock);
    };
    const auto *locked = lock.findRegistry(key.registry, key.package);
    for (const auto &req : next->second) {
      if (!req.range) {
        if (req.target.empty() ||
            (onlyLock && (!locked || locked->version != req.target)))
          return std::nullopt;
        return tryVersion(req.target);
      }
    }
    const bool latest = preferLatest && key == *preferLatest && !onlyLock;
    if (locked && !latest) {
      if (auto solution = tryVersion(locked->version)) {
        return solution;
      }
    }
    if (onlyLock) {
      return std::nullopt;
    }
    // A public generic file can be readable even when anonymous enumeration
    // is disabled. Probe only complete versions supplied by this branch's
    // requirements, never tags, guesses, or credentials rejected by Gitea.
    std::vector<std::string> declared;
    const std::vector<std::string> *versions;
    try {
      if (auto denied = deniedListings.find(key);
          denied != deniedListings.end())
        throw denied->second;
      versions = &getVersions(key);
    } catch (const RegistryError &error) {
      if (!error.anonymousListingDenied)
        throw;
      deniedListings.try_emplace(key, error);
      for (const auto &req : next->second)
        if (!req.target.empty())
          declared.push_back(req.target);
      if (declared.empty())
        throw;
      std::sort(declared.begin(), declared.end(),
                [](const auto &a, const auto &b) {
                  return *parsePackageVersion(a) > *parsePackageVersion(b);
                });
      declared.erase(std::unique(declared.begin(), declared.end()),
                     declared.end());
      versions = &declared;
    }
    for (const auto &version : *versions) {
      if (locked && !latest && locked->version == version) {
        continue;
      }
      if (auto solution = tryVersion(version)) {
        return solution;
      }
    }
    return std::nullopt;
  };
  // Fetch prefers a complete existing solution without version discovery.
  // Add instead chooses its requested direct package first, newest-first.
  const bool latestResolution = preferLatest && !lockedOnly && !offline;
  auto solution = solve(rootConstraints, {}, !latestResolution);
  if (!solution && (lockedOnly || offline)) {
    throw RegistryError(
        "GTI-B1701", "gti.lock has no compatible registry dependency closure; "
                     "run `gti fetch` online to resolve the current manifest.");
  }
  if (!solution && !latestResolution) {
    solution = solve(rootConstraints, {}, false);
  }
  if (!solution) {
    if (missing && rootConstraints.contains(*missing)) {
      throw RegistryError(
          "GTI-B1711",
          "Package '" + missing->identity() +
              "' was not found or is not visible in the registry.");
    }
    if (missing)
      throw RegistryError(
          "GTI-B1716",
          "No compatible package graph. Dependency '" + missing->identity() +
              "' was not found or is not visible in the registry.");
    throw RegistryError(
        "GTI-B1716",
        "No compatible package versions satisfy the complete dependency graph; "
        "conflicting requirements cannot share one package version.");
  }
  // Even a forged/incomplete edge list cannot describe another closure while
  // retaining valid per-package metadata and archives.
  if (lockedOnly) {
    for (const auto &[key, selection] : *solution) {
      const auto *entry = lock.findRegistry(key.registry, key.package);
      std::vector<std::string> edges;
      for (const auto &dep : selection.metadata.dependencies) {
        edges.push_back(dep.key.identity() + "@" +
                        solution->at(dep.key).metadata.version);
      }
      std::sort(edges.begin(), edges.end());
      if (!entry || edges != entry->dependencies) {
        throw RegistryError(
            "GTI-B1701", "gti.lock registry dependency edges do not describe "
                         "the selected exact graph; run `gti fetch`.");
      }
    }
  }
  return *solution;
}
} // namespace lang::driver
