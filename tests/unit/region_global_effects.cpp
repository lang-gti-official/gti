// Global effect rows distinguish missing, empty, unknown accesses and linked
// obligations.
#include "gti/region_global_effects.h"
#include "unit_test.h"
#include <stdexcept>

GTI_UNIT_TEST(region_global_effect_records) {
  using namespace lang;
  const RegionGlobalPlace root{"package::state", {}};
  const RegionGlobalPlace field{
      "package::state", {{RegionGlobalProjection::Kind::Field, "left"}}};
  const RegionGlobalPlace other{
      "package::state", {{RegionGlobalProjection::Kind::Field, "right"}}};
  const RegionGlobalPlace array{
      "package::array", {{RegionGlobalProjection::Kind::ConstantIndex, "2"}}};
  const RegionGlobalPlace sibling{
      "package::array", {{RegionGlobalProjection::Kind::ConstantIndex, "3"}}};
  RegionGlobalEffects unknown;
  RegionGlobalEffects empty;
  empty.known = true;
  if (encodeRegionGlobalEffects(unknown) == encodeRegionGlobalEffects(empty) ||
      regionGlobalObligationsSatisfied(unknown, nullptr, nullptr) ||
      !regionGlobalObligationsSatisfied(empty, nullptr, nullptr))
    return 1;
  if (!regionGlobalPlacesOverlap(root, field) ||
      regionGlobalPlacesOverlap(field, other) ||
      regionGlobalPlacesOverlap(array, sibling))
    return 2;
  RegionGlobalEffects row = empty;
  row.accesses.reads = {field, field, array};
  row.accesses.writes = {other};
  row.obligations.push_back({RegionGlobalObligation::Family::NativeCallbacks,
                             field, false, "borrow-site", "call-site"});
  row.outputs.push_back(
      {RegionGlobalOutput::Kind::MutableInput, 3, array, true});
  const auto text = encodeRegionGlobalEffects(row);
  if (text.find_first_of(" \t\r\n") != text.npos)
    return 14;
  const auto decoded = decodeRegionGlobalEffects(text);
  if (encodeRegionGlobalEffects(decoded) != text ||
      decoded.accesses.reads.size() != 2 || decoded.outputs != row.outputs ||
      decoded.obligations != row.obligations)
    return 3;
  if (regionGlobalAccessConflicts(decoded.accesses, field, false) ||
      !regionGlobalAccessConflicts(decoded.accesses, field, true) ||
      !regionGlobalAccessConflicts(decoded.accesses, root, false))
    return 4;
  if (regionGlobalObligationsSatisfied(row, nullptr, &empty) ||
      regionGlobalObligationsSatisfied(row, &unknown, &empty) ||
      !regionGlobalObligationsSatisfied(row, &empty, nullptr))
    return 5;
  auto callbacks = empty;
  callbacks.accesses.readsAll = true;
  if (!regionGlobalObligationsSatisfied(row, &callbacks, nullptr))
    return 6;
  row.obligations.front().exclusive = true;
  if (regionGlobalObligationsSatisfied(row, &callbacks, nullptr))
    return 7;
  callbacks.accesses.readsAll = false;
  callbacks.accesses.writes = {other};
  if (!regionGlobalObligationsSatisfied(row, &callbacks, nullptr))
    return 8;
  callbacks.accesses.writes = {root};
  if (regionGlobalObligationsSatisfied(row, &callbacks, nullptr))
    return 9;
  for (const auto &bad :
       {std::string{}, std::string("?x"), text + "x",
        text.substr(0, text.size() - 1), std::string("G1;2;0;0;0;0;0;")}) {
    try {
      (void)decodeRegionGlobalEffects(bad);
      return 10;
    } catch (const std::invalid_argument &) {
    }
  }
  std::vector<std::optional<std::size_t>> slots{0, 1, 2, 7};
  const auto remapped = remapRegionGlobalEffects(&row, slots, 8);
  if (!remapped || remapped->outputs.front().slot != 7 ||
      remapRegionGlobalEffects(&unknown, slots, 8) ||
      remapRegionGlobalEffects(&row, slots, 7))
    return 12;
  slots[3].reset();
  if (remapRegionGlobalEffects(&row, slots, 8) ||
      !remapRegionGlobalEffects(&empty, {}, 0))
    return 13;
  unknown.accesses.writesAll = true;
  try {
    (void)encodeRegionGlobalEffects(unknown);
    return 11;
  } catch (const std::invalid_argument &) {
  }
  return 0;
}
