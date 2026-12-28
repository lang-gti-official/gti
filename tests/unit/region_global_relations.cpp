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

// A private conversion in another artifact can invalidate an unchanged caller.
// Both callback families can call each other, even with no local loan.
GTI_UNIT_TEST(region_global_link_closure) {
  using namespace lang;
  using Family = RegionGlobalObligation::Family;
  using Status = RegionLinkProof::Status;
  const RegionGlobalPlace left{"state",
                               {{RegionGlobalProjection::Kind::Field, "left"}}};
  const RegionGlobalPlace right{
      "state", {{RegionGlobalProjection::Kind::Field, "right"}}};
  auto empty = determinedRegionRelations("shape", {});
  empty.globals.known = true;
  PackageRelations app{{"main", empty}};
  PackageRelations lib{{"install", empty}, {"hook", empty}, {"writer", empty}};
  auto &caller = app.at("main").globals;
  auto &hook = lib.at("hook").globals;
  auto &writer = lib.at("writer").globals;
  caller.invokesNativeCallbacks = true;
  caller.obligations.push_back(
      {Family::NativeCallbacks, left, false, "borrow", "foreign call"});
  hook.invokesFunctionPointers = true;
  writer.invokesNativeCallbacks = true;
  writer.accesses.writes = {left};
  RegionLinkInventory a, b;
  a.positions.emplace("main", empty.positions);
  for (const auto &[id, row] : lib)
    b.positions.emplace(id, row.positions);
  std::map<std::string, RegionLinkInventory> expected{{"app", a}, {"lib", b}};
  std::vector<RegionLinkUnit> units{{"app", &a, &app}, {"lib", &b, &lib}};
  RegionGlobalStorageKinds storage{{"state", false}};
  const auto run = [&] {
    return checkRegionGlobalLink(expected, units, storage);
  };
  if (run().status != Status::Satisfied)
    return 1;
  b.conversions[{"install", "native"}] = {Family::NativeCallbacks, "lib",
                                          "hook"};
  b.conversions[{"install", "pointer"}] = {Family::FunctionPointers, "lib",
                                           "writer"};
  if (run().status != Status::Incomplete)
    return 2;
  expected.at("lib") = b;
  const auto conflict = run();
  if (conflict.status != Status::Conflict || conflict.unit != "app" ||
      conflict.body != "main" ||
      conflict.obligation != caller.obligations.front() ||
      conflict.conversions.size() != 2 ||
      conflict.conversions[0].site != "native" ||
      conflict.conversions[1].site != "pointer")
    return 3;
  writer.accesses.writes = {right};
  writer.accesses.reads = {left};
  if (run().status != Status::Satisfied)
    return 4;
  caller.obligations.front().exclusive = true;
  if (run().status != Status::Conflict)
    return 5;
  caller.obligations.front().exclusive = false;
  writer.accesses.writesForeign = true;
  if (run().status != Status::Satisfied)
    return 6;
  storage.at("state") = true;
  if (run().status != Status::Conflict)
    return 7;
  storage.clear();
  if (run().status != Status::Incomplete)
    return 8;
  storage.emplace("state", false);
  writer.outputs.push_back({RegionGlobalOutput::Kind::Result, 0, right});
  if (run().status != Status::Incomplete)
    return 9;
  writer = {};
  if (run().status != Status::Incomplete)
    return 10;
  writer = empty.globals;
  hook.obligations.push_back(
      {Family::FunctionPointers, right, false, "inner borrow", "inner call"});
  writer.accesses.writes = {right};
  if (run().status != Status::Conflict || run().body != "hook")
    return 11;
  // The same target belongs to both families. Checking a shared loan
  // first must not hide a later exclusive loan at the same place.
  hook = empty.globals;
  writer.accesses.writes.clear();
  writer.accesses.reads = {left};
  b.conversions.at({"install", "native"}).targetBody = "writer";
  expected.at("lib") = b;
  caller.invokesFunctionPointers = true;
  caller.obligations.push_back(
      {Family::FunctionPointers, left, false, "borrow", "pointer call"});
  caller.obligations.push_back(
      {Family::FunctionPointers, left, true, "borrow", "pointer call"});
  const auto exclusive = run();
  if (exclusive.status != Status::Conflict ||
      exclusive.obligation != caller.obligations.back() ||
      exclusive.conversions.size() != 1 ||
      exclusive.conversions.front().site != "pointer")
    return 15;
  // Only the pointer family writes. Two shared loans still need two checks.
  caller.obligations.pop_back();
  b.conversions.at({"install", "native"}).targetBody = "hook";
  expected.at("lib") = b;
  writer.accesses.writes = {left};
  const auto distinct = run();
  if (distinct.status != Status::Conflict ||
      distinct.obligation != caller.obligations.back())
    return 16;
  units[1].inventory = nullptr;
  if (run().status != Status::Incomplete)
    return 12;
  units[1] = units[0];
  if (run().status != Status::Incomplete)
    return 13;
  units.pop_back();
  return run().status == Status::Incomplete ? 0 : 14;
}

// Even an otherwise valid graph cannot stand in for the selected artifacts.
GTI_UNIT_TEST(region_global_link_inventory) {
  using namespace lang;
  using Family = RegionGlobalObligation::Family;
  using Status = RegionLinkProof::Status;
  auto empty = determinedRegionRelations("zero", {});
  empty.globals.known = true;
  PackageRelations rows{{"call", empty}, {"adapter", empty}, {"target", empty}};
  RegionLinkInventory facts;
  for (const auto &[name, row] : rows)
    facts.positions.emplace(name, row.positions);
  auto &sites = facts.conversions;
  sites[{"call", "A"}] = {Family::FunctionPointers, "one", "adapter"};
  sites[{"call", "B"}] = {Family::NativeCallbacks, "one", "target"};
  sites[{"call", "C"}] = sites.at({"call", "B"});
  std::map<std::string, RegionLinkInventory> expected{{"one", facts}};
  RegionLinkUnit unit{"one", &facts, &rows};
  const auto run = [&] {
    return checkRegionGlobalLink(expected, std::span(&unit, 1),
                                 {{"global", false}});
  };
  auto &call = rows.at("call").globals;
  call.invokesFunctionPointers = true;
  call.obligations.push_back(
      {Family::FunctionPointers, {"global", {}}, false, "borrow", "call"});
  rows.at("target").globals.accesses.writesAll = true;
  if (run().status != Status::Satisfied)
    return 1; // Registration alone is not invocation.
  rows.at("adapter").globals.invokesNativeCallbacks = true;
  auto proof = run();
  if (proof.status != Status::Conflict || proof.conversions.size() != 2 ||
      proof.conversions[0].site != "A" || proof.conversions[1].site != "B")
    return 2;
  call.invokesFunctionPointers = false;
  if (run().status != Status::Incomplete)
    return 3;
  call.invokesFunctionPointers = true;
  sites.at({"call", "B"}).targetBody = "missing";
  expected.at("one") = facts;
  if (run().status != Status::Incomplete)
    return 4;
  sites.at({"call", "B"}).targetBody = "target";
  sites.at({"call", "B"}).family = static_cast<Family>(99);
  expected.at("one") = facts;
  if (run().status != Status::Incomplete)
    return 5;
  sites.at({"call", "B"}).family = Family::NativeCallbacks;
  expected.at("one") = facts;
  rows.at("target") = determinedRegionRelations("different", {});
  rows.at("target").globals.known = true;
  if (run().status != Status::Incomplete)
    return 6;
  rows.at("target") = empty;
  rows.at("adapter").globals.outputs.push_back(
      {RegionGlobalOutput::Kind::MutableInput, 0, {"global", {}}, true});
  if (run().status != Status::Incomplete)
    return 7;
  rows.at("adapter") = empty;
  rows.erase("target");
  if (run().status != Status::Incomplete)
    return 8;
  rows.emplace("target", empty);
  rows.at("target").globals.accesses.reads.push_back({"unresolved", {}});
  if (run().status != Status::Incomplete)
    return 9;
  rows.at("target") = empty;
  rows.at("target").determined = false;
  return run().status == Status::Incomplete ? 0 : 10;
}

// Compare all two-family graphs, including cycles, with reachability computed
// by iterating the two-bit frontier. No conversion is itself a call.
GTI_UNIT_TEST(region_global_link_family_graphs) {
  using namespace lang;
  using Family = RegionGlobalObligation::Family;
  using Status = RegionLinkProof::Status;
  auto empty = determinedRegionRelations("shape", {});
  empty.globals.known = true;
  PackageRelations rows{
      {"entry", empty}, {"native", empty}, {"pointer", empty}};
  RegionLinkInventory inventory;
  for (const auto &[id, row] : rows)
    inventory.positions.emplace(id, row.positions);
  inventory.conversions[{"entry", "one"}] = {Family::NativeCallbacks, "unit",
                                             "native"};
  inventory.conversions[{"entry", "two"}] = {Family::FunctionPointers, "unit",
                                             "pointer"};
  const RegionLinkUnit unit{"unit", &inventory, &rows};
  const std::map<std::string, RegionLinkInventory> expected{
      {"unit", inventory}};
  const RegionGlobalStorageKinds storage{{"state", false}};
  auto &entry = rows.at("entry").globals;
  auto &native = rows.at("native").globals;
  auto &pointer = rows.at("pointer").globals;
  for (unsigned edges = 0; edges < 16; ++edges) {
    native.invokesNativeCallbacks = edges & 1;
    native.invokesFunctionPointers = edges & 2;
    pointer.invokesNativeCallbacks = edges & 4;
    pointer.invokesFunctionPointers = edges & 8;
    for (unsigned first : {1u, 2u}) {
      entry.invokesNativeCallbacks = first == 1;
      entry.invokesFunctionPointers = first == 2;
      entry.obligations = {
          {first == 1 ? Family::NativeCallbacks : Family::FunctionPointers,
           {"state", {}},
           false,
           "loan",
           "call"}};
      unsigned reached = first, before;
      do {
        before = reached;
        if (before & 1)
          reached |= edges & 3;
        if (before & 2)
          reached |= edges >> 2;
      } while (before != reached);
      for (unsigned writers = 0; writers < 4; ++writers) {
        native.accesses.writesAll = writers & 1;
        pointer.accesses.writesAll = writers & 2;
        const auto proof =
            checkRegionGlobalLink(expected, std::span(&unit, 1), storage);
        if (proof.status !=
            ((writers & reached) ? Status::Conflict : Status::Satisfied))
          return 1;
      }
    }
  }
  return 0;
}
