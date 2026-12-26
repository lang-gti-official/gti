// Stored lifetime rows preserve independent global effects and missing
// information.
#include "gti/region_relations.h"
#include "unit_test.h"

#include <stdexcept>

GTI_UNIT_TEST(region_global_relation_roundtrip) {
  using namespace lang;
  RegionRelations undetermined;
  if (decodeRegionRelations(encodeRegionRelations(undetermined)) !=
      undetermined)
    return 5;
  for (int variant = 0; variant < 3; ++variant) {
    RegionRelations invalid;
    invalid.globals.known = variant != 2;
    if (variant != 0)
      invalid.globals.accesses.readsAll = true;
    try {
      (void)encodeRegionRelations(invalid);
      return 6;
    } catch (const std::invalid_argument &) {
    }
  }
  auto row = determinedRegionRelations("closed signature", {});
  const auto legacy = encodeRegionRelations(row);
  if (decodeRegionRelations(legacy).globals.known)
    return 1;
  row.globals.known = true;
  row.globals.accesses.readsAll = true;
  row.globals.accesses.readsForeign = true;
  row.globals.invokesNativeCallbacks = true;
  row.globals.invokesFunctionPointers = true;
  row.globals.obligations.push_back(
      {RegionGlobalObligation::Family::FunctionPointers,
       {"module::root", {}},
       true,
       "borrow",
       "call"});
  row.globals.outputs.push_back(
      {RegionGlobalOutput::Kind::Result, 0, {"module::root", {}}, false, true});
  const auto text = encodeRegionRelations(row);
  if (text == legacy || decodeRegionRelations(text) != row)
    return 2;
  try {
    (void)decodeRegionRelations(legacy + " globals=?");
    return 3;
  } catch (const std::invalid_argument &) {
  }
  auto oldEffects = text;
  const auto effectsAt = oldEffects.find("globals=G3;");
  if (effectsAt == std::string::npos)
    return 7;
  oldEffects.replace(effectsAt, 11, "globals=G2;");
  try {
    (void)decodeRegionRelations(oldEffects);
    return 8;
  } catch (const std::invalid_argument &) {
  }
  try {
    (void)decodeRegionRelations(text + "trailing");
    return 4;
  } catch (const std::invalid_argument &) {
  }
  return 0;
}
