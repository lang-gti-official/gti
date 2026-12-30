// Canonical inventories retain exact body/site identities and reject ambiguous
// or malformed serialized entries before a final-link proof can consume them.
#include "../verified_mir_test_access.h"
#include "gti/region_check.h"
#include "gti/region_link_records.h"
#include "unit_test.h"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
// Independent fixture builder, deliberately able to emit duplicate and
// unordered fields. This is not the production encoder and performs no
// validation.
std::string inventoryField(std::string_view value) {
  std::string out = std::to_string(value.size()) + ";";
  constexpr std::string_view digits = "0123456789abcdef";
  for (const unsigned char byte : value) {
    out += digits[byte >> 4];
    out += digits[byte & 15];
  }
  return out;
}
std::string inventoryBody(std::string_view name, std::string_view digest) {
  return inventoryField(name) + inventoryField(digest);
}
std::string inventoryConversion(std::string_view owner, std::string_view site,
                                unsigned family, std::string_view unit,
                                std::string_view target) {
  return inventoryField(owner) + inventoryField(site) + std::to_string(family) +
         ";" + inventoryField(unit) + inventoryField(target);
}
} // namespace

GTI_UNIT_TEST(region_global_link_inventory_codec) {
  using namespace lang;
  using Family = RegionGlobalObligation::Family;
  const std::string digest(64, 'a');
  RegionLinkInventory empty;
  if (encodeRegionLinkInventory(empty) != "L1;0;0;" ||
      decodeRegionLinkInventory("L1;0;0;") != empty)
    return 1;
  RegionLinkInventory value;
  // Insertion order has no effect. Distinct sites with the same target survive.
  value.positions.emplace("b", digest);
  value.positions.emplace("a", digest);
  value.conversions.emplace(
      std::pair{"a", "z"},
      RegionConversion{Family::NativeCallbacks, "lib", "x"});
  value.conversions.emplace(
      std::pair{"a", "y"},
      RegionConversion{Family::NativeCallbacks, "lib", "x"});
  value.conversions.emplace(
      std::pair{"b", "y"},
      RegionConversion{Family::FunctionPointers, "other", "x"});
  const auto encoded = encodeRegionLinkInventory(value);
  if (decodeRegionLinkInventory(encoded) != value ||
      encodeRegionLinkInventory(decodeRegionLinkInventory(encoded)) != encoded)
    return 2;
  const auto golden = "L1;2;" + inventoryBody("a", digest) +
                      inventoryBody("b", digest) + "3;" +
                      inventoryConversion("a", "y", 0, "lib", "x") +
                      inventoryConversion("a", "z", 0, "lib", "x") +
                      inventoryConversion("b", "y", 1, "other", "x");
  if (encoded != golden)
    return 3;
  // Length-prefix framing permits punctuation and UTF-8; neither is a
  // separator.
  RegionLinkInventory framed;
  framed.positions.emplace("body;:\n\xc3\xa9", digest);
  framed.conversions.emplace(
      std::pair{"body;:\n\xc3\xa9", "site;:\n"},
      RegionConversion{Family::NativeCallbacks, "unit;:", "body:;"});
  if (decodeRegionLinkInventory(encodeRegionLinkInventory(framed)) != framed)
    return 4;

  const auto a = inventoryBody("a", digest);
  const auto b = inventoryBody("b", digest);
  const auto c = inventoryConversion("a", "s", 0, "lib", "x");
  std::vector<std::string> bad{
      "",
      "?",
      "L0;0;0;",
      "L1;00;0;",
      "L1;+0;0;",
      "L1;-1;0;",
      "L1;65537;",
      "L1;1;65537;",
      "L1;1;1;6A",
      "L1;1;1;zz",
      "L1;1;184467440737095516160;",
      "L1;0;65537;",
      "L1;0;0;tail",
      "L1;2;" + a + a + "0;", // identical repeated body
      "L1;2;" + a + inventoryBody("a", std::string(64, 'b')) + "0;",
      "L1;2;" + b + a + "0;",     // noncanonical body order
      "L1;1;" + a + "2;" + c + c, // identical repeated conversion key
      "L1;1;" + a + "2;" + c + inventoryConversion("a", "s", 1, "other", "y"),
      "L1;1;" + a + "2;" + inventoryConversion("a", "z", 0, "lib", "x") + c,
      "L1;1;" + inventoryBody("", digest) + "0;",
      "L1;1;" + inventoryBody(std::string("a\0b", 3), digest) + "0;",
      "L1;1;" + inventoryBody("a", "?") + "0;",
      "L1;1;" + inventoryBody("a", std::string(64, 'A')) + "0;",
      "L1;1;" + inventoryBody("a", digest + " lends") + "0;",
      "L1;1;" + a + "1;" + inventoryConversion("missing", "s", 0, "lib", "x"),
      "L1;1;" + a + "1;" + inventoryConversion("a", "", 0, "lib", "x"),
      "L1;1;" + a + "1;" + inventoryConversion("a", "s", 2, "lib", "x"),
      "L1;1;" + a + "1;" + inventoryConversion("a", "s", 0, "", "x"),
      "L1;1;" + a + "1;" + inventoryConversion("a", "s", 0, "lib", ""),
      "L1;1;" + a + "1;" +
          inventoryConversion("a", "s", 0, "lib", std::string("x\0", 2)),
  };
  auto upperHex = encoded;
  const auto lowerHex = upperHex.find("6c"); // 'l' in the known-good unit "lib"
  if (lowerHex == std::string::npos)
    return 7;
  upperHex[lowerHex + 1] = 'C';
  bad.push_back(std::move(upperHex));
  for (std::size_t end = 0; end < encoded.size(); ++end)
    bad.push_back(encoded.substr(0, end));
  for (const auto &text : bad) {
    try {
      (void)decodeRegionLinkInventory(text);
      return 5;
    } catch (const std::invalid_argument &) {
    }
  }
  // Encoder checks in-memory callers too; map construction cannot introduce
  // duplicate keys, so duplicate rejection is necessarily a wire-level test.
  for (unsigned kind = 0; kind != 9; ++kind) {
    auto malformed = value;
    auto &conversion = malformed.conversions.begin()->second;
    if (kind == 0)
      malformed.positions.emplace("", digest);
    else if (kind == 1)
      malformed.positions.at("a") = std::string(64, 'A');
    else if (kind == 2)
      malformed.positions.erase("a");
    else if (kind == 3)
      conversion.family = static_cast<Family>(255);
    else if (kind == 4)
      conversion.targetUnit.clear();
    else if (kind == 5)
      conversion.targetBody = std::string("x\0y", 3);
    else if (kind == 6)
      conversion.targetBody.assign(65537, 'x');
    else if (kind == 7)
      malformed.conversions.emplace(std::pair{"a", ""}, conversion);
    else
      malformed.conversions.emplace(std::pair{"a", std::string("s\0", 2)},
                                    conversion);
    try {
      (void)encodeRegionLinkInventory(malformed);
      return 6;
    } catch (const std::invalid_argument &) {
    }
  }
  // Each body name fits by itself. The 128th makes the otherwise
  // canonical inventory too large for the aggregate wire budget.
  RegionLinkInventory large;
  std::string oversized = "L1;128;";
  for (unsigned i = 0; i < 128; ++i) {
    std::string key = std::to_string(1000 + i);
    key.resize(65536, 'x');
    oversized += inventoryBody(key, digest);
    large.positions.emplace(std::move(key), digest);
    if (i == 126 &&
        decodeRegionLinkInventory(encodeRegionLinkInventory(large)) != large)
      return 8;
  }
  oversized += "0;";
  try {
    (void)encodeRegionLinkInventory(large);
    return 9;
  } catch (const std::invalid_argument &) {
  }
  try {
    (void)decodeRegionLinkInventory(oversized);
    return 10;
  } catch (const std::invalid_argument &) {
  }
  return 0;
}

// Missing evidence stays distinct from checked-empty. A private target has
// its own row even when its signature equals the entry point's signature.
GTI_UNIT_TEST(region_global_link_records) {
  using namespace lang;
  if (!encodeRegionLinkRecords({}, {}).empty() ||
      decodeRegionLinkRecords("") != RegionLinkRecords{})
    return 1;
  RegionLinkInventory inventory;
  const auto empty = encodeRegionLinkRecords(inventory, {});
  if (empty.empty() || decodeRegionLinkRecords(empty).first != inventory)
    return 2;
  auto plain = determinedRegionRelations("sig", {});
  plain.globals.known = true;
  plain.pairs.emplace_back(0, staticRelationPosition);
  auto write = plain;
  write.globals.accesses.writesAll = true;
  inventory.positions = {{"entry", plain.positions},
                         {"local", plain.positions}};
  inventory.conversions.emplace(
      std::pair{"entry", "1"},
      RegionConversion{RegionGlobalObligation::Family::NativeCallbacks,
                       "application", "local"});
  PackageRelations rows{{"entry", plain}, {"local", write}};
  const auto wire = encodeRegionLinkRecords(inventory, rows);
  if (decodeRegionLinkRecords(wire) != RegionLinkRecords{inventory, rows})
    return 3;
  const auto refuses = [](std::string_view input) {
    try {
      (void)decodeRegionLinkRecords(input);
      return false;
    } catch (const std::invalid_argument &) {
      return true;
    }
  };
  for (std::size_t i = 1; i < wire.size(); ++i)
    if (!refuses(std::string_view(wire).substr(0, i)))
      return 4;
  auto duplicate = wire;
  duplicate.replace(duplicate.rfind("local"), 5, "entry");
  auto mismatched = wire;
  mismatched.replace(mismatched.rfind(plain.positions), 64,
                     std::string(64, '0'));
  if (!refuses(duplicate) || !refuses(mismatched) || !refuses(wire + "x") ||
      !refuses("R1;18446744073709551615;"))
    return 5;
  for (int damage = 0; damage < 7; ++damage) {
    auto bad = rows;
    if (damage == 0)
      bad.erase("entry");
    if (damage == 1)
      bad.emplace("extra", plain);
    if (damage == 2)
      bad.at("local").determined = false;
    if (damage == 3)
      bad.at("local").globals = {};
    if (damage == 4)
      bad.at("local").positions[0] = '!';
    if (damage == 6)
      bad.at("local").pairs.emplace_back(staticRelationPosition, 0);
    if (damage == 5) {
      bad.erase("local");
      bad.emplace("other", write);
    }
    try {
      (void)encodeRegionLinkRecords(inventory, bad);
      return 6;
    } catch (const std::invalid_argument &) {
    }
  }
  return 0;
}

// Build the inventory from checked bodies, independently of public exports.
GTI_UNIT_TEST(region_global_link_record_producer) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  FrontendOptions options;
  std::optional<RegionCheckReport> checked;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    checked = checkRegions(hir, mir, schemes, true);
    settleRegionBodies(hir, mir, schemes, *checked);
  };
  auto built = Frontend(options).analyze("link.gti", R"(
int helper(int n) { return n + 1; }
int main() { return helper(2); }
)");
  if (!gti_test::accepted(built) || !checked ||
      regionLinkRecordsForUnit(built, "application").first)
    return 1;
  const auto report =
      recordRegionRows(built, *checked, false, RegionRecordMode::Store);
  const auto records = regionLinkRecordsForUnit(built, "application");
  if (!records.first || records.second.size() != 2 ||
      decodeRegionLinkRecords(
          encodeRegionLinkRecords(records.first, records.second)) != records)
    return 2;
  if (regionLinkRecordsForUnit(built, "").first)
    return 3;
  built.hadSuppressedDiagnostics = true;
  if (regionLinkRecordsForUnit(built, "application").first)
    return 4;
  built.hadSuppressedDiagnostics = false;
  (void)recordRegionRows(built, *checked, true, RegionRecordMode::Store);
  if (regionLinkRecordsForUnit(built, "application").first)
    return 6;
  auto rejected = *checked;
  rejected.bodies.front().verdict = RegionVerdict::Rejected;
  (void)recordRegionRows(built, rejected, false, RegionRecordMode::Store);
  if (regionLinkRecordsForUnit(built, "application").first)
    return 7;
  (void)recordRegionRows(built, *checked, false, RegionRecordMode::Store);
  if (!regionLinkRecordsForUnit(built, "application").first)
    return 8;
  built.mir.recordRegionRelations(
      {MirBodyKind::Function, built.hir.functionInstances().front().id}, {});
  if (regionLinkRecordsForUnit(built, "application").first)
    return 5;
  return 0;
}

// Two conversions to one private function retain both site identities.
GTI_UNIT_TEST(region_global_link_real_conversions) {
  gti_unit::useEarlierBorrowCheck(
      "reuse of finished bodies, which the native check does not do yet");

  using namespace lang;
  FrontendOptions options;
  std::optional<RegionCheckReport> checked;
  options.inspectMir = [&](RegionSchemeProvider &schemes, const HirProgram &hir,
                           const MirProgram &mir) {
    checked = checkRegions(hir, mir, schemes, true);
    settleRegionBodies(hir, mir, schemes, *checked);
  };
  auto built = Frontend(options).analyze("converted.gti", R"(
using Hook = (int32_t) -> int32_t;
int32_t helper(int32_t n) { return n; }
Hook make() { return helper; }
int main() { Hook first = make(); Hook second = helper; return 0; }
)");
  if (!gti_test::accepted(built) || !checked)
    return 1;
  const auto report =
      recordRegionRows(built, *checked, false, RegionRecordMode::Store);
  auto [inventory, rows] = regionLinkRecordsForUnit(built, "application");
  if (!inventory || inventory->conversions.size() != 2) {
    (void)report;
    return 2;
  }
  for (const auto &[site, target] : inventory->conversions)
    if (!rows.contains(site.first) || !rows.contains(target.targetBody) ||
        target.targetUnit != "application" ||
        target.family != RegionGlobalObligation::Family::NativeCallbacks)
      return 3;
  return 0;
}
