#include "../staged_region_check.h"

#include "../diagnostic_registry.h"
#include "../procedural_mir_queries.h"
#include "body.h"
#include "globals.h"
#include "gti/region_check.h"
#include "gti/region_relations.h"
#include "types.h"

#include <algorithm>
#include <optional>
#include <ranges>
#include <set>

namespace lang {
namespace {

// Staging keeps only the signature of a function that cannot run during
// compilation. The interpreter and the macro host stop where one is called, by
// this same `runtimeOnly`. So nothing follows the call, no lifetime has to last
// beyond it, and the function needs nothing of its callers.
void recordStops(const HirProgram &hir, MirProgram &mir,
                 RegionSchemeProvider &schemes) {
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
  // The interpreter stops at a constructor by this same `runtimeOnly`. A
  // program of a macro has no such constructor.
  for (const MirConstructorInstance &one : mir.constructorInstances()) {
    if (!procedural::runtimeOnly(one))
      continue;
    const HirConstructorInstance *const declared =
        hir.findConstructorInstance(one.id);
    const MirClassInstance *const owner = mir.findClassInstance(one.owner);
    if (!declared || declared->declaration == 0 || !owner)
      continue;
    const regions::SignatureShape *const signature =
        types.signature({SchemeOwner::Kind::Constructor, declared->declaration},
                        MirBodyKind::Constructor, one.id, &owner->type,
                        one.typeArguments, one.parameterTypes, nullptr);
    if (signature)
      mir.recordRegionRelations(
          {MirBodyKind::Constructor, one.id},
          determinedRegionRelations(regions::numbering(*signature), {}));
  }
}

// A body that has something to judge. A signature has none: a call of it needs
// a record, or its caller is refused.
bool hasCode(const MirProgram &mir, MirBodyAddress address,
             const MirBody &body) {
  if (address.kind == MirBodyKind::Constructor)
    if (const auto *const one = mir.findConstructorInstance(address.owner);
        one && one->definitionKind == MirDefinitionKind::Source &&
        std::ranges::any_of(one->initializers, regions::needsInstruction))
      return true;
  return std::ranges::any_of(body.blocks, [](const MirBlock &block) {
    return !block.instructions.empty() || block.terminator.value.has_value();
  });
}

// The first body that keeps the program from being accepted, if any. It asks
// the program which bodies there are, and not the report.
std::optional<MirBodyAddress> unproven(const RegionCheckReport &report,
                                       const MirProgram &mir) {
  std::set<std::pair<MirBodyKind, std::size_t>> accepted;
  for (const RegionBodyReport &body : report.bodies) {
    if (body.verdict != RegionVerdict::Accepted || !body.row.determined ||
        !body.errors.empty() || !body.unsupported.empty() ||
        body.verification || body.missingConstant)
      return body.address;
    accepted.emplace(body.address.kind, body.address.owner);
  }
  if (!mir.incompleteBodies().empty())
    return mir.incompleteBodies().front();
  for (const MirBodyAddress address : enumerateMirBodyAddresses(mir)) {
    if (accepted.contains({address.kind, address.owner}))
      continue;
    const MirBody *const body = findMirBody(mir, address);
    if (!body || hasCode(mir, address, *body))
      return address;
  }
  return std::nullopt;
}

} // namespace

bool StagedRegionCheck::accepts(const HirProgram &hir, MirProgram &mir) {
  recordStops(hir, mir, schemes);
  RegionCheckReport report = regions::checkStaged(hir, mir, schemes);
  settleRegionBodies(hir, mir, schemes, report);
  return decide(report,
                regionCheckDiagnostics(report, hir, mir, sources, compilation),
                hir, mir);
}

bool StagedRegionCheck::decide(const RegionCheckReport &report,
                               std::vector<Diagnostic> messages,
                               const HirProgram &hir, const MirProgram &mir) {
  errors_ = std::move(messages);
  const std::optional<MirBodyAddress> open = unproven(report, mir);
  if (open && errors_.empty()) {
    const auto name = report.names.find({open->kind, open->owner});
    const bool named =
        name != report.names.end() && !name->second.declaration.empty();
    errors_.push_back(
        makeDiagnostic(DiagnosticId::RegionProofIncomplete,
                       regionDeclaration(hir, *open)
                           .value_or(SourceSpan{compilation, 0, 0, 1}),
                       {named ? name->second.declaration : "this body"}));
  }
  resultEscapes_ =
      open && expression != 0 &&
      std::ranges::any_of(report.bodies,
                          [](const RegionBodyReport &body) {
                            return body.verdict != RegionVerdict::Accepted;
                          }) &&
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
  return !open && errors_.empty();
}

} // namespace lang
