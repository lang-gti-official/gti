#include "../staged_region_check.h"

#include "../procedural_mir_queries.h"
#include "globals.h"
#include "gti/region_check.h"
#include "gti/region_relations.h"
#include "types.h"

#include <algorithm>
#include <ranges>
#include <set>

namespace lang {
namespace {

// Staging keeps only the signature of a function that cannot run during
// compilation. The interpreter and the macro host stop where one is called, by
// this same `runtimeOnly`. So nothing follows the call, no lifetime has to last
// beyond it, and the function needs nothing of its callers.
void recordStops(MirProgram &mir, RegionSchemeProvider &schemes) {
  // The interpreter computes the calls of these by itself.
  std::set<HirFunctionInstanceId> computed;
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir))
    if (const MirBody *const body = findMirBody(mir, address))
      for (const MirBlock &block : body->blocks)
        for (const MirInstruction &call : block.instructions)
          if (call.functionTarget && call.intrinsic != IntrinsicKind::None)
            computed.insert(*call.functionTarget);
  regions::TypeTable types(mir, schemes);
  for (const MirFunctionInstance &one : mir.functionInstances()) {
    // A call through a base can run an override, which doesn't stop.
    if (one.virtualMethod || one.overrideMethod || computed.contains(one.id))
      continue;
    // A body that is here is judged like any other. And a function where only
    // one of the two stops gets no such record.
    if ((one.definitionKind == MirDefinitionKind::Source &&
         !one.body.blocks.empty()) ||
        one.linkage != LanguageLinkage::Gti ||
        !procedural::runtimeOnly(one, true))
      continue;
    const MirClassInstance *const owner =
        one.owner ? mir.findClassInstance(*one.owner) : nullptr;
    const regions::SignatureShape *const signature = types.signature(
        {SchemeOwner::Kind::Function, one.declaration}, MirBodyKind::Function,
        one.id, owner ? &owner->type : nullptr, one.typeArguments,
        one.parameterTypes, &one.returnType);
    // Without a signature the check refuses the call itself.
    if (signature)
      mir.recordRegionRelations(
          {MirBodyKind::Function, one.id},
          determinedRegionRelations(regions::numbering(*signature), {}));
  }
}

} // namespace

bool StagedRegionCheck::accepts(const HirProgram &hir, MirProgram &mir) {
  recordStops(mir, schemes);
  RegionCheckReport report = regions::checkStaged(hir, mir, schemes);
  settleRegionBodies(hir, mir, schemes, report);
  errors_ = regionCheckDiagnostics(report, hir, mir, sources, compilation);
  resultEscapes_ =
      !errors_.empty() && expression != 0 &&
      std::ranges::all_of(report.bodies, [&](const RegionBodyReport &body) {
        if (body.verdict == RegionVerdict::Accepted)
          return true;
        const MirFunctionInstance *const entry =
            body.address.kind == MirBodyKind::Function
                ? mir.findFunctionInstance(body.address.owner)
                : nullptr;
        return entry && entry->declaration == expression &&
               body.verdict == RegionVerdict::Rejected &&
               !body.errors.empty() &&
               std::ranges::all_of(body.errors, [](const auto &error) {
                 return error.kind == "not-static";
               });
      });
  return errors_.empty();
}

} // namespace lang
