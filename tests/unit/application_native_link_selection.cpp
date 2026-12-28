// Native application evidence covers every materialized owner and remains
// bound to the exact ordered objects; private/generated/startup gaps stay open.
#include "../../src/driver/compilation_pipeline.h"
#include "../../src/driver/compiled_module_archive.h"
#include "gti/application_functions.h"
#include "unit_test.h"

#include <algorithm>
#include <utility>

GTI_UNIT_TEST(application_native_link_selection) {
  using namespace lang;
  using namespace lang::driver;
  const MirBodyAddress privateBody{MirBodyKind::Function, 1};
  const MirBodyAddress hiddenBody{MirBodyKind::Function, 2};
  const MirBodyAddress startup{MirBodyKind::HostedStartup, 0};
  const RegionLinkBodyNames owners{
      {{privateBody.kind, privateBody.owner}, "private"},
      {{hiddenBody.kind, hiddenBody.owner}, "hidden"},
      {{startup.kind, startup.owner}, "hosted-startup"}};
  auto row = determinedRegionRelations("private signature", {});
  row.globals.known = true;
  RegionLinkRecords records{RegionLinkInventory{}, {{"private", row}}};
  records.first->positions.emplace("private", row.positions);
  records.first->conversions.emplace(
      std::pair{"private", "site"},
      RegionConversion{RegionGlobalObligation::Family::FunctionPointers,
                       std::string(applicationScope), "private"});
  const BackendArtifact artifact{.kind = BackendArtifactKind::Object,
                                 .extension = ".o",
                                 .objects = {"object one"}};
  const LlvmMaterialization materialized{
      .complete = true,
      .definitions = {{"private.native", privateBody}},
      .objectDigests = {compiled_module::hash("object one")}};
  const auto bind = [&](const LlvmMaterialization &seen) {
    CompilationResult result;
    result.status = CompilationStatus::Success;
    result.artifact = artifact;
    result.applicationRegionLinkSelection =
        detail::bindApplicationRegionLinkSelection(records, owners, seen,
                                                   artifact);
    return result;
  };
  auto complete = bind(materialized);
  if (!selectedApplicationRegionLinkRecords(complete))
    return 1;
  auto changed = complete;
  changed.artifact->objects.front() += "changed";
  if (selectedApplicationRegionLinkRecords(changed))
    return 2;
  changed = complete;
  changed.artifact->objects.push_back("object two");
  if (detail::bindApplicationRegionLinkSelection(records, owners, materialized,
                                                 *changed.artifact))
    return 12;
  auto both = materialized;
  both.objectDigests.push_back(compiled_module::hash("object two"));
  both.definitions.push_back({"private.native", privateBody, 1});
  auto pair = changed;
  const auto accepts = [&] {
    pair.applicationRegionLinkSelection =
        detail::bindApplicationRegionLinkSelection(records, owners, both,
                                                   *pair.artifact);
    return selectedApplicationRegionLinkRecords(pair) != nullptr;
  };
  if (!accepts())
    return 17;
  std::swap(pair.artifact->objects[0], pair.artifact->objects[1]);
  if (accepts())
    return 18;
  pair = changed;
  both.definitions.back().objectIndex = 2;
  if (accepts())
    return 19;
  auto empty = materialized;
  empty.definitions.clear();
  if (selectedApplicationRegionLinkRecords(bind(empty)))
    return 13;
  auto noBytes = artifact;
  noBytes.objects.front().clear();
  if (detail::bindApplicationRegionLinkSelection(records, owners, materialized,
                                                 noBytes))
    return 14;
  if (selectedApplicationRegionLinkRecords(changed))
    return 3;
  changed = complete;
  changed.artifact->objects.pop_back();
  if (selectedApplicationRegionLinkRecords(changed))
    return 4;
  changed = complete;
  changed.applicationRegionLinkSelection->rows.at("private").lends = true;
  if (selectedApplicationRegionLinkRecords(changed))
    return 5;
  auto incomplete = materialized;
  incomplete.complete = false;
  if (selectedApplicationRegionLinkRecords(bind(incomplete)))
    return 6;
  auto stale = bind(incomplete);
  if (!stale.applicationRegionLinkSelection)
    return 15;
  stale.applicationRegionLinkSelection->pendingOwners.clear();
  stale.applicationRegionLinkSelection->ownersComplete = true;
  if (selectedApplicationRegionLinkRecords(stale))
    return 16;
  // A hidden body is not covered by another body's public relation. A
  // startup owner is not implicitly covered by main or by the runtime name.
  for (const auto &definition :
       {LlvmMaterializedDefinition{"hidden.native", hiddenBody},
        LlvmMaterializedDefinition{"startup.native", startup},
        LlvmMaterializedDefinition{"generated.callback", std::nullopt},
        LlvmMaterializedDefinition{"alias.target", std::nullopt}}) {
    auto observed = materialized;
    observed.definitions.push_back(definition);
    const auto result = bind(observed);
    if (!result.applicationRegionLinkSelection ||
        result.applicationRegionLinkSelection->pendingOwners.empty() ||
        selectedApplicationRegionLinkRecords(result))
      return 7;
  }
  auto unknown = materialized;
  unknown.definitions.front().body = MirBodyAddress{MirBodyKind::Function, 99};
  if (selectedApplicationRegionLinkRecords(bind(unknown)))
    return 8;
  auto duplicate = materialized;
  duplicate.definitions.push_back(duplicate.definitions.front());
  if (selectedApplicationRegionLinkRecords(bind(duplicate)))
    return 9;
  if (detail::bindApplicationRegionLinkSelection({}, owners, materialized,
                                                 artifact))
    return 10;
  // No-op/edit-built records and object-only cache hits have no new bound
  // selection until a complete materialization observation proves one.
  CompilationResult restored;
  restored.status = CompilationStatus::Success;
  restored.artifact = artifact;
  if (selectedApplicationRegionLinkRecords(restored))
    return 11;
  auto generated = materialized;
  generated.definitions.push_back(
      {"arbitrary.renamed.abi", std::nullopt, 0,
       LlvmGeneratedAbiOperation::FailureOriginatorV1});
  generated.pendingNativeRequirements.push_back(
      {LlvmNativeRequirementKind::GeneratedAbiMemoryServices, 0});
  auto pending = bind(generated);
  if (!pending.applicationRegionLinkSelection ||
      !pending.applicationRegionLinkSelection->ownersComplete ||
      pending.applicationRegionLinkSelection->generatedAbiOwners.size() != 1 ||
      pending.applicationRegionLinkSelection->inventory != *records.first ||
      pending.applicationRegionLinkSelection->rows != records.second ||
      selectedApplicationRegionLinkRecords(pending))
    return 30;
  // A requirement is unconditional, not discharged by deleting its helper.
  generated.definitions.pop_back();
  auto removed = bind(generated);
  if (!removed.applicationRegionLinkSelection ||
      !removed.applicationRegionLinkSelection->ownersComplete ||
      selectedApplicationRegionLinkRecords(removed))
    return 31;
  // Removing pending facts cannot turn their authenticated receipt into a
  // proof.
  removed.applicationRegionLinkSelection->pendingNativeRequirements.clear();
  if (selectedApplicationRegionLinkRecords(removed))
    return 32;
  pending.applicationRegionLinkSelection->pendingNativeRequirements.clear();
  if (selectedApplicationRegionLinkRecords(pending))
    return 33;
  pending.applicationRegionLinkSelection->generatedAbiOwners.clear();
  if (selectedApplicationRegionLinkRecords(pending))
    return 34;
  generated = materialized;
  generated.definitions.push_back({"__gti_failure_originate_v1", std::nullopt});
  if (selectedApplicationRegionLinkRecords(bind(generated)))
    return 35;
  generated.definitions.back().generatedAbi =
      LlvmGeneratedAbiOperation::FailureOriginatorV1;
  const auto missingRequirement = bind(generated);
  if (!missingRequirement.applicationRegionLinkSelection ||
      missingRequirement.applicationRegionLinkSelection->ownersComplete)
    return 36;
  generated.pendingNativeRequirements.push_back(
      {LlvmNativeRequirementKind::GeneratedAbiMemoryServices, 1});
  if (bind(generated).applicationRegionLinkSelection)
    return 37;
  generated.pendingNativeRequirements.front().objectIndex = 0;
  generated.definitions.back().body = privateBody;
  const auto ambiguousGenerated = bind(generated);
  if (!ambiguousGenerated.applicationRegionLinkSelection ||
      ambiguousGenerated.applicationRegionLinkSelection->ownersComplete)
    return 38;
  auto twoUnits = materialized;
  twoUnits.objectDigests.push_back(compiled_module::hash("object two"));
  twoUnits.pendingNativeRequirements.push_back(
      {LlvmNativeRequirementKind::GeneratedAbiMemoryServices, 0});
  auto twoObjects = artifact;
  twoObjects.objects.push_back("object two");
  if (detail::bindApplicationRegionLinkSelection(records, owners, twoUnits,
                                                 twoObjects))
    return 39;
  return 0;
}
