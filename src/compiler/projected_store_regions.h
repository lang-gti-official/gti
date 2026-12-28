#pragma once

// Private post-analysis comparison support. Field meaning comes exclusively
// from the caller's actual semantic region provider. This maps places; it does
// not check value flow, variance, retention, protection, or MIR provenance.
#include "gti/region_scheme.h"
#include "gti/semantic_model.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace lang {

struct ProjectedStoreRegionSlot {
  std::vector<std::size_t> arguments;
  std::size_t slot = 0;
  SchemeRegion source = staticSchemeRegion;
  SchemeRegion destination = staticSchemeRegion;
};

struct ProjectedStoreRegionMapping {
  SchemeOwner owner;
  RegionType source;
  RegionType destination;
  std::vector<ProjectedStoreRegionSlot> slots;
};

// Call only after semantic checking, with the same analysis's model/provider.
// Missing observations and incomplete mappings are unknown, never empty
// effects. Scheme-region numbers are scoped to `owner`, not stable artifact
// identities.
[[nodiscard]] inline std::optional<ProjectedStoreRegionMapping>
mapProjectedStoreRegions(RegionSchemeProvider &provider,
                         const SemanticModel &model,
                         const ProjectedStoreObservation &observation) {
  if (!observation.owner || !observation.assignment || !observation.value ||
      !observation.source)
    return std::nullopt;
  // The same field shape may occur in several assignments. Do not map a
  // detached row or a substitution from a different instance's model.
  const auto &rows = model.projectedStoreObservations();
  const auto found = rows.find(observation.assignment);
  if (found == rows.end() || &found->second != &observation)
    return std::nullopt;
  const FunctionInfo *function = model.findFunction(*observation.owner);
  if (!function || !function->id || function->ownerClass != 0)
    return std::nullopt;
  const SchemeOwner owner{SchemeOwner::Kind::Function, function->id};
  const RegionScheme &body = provider.regionScheme(owner);
  if (body.incomplete || body.owner != owner || body.receiver ||
      body.parameters.size() != function->parameterTypes.size() ||
      body.regions.empty() ||
      body.regions.front().kind != SchemeRegionKind::Static)
    return std::nullopt;

  const auto exactShape = [&](const auto &self,
                              const RegionType &type) -> bool {
    if (type.packExpansion || !type.binder.empty() ||
        !type.binder.printable().bounds.empty() ||
        type.arguments.size() != type.erased.arguments.size())
      return false;
    for (std::size_t i = 0; i < type.arguments.size(); ++i)
      if (type.arguments[i].erased != type.erased.arguments[i] ||
          !self(self, type.arguments[i]))
        return false;
    return true;
  };

  // Do not reconstruct elision, aliases or nested type slots from TypeRef.
  // Every number must already belong to the owning function's actual scheme.
  const auto inDomain = [&](const auto &self, const RegionType &type) -> bool {
    if (!exactShape(exactShape, type) ||
        type.erased.kind == SemanticType::Unknown ||
        type.erased.kind == SemanticType::TypeParameter ||
        type.erased.kind == SemanticType::TypePack ||
        type.erased.isAssociatedTypeProjection() ||
        type.arguments.size() != type.erased.arguments.size())
      return false;
    for (SchemeRegion region : type.regions)
      if (region >= body.regions.size() ||
          body.regions[region].kind == SchemeRegionKind::Bound)
        return false;
    return std::ranges::all_of(type.arguments, [&](const auto &argument) {
      return self(self, argument);
    });
  };
  const auto referent = [](RegionType type) -> std::optional<RegionType> {
    while (type.erased.kind == SemanticType::Reference) {
      if (type.arguments.size() != 1)
        return std::nullopt;
      auto inner = type.arguments.front();
      type = std::move(inner);
    }
    return type;
  };
  const auto erasedReferent = [](SemanticType type) {
    while (type.kind == SemanticType::Reference && type.arguments.size() == 1) {
      auto inner = type.arguments.front();
      type = std::move(inner);
    }
    return type;
  };
  const auto project =
      [&](const ProjectedStorePlace &place) -> std::optional<RegionType> {
    if (!place.parameter || place.parameter > body.parameters.size() ||
        place.fields.size() != place.fieldOwners.size())
      return std::nullopt;
    RegionType type = body.parameters[place.parameter - 1];
    if (!inDomain(inDomain, type))
      return std::nullopt;
    for (std::size_t i = 0; i < place.fields.size(); ++i) {
      auto object = referent(std::move(type));
      if (!object || object->erased != place.fieldOwners[i] ||
          object->erased.kind != SemanticType::Class || !place.fields[i])
        return std::nullopt;
      const auto *binding = model.findBinding(*place.fields[i]);
      if (!binding || !binding->symbol)
        return std::nullopt;
      const RegionScheme &open = provider.regionScheme(
          {SchemeOwner::Kind::Class, object->erased.classId});
      if (open.incomplete || !open.receiver ||
          open.owner !=
              SchemeOwner{SchemeOwner::Kind::Class, object->erased.classId})
        return std::nullopt;
      const SchemeMember *selected = nullptr;
      for (const auto &member : open.members)
        if (member.kind == SchemeMember::Kind::Field &&
            member.selection == binding->symbol) {
          if (selected)
            return std::nullopt;
          selected = &member;
        }
      if (!selected || open.regions.empty() ||
          open.regions.front().kind != SchemeRegionKind::Static)
        return std::nullopt;
      const auto memberDomain = [&](const auto &self,
                                    const RegionType &part) -> bool {
        if (!exactShape(exactShape, part) ||
            std::ranges::any_of(part.regions, [&](SchemeRegion region) {
              return region >= open.regions.size() ||
                     open.regions[region].kind == SchemeRegionKind::Bound;
            }))
          return false;
        return std::ranges::all_of(part.arguments, [&](const auto &argument) {
          return self(self, argument);
        });
      };
      if (!memberDomain(memberDomain, selected->type) ||
          !memberDomain(memberDomain, *open.receiver))
        return std::nullopt;
      RegionSubstitution substitution;
      RegionBindingRemainder remainder;
      if (!bindRegionType(*open.receiver, *object, substitution, remainder) ||
          !remainder.differing.empty() || !remainder.bounds.empty())
        return std::nullopt;
      // Substitute every class-domain region explicitly. An unbound class
      // number must not accidentally equal an unrelated function-domain number.
      constexpr auto absent = std::numeric_limits<SchemeRegion>::max();
      substitution.regions.emplace(staticSchemeRegion, staticSchemeRegion);
      for (SchemeRegion region = 1; region < open.regions.size(); ++region)
        substitution.regions.try_emplace(region, absent);
      const RegionTypes member = provider.substituteRegionTypes(
          {selected->type}, substitution, {},
          [] { return std::numeric_limits<SchemeRegion>::max(); });
      if (member.incomplete || member.types.size() != 1 ||
          !inDomain(inDomain, member.types.front()))
        return std::nullopt;
      type = member.types.front();
    }
    auto value = referent(std::move(type));
    if (!value || value->erased != erasedReferent(place.type) ||
        !inDomain(inDomain, *value))
      return std::nullopt;
    return value;
  };
  auto source = project(*observation.source);
  auto destination = project(observation.destination);
  if (!source || !destination || source->erased != destination->erased)
    return std::nullopt;
  std::vector<std::pair<SchemeRegion, SchemeRegion>> differences;
  if (!pairRegions(*source, *destination, differences))
    return std::nullopt;

  ProjectedStoreRegionMapping result{
      .owner = owner, .source = *source, .destination = *destination};
  // Enumeration of provider-owned slots only; no type-specific lifetime rules.
  const auto enumerate = [&](const auto &self, const RegionType &from,
                             const RegionType &to,
                             std::vector<std::size_t> path) -> bool {
    if (from.erased != to.erased || !exactShape(exactShape, from) ||
        !exactShape(exactShape, to) ||
        from.regions.size() != to.regions.size() ||
        from.arguments.size() != to.arguments.size())
      return false;
    for (std::size_t i = 0; i < from.regions.size(); ++i)
      result.slots.push_back({path, i, from.regions[i], to.regions[i]});
    for (std::size_t i = 0; i < from.arguments.size(); ++i) {
      auto child = path;
      child.push_back(i);
      if (!self(self, from.arguments[i], to.arguments[i], std::move(child)))
        return false;
    }
    return true;
  };
  if (!enumerate(enumerate, *source, *destination, {}) || result.slots.empty())
    return std::nullopt;
  return result;
}

} // namespace lang
