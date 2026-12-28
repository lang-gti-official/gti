#include "../../src/driver/compiled_module_archive.h"
#include "../../src/driver/sha256.h"
#include "gti/compiled_interface_names.h"
#include "gti/driver/library_bundle.h"
#include "gti/region_relations.h"
#include "unit_test.h"
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>
using lang::determinedRegionRelations;
using namespace lang::driver;
namespace {
void expect(bool value, const char *why) {
  if (!value) {
    std::cerr << why << '\n';
    std::exit(1);
  }
}
void rejects(const std::function<void()> &f, LibraryBundleErrorKind kind) {
  try {
    f();
  } catch (const LibraryBundleError &e) {
    expect(e.kind() == kind, e.what());
    return;
  }
  expect(false, "accepted invalid bundle");
}
std::string hash(std::string_view bytes) {
  Sha256 h;
  h.update(bytes);
  return h.finishHex();
}
void seal(std::string &bytes) {
  bytes.resize(bytes.size() - 64);
  bytes += hash(bytes);
}
void put(std::string &s, std::size_t offset, std::uint32_t value) {
  for (unsigned i = 0; i < 4; ++i)
    s[offset + i] = static_cast<char>((value >> (8 * i)) & 255);
}
} // namespace
GTI_UNIT_TEST(library_bundle) {
  using K = LibraryBundleErrorKind;
  expect(hash("abc") ==
             "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
         "SHA-256 known vector");
  // A digest can be inspected mid-stream while its partial block remains live.
  std::string binary(257, '\0');
  for (std::size_t i = 0; i < binary.size(); ++i)
    binary[i] = static_cast<char>(i % 251);
  Sha256 stream;
  stream.update(std::string_view(binary).substr(0, 60));
  expect(stream.finishHex() ==
             "0ddde28e40838ef6f9853e887f597d6adb5f40eb35d5763c52e1e64d8ba3bfff",
         "snapshot before the block boundary");
  stream.update(std::string_view(binary).substr(60, 7));
  stream.update({});
  stream.update(std::string_view(binary).substr(67));
  expect(stream.finishHex() ==
             "a2c6cad2ffa699b14538231fef914f45d30440389e6f8d79091efba836165a2b",
         "chunked digest after a snapshot, including binary data");
  LibraryBundle b{
      {hash("compiler"), "aarch64-apple-darwin", hash("config"),
       hash("runtime"), hash("package:target"), hash("sources")},
      {{hash("dep-b"), hash("bundle-b")}, {hash("dep-a"), hash("bundle-a")}},
      {{"z.o", std::string("\0\xff\n", 3)}, {"a.o", "object"}}};
  auto bytes = encodeLibraryBundle(b);
  expect(bytes.substr(0, 8) == "GTILIB\r\n" && bytes[8] == 2 && bytes[12] == 1,
         "documented magic and version framing");
  expect(hash(bytes) ==
             "40665626934f08e2a7f617b6fb9b60fbc6f711ce64f0ec83733003d4fc80457a",
         "independent wire-format golden digest");
  auto decoded = decodeLibraryBundle(bytes);
  expect(decoded.identity == b.identity &&
             decoded.objects.front().name == "a.o" &&
             decoded.objects.back().bytes == b.objects.front().bytes,
         "round trip binary data");
  expect(encodeLibraryBundle(decoded) == bytes, "canonical round trip");
  std::reverse(b.objects.begin(), b.objects.end());
  std::reverse(b.dependencies.begin(), b.dependencies.end());
  expect(encodeLibraryBundle(b) == bytes, "input order independence");
  requireLibraryBundleCompatibility(decoded, b.identity, b.dependencies);
  for (int field = 0; field < 6; ++field) {
    auto id = b.identity;
    std::string *fields[] = {&id.toolchain, &id.target,  &id.configuration,
                             &id.runtime,   &id.library, &id.sources};
    *fields[field] = field == 1 ? "x86_64-unknown-linux-gnu" : hash("changed");
    rejects(
        [&] { requireLibraryBundleCompatibility(decoded, id, b.dependencies); },
        K::Incompatible);
  }
  auto deps = b.dependencies;
  deps.front().bundle = hash("changed");
  rejects([&] { requireLibraryBundleCompatibility(decoded, b.identity, deps); },
          K::Incompatible);
  rejects([&] { requireLibraryBundleCompatibility(decoded, b.identity, {}); },
          K::Incompatible);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    try {
      (void)decodeLibraryBundle(std::string_view(bytes).substr(0, i));
    } catch (const LibraryBundleError &) {
      continue;
    }
    expect(false, "truncation accepted");
  }
  for (std::size_t i = 16; i < bytes.size(); ++i) {
    auto bad = bytes;
    bad[i] ^= 1;
    rejects([&] { (void)decodeLibraryBundle(bad); }, K::Integrity);
  }
  for (auto offset : {8U, 12U}) {
    auto bad = bytes;
    put(bad, offset, 99);
    seal(bad);
    rejects([&] { (void)decodeLibraryBundle(bad); }, K::UnsupportedVersion);
  }
  auto bad = bytes;
  bad[0] = 'X';
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::InvalidFormat);
  bad = bytes;
  put(bad, 16, 0xffffffffU);
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::ResourceLimit);
  // Header, six identity fields and interface metadata precede dependencies.
  std::size_t depOffset = 16 + 6 * 4 + 5 * 64 + b.identity.target.size() + 4 +
                          b.interfaceMetadata.size();
  bad = bytes;
  put(bad, depOffset, 4097);
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::ResourceLimit);
  bad = bytes;
  bad.insert(bad.size() - 64, "x");
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::InvalidFormat);
  // Valid checksum cannot make noncanonical or duplicate dependency rows valid.
  bad = bytes;
  bad.replace(depOffset + 4 + 136, 136, bad.substr(depOffset + 4, 136));
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::InvalidFormat);
  // Check semantic validation even when the checksum is recomputed.
  bad = bytes;
  bad.replace(bad.find("a.o"), 3, "../");
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::InvalidFormat);
  bad = bytes;
  bad.replace(bad.find("z.o"), 3, "a.o");
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::InvalidFormat);
  bad = bytes;
  bad.replace(bad.find("a.o"), 3, "z.o");
  bad.replace(bad.rfind("z.o"), 3, "a.o");
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::InvalidFormat);
  bad = bytes;
  put(bad, depOffset + 4 + 2 * 136, 0xffffffffU);
  seal(bad);
  rejects([&] { (void)decodeLibraryBundle(bad); }, K::ResourceLimit);
  auto withBodies = b;
  withBodies.optimizationBodies = std::string("mir\0fixture", 11);
  const auto withMirBytes = encodeLibraryBundle(withBodies);
  const auto withMir = decodeLibraryBundle(withMirBytes);
  expect(withMir.optimizationBodies == withBodies.optimizationBodies &&
             withMir.objects == decoded.objects && withMirBytes != bytes &&
             encodeLibraryBundle(withMir) == withMirBytes,
         "optional MIR round trips independently of native members");
  auto torn = withMirBytes;
  torn[torn.size() - 65] ^= 1;
  rejects([&] { (void)decodeLibraryBundle(torn); }, K::Integrity);
  withBodies.optimizationBodies.resize(libraryBundleMirLimit + 1);
  rejects([&] { (void)encodeLibraryBundle(withBodies); }, K::ResourceLimit);
  auto metadataBundle = b;
  metadataBundle.interfaceMetadata = "gti.scalar-interface.test\n";
  expect(decodeLibraryBundle(encodeLibraryBundle(metadataBundle))
                 .interfaceMetadata == metadataBundle.interfaceMetadata,
         "nonempty interface metadata round trip");
  metadataBundle.interfaceMetadata.resize(1024U * 1024U + 1);
  rejects([&] { (void)encodeLibraryBundle(metadataBundle); }, K::ResourceLimit);
  for (const auto *name : {"../x.o", "/x.o", "x/y.o", "x\\y.o", "X.o", "a..o",
                           "con.o", "com1.o", "a.o.", "a:", ".o"}) {
    auto invalid = b;
    invalid.objects.front().name = name;
    rejects([&] { (void)encodeLibraryBundle(invalid); }, K::InvalidFormat);
  }
  auto invalid = b;
  invalid.objects.push_back(invalid.objects.front());
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::InvalidFormat);
  invalid = b;
  invalid.dependencies.push_back(invalid.dependencies.front());
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::InvalidFormat);
  invalid = b;
  invalid.dependencies.front().library = b.identity.library;
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::InvalidFormat);
  invalid = b;
  invalid.identity.toolchain = "unknown";
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::InvalidFormat);
  invalid = b;
  invalid.objects.clear();
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::ResourceLimit);
  invalid = b;
  invalid.objects.front().bytes.clear();
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::ResourceLimit);
  invalid = b;
  invalid.objects.resize(libraryBundleEntryLimit + 1);
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::ResourceLimit);
  invalid = b;
  invalid.dependencies.resize(libraryBundleEntryLimit + 1);
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::ResourceLimit);
  invalid = b;
  invalid.objects.front().bytes.resize(libraryBundleObjectLimit + 1);
  rejects([&] { (void)encodeLibraryBundle(invalid); }, K::ResourceLimit);
  invalid = {};
  {
    std::string oversized(libraryBundleByteLimit + 1, 'x');
    rejects([&] { (void)decodeLibraryBundle(oversized); }, K::ResourceLimit);
  }
  std::cout << "library bundle round-trip, determinism, compatibility and "
               "rejection checks passed\n";
  return 0;
}

// Formats C and later say whether a package names every store of a function.
// Older records are not used; without a native closure they compile from
// source.
GTI_UNIT_TEST(package_format_retentions) {
  using compiled_module::packageMagic;
  using compiled_module::readPackage;
  using compiled_module::retentionPackageMagic;
  compiled_module::PackageArchive archive;
  archive.module = "kit";
  archive.version = "1.0.0";
  archive.sourceRoot = "src";
  archive.sources.emplace("src/kit.gti", "export module kit;");
  archive.modules.emplace("kit", "src/kit.gti");
  archive.checkedClosure = hash("checked");
  archive.nativeClosure = hash("native");
  const std::string name =
      std::string(lang::compiledModuleFunctionPrefix) + hash("add");
  archive.symbols.insert(name);
  archive.retentions.emplace(name, "complete 1<2 n");
  const std::string numbering = "numbering";
  archive.relations.emplace(name,
                            determinedRegionRelations(numbering, {{2, 1}}));
  LibraryBundle bundle;
  bundle.packageCode = true;
  bundle.objects.push_back({"package.o", "object"});
  bundle.interfaceMetadata = compiled_module::encodePackage(archive);

  const auto current = readPackage(bundle);
  expect(current.nativeClosure == archive.nativeClosure &&
             current.retentions == archive.retentions &&
             current.relations == archive.relations,
         "the current format lost what a function keeps");

  const auto older = [&](std::string bytes, std::string_view magic) {
    expect(magic.size() == packageMagic.size(), "format size");
    // D adds one optional field immediately before the symbol inventory.
    // It is absent here; remove its framing when constructing an older wire.
    std::string symbol;
    compiled_module::field(symbol, name);
    const auto firstSymbol = bytes.rfind(symbol);
    expect(firstSymbol != std::string::npos && firstSymbol >= 2 &&
               bytes.substr(firstSymbol - 2, 2) == "0:",
           "no absent link inventory field");
    bytes.erase(firstSymbol - 2, 2);
    bundle.interfaceMetadata = std::move(bytes);
    bundle.interfaceMetadata.replace(0, packageMagic.size(), magic);
    const auto read = readPackage(bundle);
    expect(read.retentions.empty() && read.relations.empty() &&
               read.nativeClosure.empty(),
           "an older format's record was read with the new meaning");
    expect(read.sources == archive.sources,
           "an older format cannot be compiled from source");
  };
  older(bundle.interfaceMetadata, compiled_module::relationPackageMagic);

  // The formats before lack the list of relations, empty here, which follows
  // what the functions keep.
  archive.relations.clear();
  bundle.interfaceMetadata = compiled_module::encodePackage(archive);
  std::string previous = bundle.interfaceMetadata;
  std::string kept, none;
  compiled_module::field(kept, "complete 1<2 n");
  compiled_module::field(none, "");
  const auto relations = previous.find(kept + none + none);
  expect(relations != std::string::npos, "no list of relations");
  previous.erase(relations + kept.size(), none.size());
  for (const auto magic :
       {compiled_module::namedStoresPackageMagic, retentionPackageMagic})
    older(previous, magic);
  return 0;
}
