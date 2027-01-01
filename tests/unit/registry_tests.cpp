#include "../../src/driver/package_archive_codec.h"
#include "gti/driver/artifact.h"
#include "gti/driver/dependencies.h"
#include "gti/driver/manifest.h"
#include "gti/driver/project_facts.h"
#include "gti/driver/registry.h"
#include "unit_test.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <tuple>

namespace {
using namespace lang::driver;
int failures = 0;
void expect(bool value, std::string_view message) {
  if (!value) {
    std::cerr << "FAIL " << message << '\n';
    ++failures;
  }
}
template <class F> void rejects(F operation, std::string_view code) {
  try {
    operation();
    expect(false, "expected registry rejection");
  } catch (const RegistryError &error) {
    expect(error.code == code, std::string("diagnostic ") + error.code +
                                   " instead of " + std::string(code));
  }
}
void write(const std::filesystem::path &path, std::string_view text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output << text;
}
struct Temporary {
  std::filesystem::path root = temporaryArtifactPath("registry-test", ".dir");
  Temporary() { std::filesystem::create_directory(root); }
  ~Temporary() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
};
void env(std::string value) {
#if defined(_WIN32)
  _putenv_s("GTI_PACKAGE_CACHE", value.c_str());
#else
  setenv("GTI_PACKAGE_CACHE", value.c_str(), 1);
#endif
}
struct FakeRegistry : Registry {
  std::map<std::string, std::map<std::string, std::string>> data;
  std::map<std::string, std::string> archives;
  int lists = 0, downloads = 0;
  std::vector<std::string> listVersions(std::string_view name) override {
    ++lists;
    std::vector<std::string> result;
    for (const auto &[version, text] : data[std::string(name)]) {
      result.push_back(version);
    }
    return result;
  }
  std::optional<std::string> metadata(std::string_view name,
                                      std::string_view version) override {
    auto &versions = data[std::string(name)];
    auto it = versions.find(std::string(version));
    return it == versions.end() || it->second.empty()
               ? std::nullopt
               : std::optional<std::string>(it->second);
  }
  std::string archive(std::string_view name, std::string_view version,
                      std::string_view) override {
    ++downloads;
    return archives.at(std::string(name) + "@" + std::string(version));
  }
  void publish(std::string_view, std::string_view, std::string_view,
               std::string_view) override {
    expect(false, "resolver must not publish");
  }
  void seed(std::string name, std::string version,
            std::vector<RegistryDependency> dependencies = {},
            std::string_view extraManifest = {}) {
    RegistryPackageMetadata meta{.key = {"official", name},
                                 .name = "gti-" + name,
                                 .version = version,
                                 .dependencies = dependencies};
    std::string manifest = "manifest-version = 1\n[package]\nname = \"gti-" +
                           name + "\"\nversion = \"" + version + "\"\n";
    if (!dependencies.empty()) {
      manifest += "[dependencies]\n";
      for (const auto &dep : dependencies) {
        manifest += dep.alias + " = {version = \"" + dep.requirement +
                    "\", package = \"" + dep.key.package + "\", registry = \"" +
                    dep.key.registry + "\"" +
                    (dep.optional ? ", optional = true" : "") + "}\n";
      }
    }
    manifest += extraManifest;
    auto bytes = encodePackageArchive(
        {{"gti.toml", manifest},
         {"src/unit.gti", "namespace test { int answer() { return 42; } }\n"}});
    meta.checksum = packageChecksum(bytes);
    archives[name + "@" + version] = bytes;
    data[name][version] = renderRegistryMetadata(meta);
  }
};
struct FakeProvider : RegistryProvider {
  FakeRegistry fake;
  Registry &get(std::string_view name) override {
    expect(name == "official" || name == "shelf", "logical registry identity");
    return fake;
  }
};
RegistryDependency dep(std::string name, std::string requirement) {
  return {name, {"official", name}, requirement};
}
void testSemver() {
  for (auto value :
       {"0.1.0", "2.3.4-alpha.1+build.02", "18446744073709551615.0.0"}) {
    expect(parsePackageVersion(value).has_value(), value);
  }
  for (auto value : {"01.0.0", "1.2", "1.2.3-alpha.01", "1.2.3+", "1.2.3.4",
                     "18446744073709551616.0.0", " 1.2.3"}) {
    expect(!parsePackageVersion(value), value);
  }
  const std::vector<std::string> ordered = {
      "1.0.0-alpha",  "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta",
      "1.0.0-beta.2", "1.0.0-beta.11", "1.0.0-rc.1",       "1.0.0"};
  for (std::size_t i = 1; i < ordered.size(); ++i) {
    expect(*parsePackageVersion(ordered[i - 1]) <
               *parsePackageVersion(ordered[i]),
           "SemVer prerelease ordering");
  }
  expect(*parsePackageVersion("1.0.0+one") == *parsePackageVersion("1.0.0+two"),
         "build metadata does not affect precedence");
  for (const auto &[range, yes, no] :
       std::vector<std::tuple<std::string, std::string, std::string>>{
           {"^0.2.1", "0.2.99", "0.3.0"},
           {"^0.0.3", "0.0.3", "0.0.4"},
           {"^0.0", "0.0.9", "0.1.0"},
           {"^0", "0.9.0", "1.0.0"},
           {"1.3", "1.9.0", "2.0.0"},
           {"~1.2", "1.2.99", "1.3.0"},
           {"=1.2.3", "1.2.3", "1.2.4"},
           {"*", "7.0.0", "7.0.0-beta"},
           {"^1.0.0-beta.1", "1.0.0-beta.2", "1.1.0-beta"}}) {
    auto req = PackageVersionRequirement::parse(range);
    expect(req && req->accepts(*parsePackageVersion(yes)) &&
               !req->accepts(*parsePackageVersion(no)),
           range);
  }
  for (auto value :
       {"", "^", "=1.2", "1.x", ">=1.0", "^18446744073709551615.0.0"}) {
    expect(!PackageVersionRequirement::parse(value), value);
  }
}
void testOptionalRegistryEdges(const std::filesystem::path &cache) {
  env(cache.string());
  FakeProvider provider;
  auto optional = dep("helper", "^1");
  optional.optional = true;
  provider.fake.seed("app", "1.0.0", {optional});
  const auto roots = std::vector{dep("app", "^1")};
  auto active = resolveRegistryPackages(roots, {}, provider, false, false);
  expect(active.size() == 1 &&
             active.begin()->second.metadata.dependencies.front().optional,
         "inactive dependency keeps metadata without adding a solver root");
  provider.fake.seed("helper", "1.0.0");
  auto full = resolveRegistryPackages(roots, {}, provider, false, false,
                                      std::nullopt, {}, true);
  expect(full.size() == 2, "lock resolution includes optional edges");
  DependencyLock lock;
  for (const auto &[key, selection] : full) {
    auto entry = materializeRegistryPackage(
        selection, provider,
        {.allowAcquisition = true, .allowMaterialization = true});
    for (const auto &child : selection.metadata.dependencies)
      entry.dependencies.push_back(child.key.identity() + "@" +
                                   full.at(child.key).metadata.version);
    lock.registryPackages.push_back(std::move(entry));
  }
  auto offline = resolveRegistryPackages(roots, lock, provider, true, true);
  expect(offline.size() == 1,
         "ordinary offline resolution validates the union lock");
  auto missing = lock;
  std::erase_if(missing.registryPackages,
                [](const auto &entry) { return entry.package == "helper"; });
  rejects(
      [&] {
        (void)resolveRegistryPackages(roots, missing, provider, true, true);
      },
      "GTI-B1701");
}

void testResolution(const std::filesystem::path &cache) {
  env(cache.string());
  FakeProvider provider;
  provider.fake.seed("c", "2.0.0");
  provider.fake.seed("c", "2.1.0");
  provider.fake.seed("b", "1.0.0", {dep("c", "^2.0")});
  provider.fake.seed("a", "0.1.0", {dep("b", "^1.0")});
  provider.fake.seed("a", "0.2.0", {dep("b", "^1.0")});
  provider.fake.data["a"]["0.3.0"] =
      ""; // An interrupted publication has no final metadata.
  auto graph =
      resolveRegistryPackages({dep("a", "*")}, {}, provider, false, false);
  expect(graph.size() == 3 &&
             graph.at({"official", "a"}).metadata.version == "0.2.0" &&
             graph.at({"official", "c"}).metadata.version == "2.1.0",
         "latest stable complete metadata closure");
  expect(provider.fake.downloads == 0,
         "version solving never fetches archives");
  DependencyLock lock;
  for (const auto &[key, selection] : graph) {
    auto entry = materializeRegistryPackage(
        selection, provider,
        {.allowAcquisition = true, .allowMaterialization = true});
    for (const auto &child : selection.metadata.dependencies) {
      entry.dependencies.push_back(child.key.identity() + "@" +
                                   graph.at(child.key).metadata.version);
    }
    lock.registryPackages.push_back(entry);
  }
  const auto lists = provider.fake.lists;
  provider.fake.seed("c", "2.9.0");
  auto same =
      resolveRegistryPackages({dep("a", "*")}, lock, provider, true, true);
  expect(same.at({"official", "c"}).metadata.version == "2.1.0" &&
             provider.fake.lists == lists,
         "lock closure wins offline without discovery");
  auto upgraded = resolveRegistryPackages({dep("a", "*"), dep("c", "*")}, lock,
                                          provider, false, false,
                                          RegistryPackageKey{"official", "c"});
  expect(upgraded.at({"official", "c"}).metadata.version == "2.9.0",
         "add selects the latest compatible direct version instead of an older "
         "transitive lock");
  auto forged = lock;
  forged.registryPackages.front().dependencies = {"official:unknown@9.0.0"};
  rejects(
      [&] {
        (void)resolveRegistryPackages({dep("a", "*")}, forged, provider, true,
                                      true);
      },
      "GTI-B1701");
  rejects(
      [&] {
        (void)resolveRegistryPackages({dep("a", "^0.2"), dep("c", "=3.0.0")},
                                      {}, provider, false, false);
      },
      "GTI-B1716");
  provider.fake.seed("branch", "1.0.0", {dep("c", "^2.0")});
  provider.fake.seed("branch", "1.1.0", {dep("c", "^3.0")});
  provider.fake.seed("branch", "1.2.0", {dep("missing_transitive", "^1.0")});
  auto backtrack = resolveRegistryPackages(
      {dep("branch", "^1"), dep("c", "^2")}, {}, provider, false, false);
  expect(backtrack.at({"official", "branch"}).metadata.version == "1.0.0",
         "backtrack across feature-compatible complete graphs");
  provider.fake.seed("cyclic", "1.0.0");
  provider.fake.seed("cyclic", "1.1.0", {dep("cyclic", "^1")});
  auto acyclic = resolveRegistryPackages({dep("cyclic", "^1")}, {}, provider,
                                         false, false);
  expect(acyclic.at({"official", "cyclic"}).metadata.version == "1.0.0",
         "a cyclic latest candidate does not prevent acyclic older resolution");
  rejects(
      [&] {
        (void)resolveRegistryPackages({dep("a", "*")}, {}, provider, false,
                                      false, std::nullopt, {"gti-a"});
      },
      "GTI-B1716");
  rejects(
      [&] {
        (void)resolveRegistryPackages({dep("missing", "^1")}, {}, provider,
                                      false, false);
      },
      "GTI-B1711");
  const auto rendered = renderDependencyLock(lock);
  expect(rendered.find("lock-version = 2") != rendered.npos &&
             rendered.find("git.internal") == rendered.npos,
         "logical registry lock identity");
  Temporary project;
  write(project.root / "gti.lock", rendered);
  auto loaded = loadDependencyLock(project.root);
  expect(loaded.succeeded() && renderDependencyLock(loaded.lock) == rendered,
         "registry lock deterministic round trip");
  write(project.root / "gti.toml",
        "manifest-version = 1\n[package]\nname = \"consumer\"\nversion = "
        "\"0.1.0\"\n[dependencies]\na = \"*\"\n");
  std::filesystem::create_directory(project.root / "src");
  auto facts = resolveProjectFacts(project.root);
  expect(facts.succeeded() && facts.facts->packages().size() == 4 &&
             facts.facts->findPackage("gti-a@0.2.0")
                 ->sourceIdentity->starts_with("registry+official:a@0.2.0"),
         "read-only project facts include registry packages");
  auto entry = lock.registryPackages.front();
  auto source = registryPackageSource(entry);
  std::filesystem::remove_all(source);
  const auto missingFacts = resolveProjectFacts(project.root);
  expect(!missingFacts.succeeded() && !std::filesystem::exists(source),
         "read-only facts do not unpack cached archives");
  (void)materializeRegistryPackage(graph.at({entry.registry, entry.package}),
                                   provider, {.allowMaterialization = true},
                                   &entry);
  expect(registrySourceDisplayPath((source / "src/unit.gti").string()) ==
             "gti-a@0.2.0/src/unit.gti",
         "a cached package source is shown by package name and version");
  expect(!registrySourceDisplayPath(source.string()) &&
             !registrySourceDisplayPath(
                 (project.root / "src/unit.gti").string()) &&
             !registrySourceDisplayPath("src/unit.gti") &&
             !registrySourceDisplayPath(
                 (source / ".." / ".." / "src/unit.gti").string()),
         "other paths keep their own spelling");
  write(source / "src/unit.gti", "changed");
  rejects(
      [&] {
        (void)materializeRegistryPackage(
            graph.at({entry.registry, entry.package}), provider, {}, &entry);
      },
      "GTI-B1717");
}
void testUnsupportedRegistryField(const std::filesystem::path &cache) {
  env(cache.string());
  FakeProvider provider;
  provider.fake.seed("other", "1.0.0");
  provider.fake.seed("widgets", "1.2.3", {},
                     "[[package.native.platforms]]\nos = 'macos'\n"
                     "future-setting = ['not-for-display']\n");
  const auto graph = resolveRegistryPackages(
      {dep("other", "*"), dep("widgets", "*")}, {}, provider, false, false);
  DependencyLock lock;
  for (const auto &[key, selection] : graph) {
    if (key.package == "other") {
      lock.registryPackages.push_back(materializeRegistryPackage(
          selection, provider,
          {.allowAcquisition = true, .allowMaterialization = true}));
      continue;
    }
    rejects(
        [&] {
          (void)materializeRegistryPackage(
              selection, provider,
              {.allowAcquisition = true, .allowMaterialization = true});
        },
        "GTI-B1714");
    // Model a cache already populated by a newer toolchain.
    const auto &meta = selection.metadata;
    auto &entry = lock.registryPackages.emplace_back(LockedRegistryPackage{
        .name = meta.name,
        .version = meta.version,
        .registry = key.registry,
        .package = key.package,
        .checksum = meta.checksum,
        .metadataChecksum = packageChecksum(selection.metadataText)});
    const auto source = registryPackageSource(entry);
    expect(!std::filesystem::exists(source),
           "invalid package was not published");
    for (const auto &file :
         decodePackageArchive(provider.fake.archives.at("widgets@1.2.3")))
      write(source / file.path, file.contents);
  }
  Temporary project;
  write(project.root / "gti.lock", renderDependencyLock(lock));
  write(
      project.root / "gti.toml",
      "manifest-version = 1\n[package]\nname = 'consumer'\nversion = '0.1.0'\n"
      "[dependencies]\nother = '*'\nui = {package = 'widgets', version = "
      "'*'}\n");
  std::filesystem::create_directory(project.root / "src");
  const auto facts = resolveProjectFacts(project.root);
  expect(!facts.succeeded() && facts.diagnostics.size() == 1,
         "reject unsupported archive field");
  if (facts.diagnostics.empty())
    return;
  const auto &error = facts.diagnostics.front();
  expect(error.code == "GTI-B1714" && error.primary.line == 7 &&
             error.message.contains("widgets@1.2.3/gti.toml:7") &&
             error.message.contains(
                 "Unknown native platform field 'future-setting'") &&
             !error.message.contains("not-for-display") &&
             error.hints.size() == 1 &&
             error.hints.front().contains("toolchain") &&
             !error.hints.front().contains("gti fetch"),
         "name the package and unsupported field at the matching alias with "
         "toolchain guidance");
}
void testMetadataAndDeclarations() {
  FakeProvider provider;
  provider.fake.seed("fixture", "1.2.3", {dep("helper", "^0.2")});
  const auto text = provider.fake.data.at("fixture").at("1.2.3");
  const RegistryPackageKey key{"official", "fixture"};
  const auto parsed = parseRegistryMetadata(text, key, "1.2.3");
  expect(parsed.name == "gti-fixture" && parsed.dependencies.size() == 1 &&
             renderRegistryMetadata(parsed) == text,
         "metadata round trip preserves canonical/public identity and edges");
  for (const auto &[from, to] :
       std::vector<std::pair<std::string, std::string>>{
           {"registry-version = 1", "registry-version = 2"},
           {"registry-version = 1", "registry-version = 1.0"},
           {"source.gtipkg", "../source.gtipkg"},
           {"sha256:", "SHA256:"},
           {"registry-name = 'fixture'", "registry-name = 'different'"}}) {
    auto malformed = text;
    const auto start = malformed.find(from);
    expect(start != malformed.npos, "metadata mutation finds expected field");
    if (start != malformed.npos) {
      malformed.replace(start, from.size(), to);
      rejects([&] { (void)parseRegistryMetadata(malformed, key, "1.2.3"); },
              "GTI-B1714");
    }
  }
  rejects(
      [&] {
        (void)parseRegistryMetadata("unexpected = true\n" + text, key, "1.2.3");
      },
      "GTI-B1714");
  rejects([&] { (void)parseRegistryMetadata(text, key, "1.2.4"); },
          "GTI-B1714");
  Temporary project;
  const std::string prefix =
      "manifest-version = 1\n[package]\nname = \"consumer\"\nversion = "
      "\"0.1.0\"\n[dependencies]\n";
  for (auto declaration : {"helper = \"^0.2\"\n", "helper = \"not-a-range\"\n",
                           "Local = {version = \"~1.2\", package = \"helper\", "
                           "registry = \"alternate\"}\n"}) {
    write(project.root / "gti.toml", prefix + declaration);
    auto result = loadProjectManifest(project.root / "gti.toml");
    expect(
        result.succeeded() && result.manifest->dependencies().size() == 1 &&
            result.manifest->dependencies().front().registry.has_value(),
        "short and renamed registry declarations are ordinary manifest data");
  }
  for (auto declaration :
       {"helper = \"bad/tag\"\n",
        "helper = {version = \"^1\", path = \"src\"}\n",
        "helper = {version = \"^1\", registry = 123}\n",
        "helper = {version = true}\n",
        "helper = {version = \"^1\", package = \"../bad\"}\n"}) {
    write(project.root / "gti.toml", prefix + declaration);
    auto result = loadProjectManifest(project.root / "gti.toml");
    expect(!result.succeeded() && !result.diagnostics.empty(),
           "invalid and hybrid dependency declarations are rejected");
    expect(std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                       [&](const auto &diagnostic) {
                         return diagnostic.primary.source ==
                                    std::filesystem::weakly_canonical(
                                        project.root / "gti.toml")
                                        .string() &&
                                diagnostic.primary.end >
                                    diagnostic.primary.start;
                       }),
           "manifest registry diagnostics preserve an actionable source span");
  }
}
void testShelfIdentity(const std::filesystem::path &cache) {
  env(cache.string());
  expect(validRegistryPackage("acme/http") &&
             validRegistryPackage("shelf", "acme/http") &&
             validRegistryPackage("official", "http"),
         "publisher package and legacy registry identities");
  for (std::string_view bad :
       {"", "acme", "/http", "acme/", "acme/http/extra", "../http",
        "acme/../http", "Acme/http", "acme/Http", "acme\\http", "acme//http"})
    expect(!validRegistryPackage(bad), "reject unsafe publisher identity");
  expect(!validRegistryPackage("shelf", "http") &&
             !validRegistryPackage("official", "acme/http") &&
             !validRegistryPackage("gitea", "acme/http"),
         "registry backend determines package identity shape");

  Temporary project;
  const std::string prefix =
      "manifest-version = 1\n[package]\nname = 'consumer'\n"
      "version = '0.1.0'\n[dependencies]\n";
  write(project.root / "gti.toml",
        prefix + "web = { version = '^1', registry = 'shelf', "
                 "package = 'acme/http' }\n");
  auto declared = loadProjectManifest(project.root / "gti.toml");
  expect(declared.succeeded() &&
             declared.manifest->dependencies().front().alias == "web" &&
             declared.manifest->dependencies().front().registry->package ==
                 "acme/http",
         "explicit include alias retains publisher package identity");
  for (const auto &declaration :
       {"web = { version = '^1', registry = 'shelf', package = 'http' }\n",
        "web = { version = '^1', package = 'acme/http' }\n",
        "web = { version = '^1', registry = 'gitea', package = 'acme/http' }\n",
        "web = { version = '^1', registry = 'shelf', package = '../http' "
        "}\n"}) {
    write(project.root / "gti.toml", prefix + declaration);
    expect(!loadProjectManifest(project.root / "gti.toml").succeeded(),
           "manifest rejects package identity outside registry policy");
  }

  FakeProvider provider;
  const auto seed = [&](std::string package, std::string name,
                        std::vector<RegistryDependency> dependencies) {
    RegistryPackageMetadata metadata{.key = {"shelf", package},
                                     .name = name,
                                     .version = "1.0.0",
                                     .dependencies = dependencies};
    std::string manifest = "manifest-version = 1\n[package]\nname = '" + name +
                           "'\nversion = '1.0.0'\n";
    if (!dependencies.empty()) {
      manifest += "[dependencies]\n";
      for (const auto &dependency : dependencies)
        manifest += dependency.alias + " = { version = '" +
                    dependency.requirement +
                    "', registry = 'shelf', package = '" +
                    dependency.key.package + "' }\n";
    }
    auto archive = encodePackageArchive(
        {{"gti.toml", manifest}, {"src/unit.gti", "namespace test {}\n"}});
    metadata.checksum = packageChecksum(archive);
    provider.fake.archives[package + "@1.0.0"] = archive;
    provider.fake.data[package]["1.0.0"] = renderRegistryMetadata(metadata);
  };
  seed("acme/http", "acme-http", {{"wire", {"shelf", "acme/wire"}, "^1"}});
  seed("acme/wire", "acme-wire", {});
  seed("other/http", "other-http", {});
  auto roots =
      std::vector<RegistryDependency>{{"web", {"shelf", "acme/http"}, "^1"},
                                      {"other", {"shelf", "other/http"}, "^1"}};
  auto graph = resolveRegistryPackages(roots, {}, provider, false, false);
  expect(graph.size() == 3 &&
             graph.at({"shelf", "acme/http"})
                     .metadata.dependencies.front()
                     .key.package == "acme/wire" &&
             graph.contains({"shelf", "other/http"}),
         "resolver keeps publishers distinct and follows transitive aliases");
  const auto first =
      registryPackageCache({"shelf", "acme/http"}, "1.0.0",
                           graph.at({"shelf", "acme/http"}).metadata.checksum);
  const auto second =
      registryPackageCache({"shelf", "other/http"}, "1.0.0",
                           graph.at({"shelf", "other/http"}).metadata.checksum);
  const auto cacheFrame = first.parent_path().filename().string();
  expect(first != second && cacheFrame.find("acme") == std::string::npos &&
             cacheFrame.find("http") == std::string::npos,
         "cache paths frame publisher identity without path segments");
  DependencyLock lock;
  for (const auto &[key, selection] : graph) {
    auto entry = materializeRegistryPackage(
        selection, provider,
        {.allowAcquisition = true, .allowMaterialization = true});
    for (const auto &dependency : selection.metadata.dependencies)
      entry.dependencies.push_back(dependency.key.identity() + "@1.0.0");
    lock.registryPackages.push_back(std::move(entry));
  }
  write(project.root / "gti.lock", renderDependencyLock(lock));
  auto loaded = loadDependencyLock(project.root);
  expect(loaded.succeeded() && loaded.lock.registryPackages.size() == 3 &&
             loaded.lock.findRegistry("shelf", "acme/http") != nullptr,
         "publisher package survives lockfile round trip");
  if (loaded.succeeded()) {
    auto offline =
        resolveRegistryPackages(roots, loaded.lock, provider, true, true);
    expect(offline.size() == 3, "publisher graph resolves from lock offline");
  }
  rejects(
      [&] {
        (void)registryPackageCache(
            {"shelf", "../http"}, "1.0.0",
            graph.at({"shelf", "acme/http"}).metadata.checksum);
      },
      "GTI-B1722");
  auto forged = renderDependencyLock(lock);
  auto position = forged.find("acme/http");
  expect(position != forged.npos, "lock fixture contains publisher identity");
  if (position != forged.npos) {
    forged.replace(position, std::string("acme/http").size(), "../http");
    write(project.root / "gti.lock", forged);
    expect(!loadDependencyLock(project.root).succeeded(),
           "lockfile rejects traversal package identity");
  }
}
void testArchives() {
  std::vector<PackageArchiveEntry> entries{
      {"src/a.gti", std::string("a\0b", 3), true},
      {"gti.toml", "manifest-version = 1\n"}};
  auto archive = encodePackageArchive(entries);
  std::reverse(entries.begin(), entries.end());
  expect(archive.starts_with("GTIPKG2\n"), "new package archives use v2");
  expect(archive == encodePackageArchive(entries),
         "deterministic source archive independent of inventory order");
  lang::driver::Sha256 emptyHash;
  expect(emptyHash.finishHex() ==
             "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
         "SHA-256 empty known answer");
  lang::driver::Sha256 abcHash;
  abcHash.update("abc");
  expect(abcHash.finishHex() ==
             "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
         "SHA-256 abc known answer");
  std::vector<PackageArchiveEntry> compressible{
      {"gti.toml", "manifest-version = 1\n"},
      {"src/long.gti", std::string(8192, 'x')}};
  auto compressed = encodePackageArchive(compressible);
  expect(compressed.size() < 1024 &&
             decodePackageArchive(compressed)[1].contents.size() == 8192,
         "LZ4 archive compression and round trip");
  auto corruptedDigest = compressed;
  corruptedDigest[57] ^= 1;
  rejects([&] { (void)decodePackageArchive(corruptedDigest); }, "GTI-B1718");
  auto corruptedData = compressed;
  corruptedData.back() ^= 1;
  rejects([&] { (void)decodePackageArchive(corruptedData); }, "GTI-B1718");
  auto badOffset = compressed;
  badOffset[32] = 1;
  rejects([&] { (void)decodePackageArchive(badOffset); }, "GTI-B1718");
  auto badFlags = compressed;
  badFlags[56] = 4;
  rejects([&] { (void)decodePackageArchive(badFlags); }, "GTI-B1718");
  auto badCompression = archive;
  badCompression[56] = 2;
  rejects([&] { (void)decodePackageArchive(badCompression); }, "GTI-B1718");
  try {
    (void)gtipkg::detail::lz4Decompress(std::string("\x00\x01\x00", 3), 4);
    expect(false, "short malformed LZ4 block rejected");
  } catch (const std::runtime_error &) {
  }
  auto legacy = std::string("GTIPKG1\n");
  auto put = [&](std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
      legacy += static_cast<char>((value >> (8 * i)) & 255);
  };
  put(2, 4);
  for (const auto &entry : entries) {
    put(entry.path.size(), 4);
    put(entry.contents.size(), 8);
    put(entry.executable, 1);
    legacy += entry.path;
    legacy += entry.contents;
  }
  expect(decodePackageArchive(legacy).size() == 2,
         "legacy v1 package archive remains readable");
  expect(decodePackageArchive(archive).size() == 2 &&
             decodePackageArchive(archive)[1].contents.size() == 3,
         "bounded binary archive round trip");
  for (auto path : {"../secret", "/absolute", "C:/outside", "src/../../secret",
                    "src\\evil", ".git/config", ".env", "build/output",
                    "src/CON.h", "a/", "src/trailing."}) {
    rejects([&] { (void)encodePackageArchive({{"gti.toml", ""}, {path, ""}}); },
            "GTI-B1718");
  }
  rejects(
      [&] {
        (void)encodePackageArchive(
            {{"gti.toml", ""}, {"src/A", ""}, {"src/a", ""}});
      },
      "GTI-B1718");
  rejects(
      [&] {
        (void)encodePackageArchive(
            {{"gti.toml", ""}, {"src/a", ""}, {"SRC/b", ""}});
      },
      "GTI-B1718");
  rejects(
      [&] {
        (void)encodePackageArchive(
            {{"gti.toml", ""}, {"src", ""}, {"src/a", ""}});
      },
      "GTI-B1718");
  rejects(
      [&] {
        (void)encodePackageArchive(
            {{"gti.toml", ""}, {"a/b/c", ""}, {"a/b-other", ""}, {"a/B", ""}});
      },
      "GTI-B1718");
  rejects([&] { (void)decodePackageArchive(archive + "trailing"); },
          "GTI-B1718");
  for (std::size_t end = 0; end < archive.size(); ++end) {
    rejects(
        [&] {
          (void)decodePackageArchive(std::string_view(archive).substr(0, end));
        },
        "GTI-B1718");
  }
}
void testCheckoutChecksum(const std::filesystem::path &root) {
  std::string block(64 * 1024, '\0');
  write(root / "dir/full.bin", block);
  write(root / "empty", "");
  block.push_back(static_cast<char>(0x80));
  write(root / "tail.bin", block);
  std::string error;
  expect(
      checkoutChecksum(root, error) ==
          "sha256:"
          "a611c7ace82b5c8adf2fc798da3bbe5a6ec3b05e74655fa0fd42b8b451e053fe",
      "locked dependency checksum frames empty and multi-block binary files");
}
} // namespace
GTI_UNIT_TEST(package_registry_model) {
  Temporary temporary;
  const char *old = std::getenv("GTI_PACKAGE_CACHE");
  const std::string saved = old ? old : "";
  testSemver();
  testMetadataAndDeclarations();
  testShelfIdentity(temporary.root / "shelf-cache");
  testArchives();
  testCheckoutChecksum(temporary.root / "checkout");
  testResolution(temporary.root / "cache");
  testOptionalRegistryEdges(temporary.root / "optional-cache");
  testUnsupportedRegistryField(temporary.root / "fields");
  env(saved);
  return failures == 0 ? 0 : 1;
}
