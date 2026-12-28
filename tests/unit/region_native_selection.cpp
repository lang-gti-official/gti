// Selected native code needs exact paired records and its selected dependency
// closure even when no HIR call happens to bind an entry in an archive.
#include "../../src/driver/compilation_pipeline.h"
#include "../../src/driver/compiled_module_archive.h"
#include "../temporary_directory.h"
#include "gti/driver/compiled_scalar_library.h"
#include "gti/driver/native_toolchain.h"
#include "unit_test.h"
#include <fstream>

GTI_UNIT_TEST(region_native_selection) {
  using namespace lang;
  using namespace lang::driver;
  const auto hash = compiled_module::hash;
  std::vector<LibraryBundleMember> objects{{"package.o", "first"},
                                           {"package.o", "dependency"}};
  const auto make = [&](std::string name, const LibraryBundleMember &object) {
    RegionSelectedNativeUnit unit;
    unit.library = hash(name);
    unit.artifactDigest = hash(name + " archive");
    unit.nativeClosure = hash(name + " closure");
    unit.objectName = object.name;
    unit.objectDigest = hash(object.bytes);
    unit.records.first.emplace();
    auto row = determinedRegionRelations("private signature", {});
    row.globals.known = true;
    unit.records.first->positions.emplace("private", row.positions);
    unit.records.second.emplace("private", row);
    return unit;
  };
  std::vector<RegionSelectedNativeUnit> units{make("first", objects[0]),
                                              make("dependency", objects[1])};
  units[0].dependencies.push_back({units[1].library, units[1].artifactDigest});
  for (auto &unit : units)
    unit.selectionDigest = unit.digest();
  if (!completeRegionNativeSelection(objects, units))
    return 1;
  for (int mutation = 0; mutation != 15; ++mutation) {
    auto changed = units;
    auto code = objects;
    if (mutation == 0)
      changed.pop_back();
    else if (mutation == 1)
      code.push_back({"scalar.o", "no inventory"});
    else if (mutation == 2)
      changed[1].records.first.reset();
    else if (mutation == 3)
      changed[1].records.second.clear();
    else if (mutation == 4)
      changed[1].records.second.at("private").globals.known = false;
    else if (mutation == 5)
      changed[1].artifactDigest = hash("replacement");
    else if (mutation == 6)
      changed[0].dependencies.push_back(changed[0].dependencies.front());
    else if (mutation == 7)
      changed[1].library = changed[0].library;
    else if (mutation == 8)
      code[0].bytes += "changed";
    else if (mutation == 9)
      changed[1].nativeClosure.clear();
    else if (mutation == 10)
      changed[1].objectDigest = changed[0].objectDigest;
    else if (mutation == 11)
      changed[0].dependencies.front().library = hash("missing");
    else if (mutation == 12)
      changed[0].dependencies.clear();
    else if (mutation == 13)
      changed[0].nativeClosure = hash("other closure");
    else
      changed[0].records.second.at("private").globals.invokesNativeCallbacks =
          true;
    // First twelve exercise consistency even when independently sealed.
    if (mutation < 12 && mutation != 2 && mutation != 3 && mutation != 4)
      for (auto &unit : changed)
        unit.selectionDigest = unit.digest();
    if (completeRegionNativeSelection(code, changed))
      return 2 + mutation;
  }
  // An archive that was valid before relocation loses its selection
  // evidence until the active source closure has been re-established.
  units.front().bindClosure(hash("relocated"));
  if (completeRegionNativeSelection(objects, units))
    return 17;
  units.front().bindClosure({});
  if (completeRegionNativeSelection(objects, units))
    return 18;
  units.front().bindClosure(units.front().nativeClosure);
  if (!completeRegionNativeSelection(objects, units))
    return 19;
  // The actual files handed to the native tool must still match. Exercise
  // both native operand encodings and substitution after staging.
  gti_test::TemporaryDirectory directory;
  const auto main = directory.root() / "main.o";
  const auto first = directory.root() / "first.o";
  const auto second = directory.root() / "second.o";
  std::ofstream(main) << "application";
  std::ofstream(first) << objects[0].bytes;
  std::ofstream(second) << objects[1].bytes;
  CompilationResult result;
  result.status = CompilationStatus::Success;
  result.artifact = BackendArtifact{.kind = BackendArtifactKind::Object,
                                    .objects = {"application"}};
  const MirBodyAddress address{MirBodyKind::Function, 1};
  const RegionLinkBodyNames owners{{{address.kind, address.owner}, "private"}};
  const LlvmMaterialization emitted{.complete = true,
                                    .definitions = {{"private", address}},
                                    .objectDigests = {hash("application")}};
  result.applicationRegionLinkSelection =
      detail::bindApplicationRegionLinkSelection(units[0].records, owners,
                                                 emitted, *result.artifact);
  const auto matches = [&](NativeInputs inputs) {
    NativeLinkRequest request("compiler", main, directory.root() / "exe",
                              inputs);
    return matchStagedRegionObjects(request, result, objects, units);
  };
  NativeInputs inputs;
  inputs.libraryFiles = {first, second};
  if (!matches(inputs))
    return 20;
  inputs.orderedLinkOperands = {{NativeLinkOperandKind::File, second.string()},
                                {NativeLinkOperandKind::File, first.string()}};
  if (matches(inputs))
    return 21;
  std::swap(inputs.orderedLinkOperands.front(),
            inputs.orderedLinkOperands.back());
  if (!matches(inputs))
    return 22;
  std::ofstream(second) << "substitution";
  if (matches(inputs))
    return 23;
  std::ofstream(second) << objects[1].bytes;
  std::ofstream(main) << "substitution";
  if (matches(inputs))
    return 24;
  // A complete empty per-unit inventory is distinct from an absent one.
  for (auto &unit : units) {
    unit.records.first.emplace();
    unit.records.second.clear();
  }
  for (auto &unit : units)
    unit.selectionDigest = unit.digest();
  if (!completeRegionNativeSelection(objects, units))
    return 15;
  return 0;
}
