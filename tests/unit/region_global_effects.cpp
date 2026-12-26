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
      {RegionGlobalOutput::Kind::MutableInput, 3, array, true, true});
  const auto text = encodeRegionGlobalEffects(row);
  if (!text.starts_with("G3;") || text.find_first_of(" \t\r\n") != text.npos)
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
  // A converted callable cannot expose a global acquisition contract to its
  // callers. A family with such outputs cannot discharge a link condition,
  // even when its definite accesses affect only unrelated storage.
  for (const auto family : {RegionGlobalObligation::Family::NativeCallbacks,
                            RegionGlobalObligation::Family::FunctionPointers}) {
    auto condition = empty;
    condition.obligations.push_back({family, field, false, "borrow", "call"});
    auto targets = empty;
    targets.accesses.writes = {other};
    for (const auto kind : {RegionGlobalOutput::Kind::Result,
                            RegionGlobalOutput::Kind::MutableInput}) {
      targets.outputs = {{kind, 0, other, false}};
      if (regionGlobalObligationsSatisfied(condition, &targets, &targets))
        return 19;
    }
    targets.outputs.clear();
    if (!regionGlobalObligationsSatisfied(condition, &targets, &targets))
      return 20;
    targets.obligations = condition.obligations;
    if (regionGlobalObligationsSatisfied(condition, &targets, &targets))
      return 21;
  }
  auto dependency = empty;
  dependency.invokesNativeCallbacks = true;
  if (regionGlobalObligationsSatisfied(dependency, nullptr, nullptr) ||
      regionGlobalObligationsSatisfied(dependency, &unknown, nullptr) ||
      !regionGlobalObligationsSatisfied(dependency, &empty, nullptr))
    return 22;
  auto unresolvedFamily = empty;
  unresolvedFamily.invokesFunctionPointers = true;
  if (regionGlobalObligationsSatisfied(dependency, &unresolvedFamily, &empty))
    return 23;
  dependency.invokesFunctionPointers = true;
  if (regionGlobalObligationsSatisfied(dependency, &empty, nullptr) ||
      !regionGlobalObligationsSatisfied(dependency, &empty, &empty))
    return 24;
  dependency.accesses.readsForeign = dependency.accesses.writesForeign = true;
  const auto dependencyText = encodeRegionGlobalEffects(dependency);
  if (decodeRegionGlobalEffects(dependencyText) != dependency ||
      remapRegionGlobalEffects(&dependency, {}, 0) != dependency)
    return 25;
  auto foreign = empty;
  foreign.accesses.writesForeign = true;
  if (!regionGlobalAccessConflicts(foreign.accesses, field, false) ||
      !regionGlobalAccessConflicts(foreign.accesses, field, false, true) ||
      regionGlobalAccessConflicts(foreign.accesses, field, false, false))
    return 26;
  auto condition = empty;
  condition.obligations = {{RegionGlobalObligation::Family::NativeCallbacks,
                            field, false, "borrow", "call"}};
  RegionGlobalStorageKinds storageKinds;
  if (regionGlobalObligationsSatisfied(condition, &foreign, nullptr) ||
      regionGlobalObligationsSatisfied(condition, &foreign, nullptr,
                                       &storageKinds))
    return 27;
  storageKinds[field.storage] = false;
  if (!regionGlobalObligationsSatisfied(condition, &foreign, nullptr,
                                        &storageKinds))
    return 28;
  storageKinds[field.storage] = true;
  if (regionGlobalObligationsSatisfied(condition, &foreign, nullptr,
                                       &storageKinds))
    return 29;
  foreign.accesses.writesForeign = false;
  foreign.accesses.readsForeign = true;
  if (!regionGlobalObligationsSatisfied(condition, &foreign, nullptr,
                                        &storageKinds))
    return 30;
  condition.obligations.front().exclusive = true;
  if (regionGlobalObligationsSatisfied(condition, &foreign, nullptr,
                                       &storageKinds))
    return 31;
  const auto emptyText = encodeRegionGlobalEffects(empty);
  for (std::size_t flag = 0; flag < 6; ++flag) {
    auto malformed = emptyText;
    malformed[3 + flag * 2] = '2';
    try {
      (void)decodeRegionGlobalEffects(malformed);
      return 32;
    } catch (const std::invalid_argument &) {
    }
  }
  auto olderEffects = text;
  olderEffects.replace(0, 3, "G2;");
  auto legacyOutput = text;
  legacyOutput.replace(0, 3, "G1;");
  auto badWidening = text;
  badWidening[badWidening.size() - 2] = '2';
  for (const auto &bad :
       {std::string{}, std::string("?x"), text + "x",
        text.substr(0, text.size() - 1), text.substr(0, text.size() - 2),
        std::string("G2;2;0;0;0;0;0;"), std::string("G1;0;0;0;0;0;0;"),
        olderEffects, legacyOutput, badWidening}) {
    try {
      (void)decodeRegionGlobalEffects(bad);
      return 10;
    } catch (const std::invalid_argument &) {
    }
  }
  std::vector<std::optional<std::size_t>> slots{0, 1, 2, 7};
  const auto remapped = remapRegionGlobalEffects(&row, slots, 8);
  if (!remapped || remapped->outputs.front().slot != 7 ||
      !remapped->outputs.front().widened ||
      remapRegionGlobalEffects(&unknown, slots, 8) ||
      remapRegionGlobalEffects(&row, slots, 7))
    return 12;
  slots[3].reset();
  if (remapRegionGlobalEffects(&row, slots, 8) ||
      !remapRegionGlobalEffects(&empty, {}, 0))
    return 13;
  const std::vector<RegionGlobalProjection> suffix{
      {RegionGlobalProjection::Kind::Field, "member"}};
  RegionGlobalOutput precise{RegionGlobalOutput::Kind::Result, 0, root, false};
  const auto extended = projectRegionGlobalOutput(precise, suffix);
  if (extended.widened || extended.place.projections != suffix)
    return 15;
  const auto widened = projectRegionGlobalOutput(precise, suffix, 0);
  if (!widened.widened || widened.place != root ||
      projectRegionGlobalOutput(widened, suffix) != widened)
    return 16;
  const std::vector<RegionGlobalProjection> alternative{
      {RegionGlobalProjection::Kind::Field, "outer"},
      {RegionGlobalProjection::Kind::Payload, "variant"},
      {RegionGlobalProjection::Kind::Field, "inner"}};
  const auto payload = projectRegionGlobalOutput(precise, alternative, 1);
  if (!payload.widened || payload.place.projections.size() != 1 ||
      payload.place.projections.front() != alternative.front() ||
      projectRegionGlobalOutput(payload, suffix) != payload)
    return 17;
  try {
    (void)projectRegionGlobalOutput(precise, suffix, 2);
    return 18;
  } catch (const std::invalid_argument &) {
  }
  for (int flag = 0; flag < 4; ++flag) {
    auto invalid = unknown;
    if (flag == 0)
      invalid.accesses.readsForeign = true;
    if (flag == 1)
      invalid.accesses.writesForeign = true;
    if (flag == 2)
      invalid.invokesNativeCallbacks = true;
    if (flag == 3)
      invalid.invokesFunctionPointers = true;
    try {
      (void)encodeRegionGlobalEffects(invalid);
      return 33;
    } catch (const std::invalid_argument &) {
    }
  }
  unknown.accesses.writesAll = true;
  try {
    (void)encodeRegionGlobalEffects(unknown);
    return 11;
  } catch (const std::invalid_argument &) {
  }
  return 0;
}
