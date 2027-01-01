#include "gti/region_relations.h"
#include "gti/region_check.h"

#include <algorithm>
#include <charconv>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include <set>
#include <stdexcept>
#include <tuple>

namespace lang {
namespace {

static_assert(staticRelationPosition == staticSlotPosition);

constexpr std::string_view undetermined = "?";
constexpr std::string_view staticName = "static";
constexpr std::string_view lendsElements = " lends";
constexpr std::size_t digestSize = 64;

std::string digest(std::string_view text) {
  llvm::SHA256 hash;
  hash.update(llvm::StringRef(text.data(), text.size()));
  return llvm::toHex(hash.final(), true);
}

void canonicalize(RegionRelationPairs &pairs) {
  std::ranges::sort(pairs);
  const auto repeated = std::ranges::unique(pairs);
  pairs.erase(repeated.begin(), repeated.end());
}

} // namespace

RegionRelations determinedRegionRelations(std::string_view positions,
                                          RegionRelationPairs pairs,
                                          bool lends) {
  canonicalize(pairs);
  return {true, digest(positions), std::move(pairs), lends};
}

std::optional<RegionRelationPairs>
regionRelationsForCall(const RegionRelations *row, std::string_view positions,
                       std::size_t count) {
  if (!row || !row->determined || row->positions != digest(positions) ||
      std::ranges::any_of(row->pairs, [&](const auto &pair) {
        return pair.first >= count ||
               (pair.second >= count && pair.second != staticRelationPosition);
      }))
    return std::nullopt;
  return row->pairs;
}

std::string encodeRegionRelations(const RegionRelations &row) {
  if (!row.determined) {
    if (row.globals != RegionGlobalEffects{})
      throw std::invalid_argument(
          "undetermined lifetime row carries global facts");
    return std::string(undetermined);
  }
  RegionRelationPairs pairs = row.pairs;
  canonicalize(pairs);
  std::string text = row.positions;
  for (const auto &[longer, shorter] : pairs) {
    text += ' ' + std::to_string(longer) + ':';
    text += shorter == staticRelationPosition ? std::string(staticName)
                                              : std::to_string(shorter);
  }
  if (row.lends)
    text += lendsElements;
  if (row.globals.known)
    text += " globals=" + encodeRegionGlobalEffects(row.globals);
  else if (row.globals != RegionGlobalEffects{})
    throw std::invalid_argument("unknown global effects carry facts");
  return text;
}

RegionRelations decodeRegionRelations(std::string_view text) {
  if (text == undetermined)
    return {};
  const auto original = text;
  const auto globalStart = text.find(" globals=");
  std::optional<RegionGlobalEffects> globals;
  if (globalStart != text.npos) {
    globals = decodeRegionGlobalEffects(text.substr(globalStart + 9));
    text = text.substr(0, globalStart);
  }
  RegionRelations row{true, std::string(text.substr(0, digestSize)), {}, false};
  auto rest = text.substr(std::min(digestSize, text.size()));
  const auto invalid = [] {
    throw std::invalid_argument("invalid borrow relations");
  };
  if (row.positions.size() != digestSize ||
      row.positions.find_first_not_of("0123456789abcdef") != std::string::npos)
    invalid();
  const auto number = [&] {
    std::size_t value = 0;
    const auto [end, error] =
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    if (error != std::errc{} || value == staticRelationPosition)
      invalid();
    rest.remove_prefix(static_cast<std::size_t>(end - rest.data()));
    return value;
  };
  while (rest.starts_with(' ') && rest != lendsElements) {
    rest.remove_prefix(1);
    const std::size_t longer = number();
    if (!rest.starts_with(':'))
      invalid();
    rest.remove_prefix(1);
    std::size_t shorter = staticRelationPosition;
    if (rest.starts_with(staticName))
      rest.remove_prefix(staticName.size());
    else
      shorter = number();
    row.pairs.emplace_back(longer, shorter);
  }
  row.lends = !rest.empty();
  if (globals)
    row.globals = std::move(*globals);
  if (encodeRegionRelations(row) != original)
    invalid();
  return row;
}

RegionLinkProof checkRegionGlobalLink(
    const std::map<std::string, RegionLinkInventory> &expected,
    std::span<const RegionLinkUnit> units,
    const RegionGlobalStorageKinds &storage) {
  using Family = RegionGlobalObligation::Family;
  using Site = RegionLinkProof::Site;
  using Status = RegionLinkProof::Status;
  if (units.empty() || units.size() != expected.size())
    return {};
  std::map<std::string, const PackageRelations *> linked;
  const auto valid = [](std::string_view id) {
    return !id.empty() && id.find('\0') == id.npos;
  };
  const auto resolved = [&](const RegionGlobalPlace &p) {
    return storage.contains(p.storage);
  };
  for (const auto &unit : units) {
    const auto found = expected.find(unit.identity);
    if (!valid(unit.identity) || found == expected.end() || !unit.inventory ||
        !unit.rows || !linked.emplace(unit.identity, unit.rows).second ||
        *unit.inventory != found->second ||
        unit.rows->size() != unit.inventory->positions.size())
      return {};
    for (const auto &[key, row] : *unit.rows) {
      const auto signature = unit.inventory->positions.find(key);
      const auto &effects = row.globals;
      if (!valid(key) || !row.determined || !effects.known ||
          signature == unit.inventory->positions.end() ||
          signature->second != row.positions ||
          row.positions.size() != digestSize ||
          row.positions.find_first_not_of("0123456789abcdef") !=
              std::string::npos)
        return {};
      try {
        (void)canonicalRegionGlobalEffects(effects);
      } catch (const std::invalid_argument &) {
        return {};
      }
      if (!std::ranges::all_of(effects.accesses.reads, resolved) ||
          !std::ranges::all_of(effects.accesses.writes, resolved))
        return {};
      for (const auto &output : effects.outputs)
        if (!resolved(output.place))
          return {};
      for (const auto &o : effects.obligations)
        if (!resolved(o.place) || !(o.family == Family::NativeCallbacks
                                        ? effects.invokesNativeCallbacks
                                        : effects.invokesFunctionPointers))
          return {};
    }
  }

  // Ordinary edges have already been closed by the producer. A conversion
  // adds a possible target, never an invocation. For two families the only
  // nontrivial simple path is one crossing: returning to the same family
  // adds no targets. Retain the crossing site for a two-hop diagnostic.
  struct Target {
    Site site;
    const RegionGlobalAccesses *accesses;
  };
  struct Group {
    std::vector<Target> targets;
    std::set<std::pair<std::string, std::string>> seen;
    std::optional<Site> crossing;
  };
  Group native, pointers;
  for (const auto &[unit, inventory] : expected)
    for (const auto &[key, conversion] : inventory.conversions) {
      const auto &[owner, site] = key;
      const auto destination = linked.find(conversion.targetUnit);
      if (!valid(site) || !inventory.positions.contains(owner) ||
          conversion.family > Family::FunctionPointers ||
          destination == linked.end())
        return {};
      const auto target = destination->second->find(conversion.targetBody);
      if (target == destination->second->end() ||
          !target->second.globals.outputs.empty())
        return {};
      const auto &effects = target->second.globals;
      const bool isNative = conversion.family == Family::NativeCallbacks;
      auto &group = isNative ? native : pointers;
      if (!group.seen.emplace(conversion.targetUnit, conversion.targetBody)
               .second)
        continue;
      group.targets.push_back({{unit, owner, site}, &effects.accesses});
      if (!group.crossing && (isNative ? effects.invokesFunctionPointers
                                       : effects.invokesNativeCallbacks))
        group.crossing = group.targets.back().site;
    }

  // Obligations on converted bodies still apply, even in a recursive family.
  // Test individual contributors so the diagnostic identifies the conversion
  // responsible for an access, including a conversion in another package.
  std::set<std::tuple<Family, RegionGlobalPlace, bool>> checked;
  for (const auto &[unit, rows] : linked)
    for (const auto &[body, row] : *rows)
      for (const auto &o : row.globals.obligations) {
        if (!checked.emplace(o.family, o.place, o.exclusive).second)
          continue;
        const bool isNative = o.family == Family::NativeCallbacks;
        const auto &first = isNative ? native : pointers;
        const auto &second = isNative ? pointers : native;
        const auto conflict = [&](const Target &target) {
          return regionGlobalAccessConflicts(*target.accesses, o.place,
                                             o.exclusive,
                                             storage.at(o.place.storage));
        };
        const auto direct = std::ranges::find_if(first.targets, conflict);
        if (direct != first.targets.end())
          return {Status::Conflict, unit, body, o, {direct->site}};
        if (first.crossing) {
          const auto indirect = std::ranges::find_if(second.targets, conflict);
          if (indirect != second.targets.end())
            return {Status::Conflict,
                    unit,
                    body,
                    o,
                    {*first.crossing, indirect->site}};
        }
      }
  return {.status = Status::Satisfied};
}

} // namespace lang
