// Optional conversion inventories survive authenticated package transport;
// those of an earlier format go with its native code;
// absence stays unknown and malformed checked metadata is never installed.
#include "../../src/driver/compiled_module_archive.h"
#include "gti/compiled_interface_names.h"
#include "gti/region_link_records.h"
#include "gti/region_relations.h"
#include "unit_test.h"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

GTI_UNIT_TEST(region_global_link_inventory_package) {
  using namespace lang;
  using namespace lang::driver;
  namespace package = compiled_module;
  package::PackageArchive archive;
  archive.module = "kit";
  archive.version = "1.0.0";
  archive.sourceRoot = "src";
  archive.sources.emplace("src/kit.gti", "export module kit;");
  archive.modules.emplace("kit", "src/kit.gti");
  archive.checkedClosure = package::hash("checked");
  archive.nativeClosure = package::hash("native");
  const auto symbol =
      std::string(compiledModuleFunctionPrefix) + package::hash("f");
  archive.symbols.insert(symbol);
  auto relation = determinedRegionRelations("signature", {});
  archive.relations.emplace(symbol, relation);
  LibraryBundle bundle;
  bundle.packageCode = true;
  bundle.identity = {package::hash("compiler"), "aarch64-apple-darwin",
                     package::hash("config"),   package::hash("runtime"),
                     package::hash("library"),  package::hash("sources")};
  bundle.objects.push_back({"package.o", "object"});
  const auto read = [&](const package::PackageArchive &input) {
    auto candidate = bundle;
    candidate.interfaceMetadata = package::encodePackage(input);
    return package::readPackage(
        decodeLibraryBundle(encodeLibraryBundle(candidate)));
  };
  const auto absent = read(archive);
  if (absent.regionLinkInventory || !absent.regionLinkRows.empty() ||
      absent.relations != archive.relations)
    return 1;
  archive.regionLinkInventory.emplace();
  const auto empty = read(archive);
  if (!empty.regionLinkInventory ||
      !empty.regionLinkInventory->positions.empty() ||
      !empty.regionLinkInventory->conversions.empty() ||
      !empty.regionLinkRows.empty())
    return 2;
  // Private body identities and foreign target units are transported, not
  // filtered by exported symbols or resolved before the final link.
  archive.regionLinkInventory->positions.emplace("private", relation.positions);
  auto privateRow = relation;
  privateRow.globals.known = true;
  archive.regionLinkRows.emplace("private", privateRow);
  archive.regionLinkInventory->conversions.emplace(
      std::pair{"private", "site"},
      RegionConversion{RegionGlobalObligation::Family::NativeCallbacks,
                       "another-artifact", "private-target"});
  const auto full = read(archive);
  if (full.regionLinkInventory != archive.regionLinkInventory ||
      full.regionLinkRows != archive.regionLinkRows ||
      full.relations != archive.relations ||
      full.nativeClosure != archive.nativeClosure)
    return 3;

  bundle.interfaceMetadata = package::encodePackage(archive);
  const auto payload = encodeRegionLinkRecords(archive.regionLinkInventory,
                                               archive.regionLinkRows);
  std::string framed;
  package::field(framed, payload);
  const auto at = bundle.interfaceMetadata.rfind(framed);
  if (at == std::string::npos)
    return 4;
  const auto replaceField = [&](std::string replacement) {
    auto candidate = bundle;
    candidate.interfaceMetadata.replace(at, framed.size(), replacement);
    return candidate;
  };
  const auto rejected = [](const LibraryBundle &candidate) {
    try {
      // Re-sealing does not turn malformed checked data into a valid inventory.
      (void)package::readPackage(
          decodeLibraryBundle(encodeLibraryBundle(candidate)));
      return false;
    } catch (const std::invalid_argument &) {
      return true;
    }
  };
  std::vector<std::string> malformed{"?", "L0;0;0;", payload + "trailing",
                                     payload.substr(0, payload.size() / 2)};
  for (const auto &value : malformed) {
    std::string field;
    package::field(field, value);
    if (!rejected(replaceField(field)))
      return 5;
  }
  // Duplicate outer field, absent required framing, and an excessive declared
  // field size are all rejected. The last needs no large allocation.
  if (!rejected(replaceField(framed + framed)) || !rejected(replaceField("")) ||
      !rejected(
          replaceField(std::to_string(regionLinkRecordsLimit + 1) + ":x")))
    return 6;

  // Checked records require the native closure in their authenticated artifact;
  // neither encoder nor decoder installs them on a source-only archive.
  auto missingClosure = archive;
  missingClosure.nativeClosure.clear();
  try {
    (void)package::encodePackage(missingClosure);
    return 7;
  } catch (const std::invalid_argument &) {
  }
  auto noNativeWire = bundle;
  std::string nativeField;
  package::field(nativeField, archive.nativeClosure);
  const auto nativeAt = noNativeWire.interfaceMetadata.find(nativeField);
  if (nativeAt == std::string::npos)
    return 8;
  noNativeWire.interfaceMetadata.replace(nativeAt, nativeField.size(), "0:");
  if (!rejected(noNativeWire))
    return 9;

  // Earlier formats do not say what a package keeps of text, so that only their
  // source is used. C lacks the inventory too.
  for (const auto &[magic, wire] :
       {std::pair{package::completeStoresPackageMagic, std::string()},
        std::pair{package::inventoryPackageMagic, framed}}) {
    auto legacy = replaceField(wire);
    legacy.interfaceMetadata.replace(0, package::packageMagic.size(), magic);
    const auto old =
        package::readPackage(decodeLibraryBundle(encodeLibraryBundle(legacy)));
    if (old.regionLinkInventory || !old.regionLinkRows.empty() ||
        !old.nativeClosure.empty() || !old.relations.empty() ||
        old.sources != archive.sources)
      return 10;
  }

  // Paired checked records cannot omit, add or misdescribe an inventory body.
  for (unsigned mutation = 0; mutation != 7; ++mutation) {
    auto malformed = archive;
    auto &row = malformed.regionLinkRows.at("private");
    if (mutation == 0)
      malformed.regionLinkInventory.reset();
    else if (mutation == 1)
      malformed.regionLinkRows.clear();
    else if (mutation == 2)
      malformed.regionLinkRows.emplace("extra", row);
    else if (mutation == 3)
      row.positions = package::hash("other signature");
    else if (mutation == 4)
      row.determined = false;
    else if (mutation == 5)
      row.globals.known = false;
    else
      malformed.regionLinkInventory->positions.at("private") =
          package::hash("different numbering");
    try {
      (void)package::encodePackage(malformed);
      return 14;
    } catch (const std::invalid_argument &) {
    }
  }

  auto bytes = encodeLibraryBundle(bundle);
  const auto payloadAt = bytes.find(payload);
  if (payloadAt == std::string::npos)
    return 11;
  bytes[payloadAt] ^= 1;
  try {
    (void)decodeLibraryBundle(bytes);
    return 12;
  } catch (const LibraryBundleError &error) {
    if (error.kind() != LibraryBundleErrorKind::Integrity)
      return 13;
  }
  return 0;
}
