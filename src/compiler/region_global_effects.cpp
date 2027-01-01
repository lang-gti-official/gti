#include "gti/region_global_effects.h"
#include "gti/region_link_records.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>

namespace lang {
namespace {
constexpr std::size_t limit = 65536;
[[noreturn]] void invalid() {
  throw std::invalid_argument("invalid global borrow effects");
}
template <class T> void canonical(std::vector<T> &rows) {
  if (rows.size() > limit)
    invalid();
  std::ranges::sort(rows);
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
}
void identity(std::string_view value, bool empty = false) {
  if ((!empty && value.empty()) || value.size() > limit ||
      value.find('\0') != value.npos)
    invalid();
}
void place(const RegionGlobalPlace &value) {
  identity(value.storage);
  if (value.projections.size() > 256)
    invalid();
  for (const auto &part : value.projections) {
    using K = RegionGlobalProjection::Kind;
    if (part.kind > K::Owner)
      invalid();
    identity(part.identity, part.kind == K::Owner);
    if (part.kind == K::Owner && !part.identity.empty())
      invalid();
    if (part.kind == K::ConstantIndex) {
      std::uint64_t index = 0;
      const auto [end, error] =
          std::from_chars(part.identity.data(),
                          part.identity.data() + part.identity.size(), index);
      if (error != std::errc{} ||
          end != part.identity.data() + part.identity.size() ||
          std::to_string(index) != part.identity)
        invalid();
    }
  }
}
struct Writer {
  std::string text = "G3;";
  void number(std::size_t n) { text += std::to_string(n) + ";"; }
  void string(std::string_view s) {
    number(s.size());
    constexpr std::string_view hex = "0123456789abcdef";
    for (const unsigned char c : s) {
      text += hex[c >> 4];
      text += hex[c & 15];
    }
  }
  void location(const RegionGlobalPlace &p) {
    string(p.storage);
    number(p.projections.size());
    for (const auto &part : p.projections) {
      number(static_cast<unsigned>(part.kind));
      string(part.identity);
    }
  }
};
struct Reader {
  std::string_view rest;
  std::size_t number() {
    const auto split = rest.find(';');
    if (split == rest.npos || split == 0)
      invalid();
    std::size_t result = 0;
    const auto token = rest.substr(0, split);
    const auto [end, error] =
        std::from_chars(token.data(), token.data() + token.size(), result);
    if (error != std::errc{} || end != token.data() + token.size() ||
        std::to_string(result) != token)
      invalid();
    rest.remove_prefix(split + 1);
    return result;
  }
  std::size_t count(std::size_t bound = limit) {
    const auto result = number();
    if (result > bound)
      invalid();
    return result;
  }
  bool boolean() { return count(1) != 0; }
  std::string string() {
    const auto size = count();
    if (size > rest.size() / 2)
      invalid();
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
      const auto high = hex.find(rest[2 * i]);
      const auto low = hex.find(rest[2 * i + 1]);
      if (high == hex.npos || low == hex.npos)
        invalid();
      result += static_cast<char>((high << 4) | low);
    }
    rest.remove_prefix(2 * size);
    return result;
  }
  RegionGlobalPlace location() {
    RegionGlobalPlace p;
    p.storage = string();
    const auto size = count(256);
    for (std::size_t i = 0; i < size; ++i) {
      const auto kind =
          count(static_cast<unsigned>(RegionGlobalProjection::Kind::Owner));
      p.projections.push_back(
          {static_cast<RegionGlobalProjection::Kind>(kind), string()});
    }
    place(p);
    return p;
  }
};
} // namespace

RegionGlobalEffects canonicalRegionGlobalEffects(RegionGlobalEffects row) {
  if (!row.known) {
    if (row != RegionGlobalEffects{})
      invalid();
    return row;
  }
  canonical(row.accesses.reads);
  canonical(row.accesses.writes);
  canonical(row.obligations);
  canonical(row.outputs);
  for (const auto *set : {&row.accesses.reads, &row.accesses.writes})
    for (const auto &p : *set)
      place(p);
  for (const auto &o : row.obligations) {
    if (o.family > RegionGlobalObligation::Family::FunctionPointers)
      invalid();
    identity(o.borrowSite);
    identity(o.callSite);
    place(o.place);
  }
  for (const auto &o : row.outputs) {
    if (o.kind > RegionGlobalOutput::Kind::MutableInput)
      invalid();
    place(o.place);
  }
  return row;
}
std::string encodeRegionGlobalEffects(const RegionGlobalEffects &input) {
  const auto row = canonicalRegionGlobalEffects(input);
  if (!row.known)
    return "?";
  Writer w;
  w.number(row.accesses.readsAll);
  w.number(row.accesses.writesAll);
  w.number(row.accesses.readsForeign);
  w.number(row.accesses.writesForeign);
  w.number(row.invokesNativeCallbacks);
  w.number(row.invokesFunctionPointers);
  for (const auto *set : {&row.accesses.reads, &row.accesses.writes}) {
    w.number(set->size());
    for (const auto &p : *set)
      w.location(p);
  }
  w.number(row.obligations.size());
  for (const auto &o : row.obligations) {
    w.number(static_cast<unsigned>(o.family));
    w.location(o.place);
    w.number(o.exclusive);
    w.string(o.borrowSite);
    w.string(o.callSite);
  }
  w.number(row.outputs.size());
  for (const auto &o : row.outputs) {
    w.number(static_cast<unsigned>(o.kind));
    w.number(o.slot);
    w.location(o.place);
    w.number(o.exclusive);
    w.number(o.widened);
  }
  return w.text;
}
RegionGlobalEffects decodeRegionGlobalEffects(std::string_view text) {
  if (text == "?")
    return {};
  if (!text.starts_with("G3;"))
    invalid();
  Reader r{text.substr(3)};
  RegionGlobalEffects row;
  row.known = true;
  row.accesses.readsAll = r.boolean();
  row.accesses.writesAll = r.boolean();
  row.accesses.readsForeign = r.boolean();
  row.accesses.writesForeign = r.boolean();
  row.invokesNativeCallbacks = r.boolean();
  row.invokesFunctionPointers = r.boolean();
  for (auto *set : {&row.accesses.reads, &row.accesses.writes}) {
    const auto size = r.count();
    for (std::size_t i = 0; i < size; ++i)
      set->push_back(r.location());
  }
  auto size = r.count();
  for (std::size_t i = 0; i < size; ++i) {
    RegionGlobalObligation o;
    o.family = static_cast<RegionGlobalObligation::Family>(r.count(1));
    o.place = r.location();
    o.exclusive = r.boolean();
    o.borrowSite = r.string();
    o.callSite = r.string();
    row.obligations.push_back(std::move(o));
  }
  size = r.count();
  for (std::size_t i = 0; i < size; ++i) {
    RegionGlobalOutput o;
    o.kind = static_cast<RegionGlobalOutput::Kind>(r.count(1));
    o.slot = r.number();
    o.place = r.location();
    o.exclusive = r.boolean();
    o.widened = r.boolean();
    row.outputs.push_back(std::move(o));
  }
  if (!r.rest.empty() || encodeRegionGlobalEffects(row) != text)
    invalid();
  return row;
}
RegionGlobalOutput
projectRegionGlobalOutput(const RegionGlobalOutput &origin,
                          std::span<const RegionGlobalProjection> suffix,
                          std::optional<std::size_t> widenAt) {
  if (widenAt && *widenAt > suffix.size())
    invalid();
  auto result = origin;
  place(result.place);
  if (result.widened)
    return result;
  const auto count = widenAt.value_or(suffix.size());
  if (count > 256 - result.place.projections.size())
    invalid();
  result.place.projections.insert(result.place.projections.end(),
                                  suffix.begin(), suffix.begin() + count);
  result.widened = widenAt.has_value();
  place(result.place);
  return result;
}
std::optional<RegionGlobalEffects>
remapRegionGlobalEffects(const RegionGlobalEffects *row,
                         std::span<const std::optional<std::size_t>> slots,
                         std::size_t targetSlotCount) {
  if (!row || !row->known)
    return std::nullopt;
  auto result = *row;
  for (auto &origin : result.outputs) {
    if (origin.slot >= slots.size() || !slots[origin.slot] ||
        *slots[origin.slot] >= targetSlotCount)
      return std::nullopt;
    origin.slot = *slots[origin.slot];
  }
  canonical(result.outputs);
  return result;
}

bool regionGlobalPlacesOverlap(const RegionGlobalPlace &a,
                               const RegionGlobalPlace &b) {
  place(a);
  place(b);
  if (a.storage != b.storage)
    return false;
  for (std::size_t i = 0;
       i < std::min(a.projections.size(), b.projections.size()); ++i) {
    const auto &x = a.projections[i], &y = b.projections[i];
    if (x == y)
      continue;
    // Only matching selector kinds establish disjointness. A malformed or
    // differently lowered route never proves that two locations are separate.
    return x.kind != y.kind || x.kind == RegionGlobalProjection::Kind::Owner;
  }
  return true;
}
bool regionGlobalAccessConflicts(const RegionGlobalAccesses &effects,
                                 const RegionGlobalPlace &loan, bool exclusive,
                                 std::optional<bool> foreignStorage) {
  place(loan);
  if (effects.writesAll || (exclusive && effects.readsAll) ||
      (foreignStorage.value_or(true) &&
       (effects.writesForeign || (exclusive && effects.readsForeign))))
    return true;
  const auto overlaps = [&](const auto &p) {
    return regionGlobalPlacesOverlap(p, loan);
  };
  return std::ranges::any_of(effects.writes, overlaps) ||
         (exclusive && std::ranges::any_of(effects.reads, overlaps));
}
bool regionGlobalObligationsSatisfied(
    const RegionGlobalEffects &row, const RegionGlobalEffects *nativeCallbacks,
    const RegionGlobalEffects *functionPointers,
    const RegionGlobalStorageKinds *storageKinds) {
  if (!row.known)
    return false;
  const auto complete = [](const RegionGlobalEffects *targets) {
    return targets && targets->known && targets->obligations.empty() &&
           targets->outputs.empty() && !targets->invokesNativeCallbacks &&
           !targets->invokesFunctionPointers;
  };
  if ((row.invokesNativeCallbacks && !complete(nativeCallbacks)) ||
      (row.invokesFunctionPointers && !complete(functionPointers)))
    return false;
  for (const auto &o : row.obligations) {
    if (o.family > RegionGlobalObligation::Family::FunctionPointers)
      return false;
    const auto *targets =
        o.family == RegionGlobalObligation::Family::NativeCallbacks
            ? nativeCallbacks
            : functionPointers;
    if (!complete(targets))
      return false;
    std::optional<bool> foreign;
    if (targets->accesses.readsForeign || targets->accesses.writesForeign) {
      if (!storageKinds)
        return false;
      const auto found = storageKinds->find(o.place.storage);
      if (found == storageKinds->end())
        return false;
      foreign = found->second;
    }
    if (regionGlobalAccessConflicts(targets->accesses, o.place, o.exclusive,
                                    foreign))
      return false;
  }
  return true;
}

namespace {
constexpr std::size_t linkInventoryWireLimit = 16U * 1024U * 1024U;
constexpr std::string_view linkInventoryMagic = "L1;";

void linkInventoryPosition(std::string_view digest) {
  if (digest.size() != 64 ||
      digest.find_first_not_of("0123456789abcdef") != digest.npos)
    invalid();
}

void linkInventoryConversion(const RegionLinkInventory &inventory,
                             const std::pair<std::string, std::string> &key,
                             const RegionConversion &conversion) {
  identity(key.first);
  identity(key.second);
  identity(conversion.targetUnit);
  identity(conversion.targetBody);
  if (!inventory.positions.contains(key.first) ||
      conversion.family > RegionGlobalObligation::Family::FunctionPointers)
    invalid();
}
} // namespace

std::string encodeRegionLinkInventory(const RegionLinkInventory &inventory) {
  if (inventory.positions.size() > limit ||
      inventory.conversions.size() > limit)
    invalid();
  Writer writer;
  writer.text = linkInventoryMagic;
  writer.number(inventory.positions.size());
  for (const auto &[body, positions] : inventory.positions) {
    identity(body);
    linkInventoryPosition(positions);
    writer.string(body);
    writer.string(positions);
    if (writer.text.size() > linkInventoryWireLimit)
      invalid();
  }
  writer.number(inventory.conversions.size());
  for (const auto &[key, conversion] : inventory.conversions) {
    linkInventoryConversion(inventory, key, conversion);
    writer.string(key.first);
    writer.string(key.second);
    writer.number(static_cast<unsigned>(conversion.family));
    writer.string(conversion.targetUnit);
    writer.string(conversion.targetBody);
    if (writer.text.size() > linkInventoryWireLimit)
      invalid();
  }
  if (writer.text.size() > linkInventoryWireLimit)
    invalid();
  return writer.text;
}

RegionLinkInventory decodeRegionLinkInventory(std::string_view text) {
  if (text.size() > linkInventoryWireLimit ||
      !text.starts_with(linkInventoryMagic))
    invalid();
  Reader reader{text.substr(linkInventoryMagic.size())};
  RegionLinkInventory inventory;
  const auto bodies = reader.count();
  for (std::size_t i = 0; i < bodies; ++i) {
    auto body = reader.string();
    auto positions = reader.string();
    identity(body);
    linkInventoryPosition(positions);
    // Reject before insertion: neither equal nor conflicting repeats are valid.
    if (!inventory.positions.emplace(std::move(body), std::move(positions))
             .second)
      invalid();
  }
  const auto conversions = reader.count();
  for (std::size_t i = 0; i < conversions; ++i) {
    auto owner = reader.string();
    auto site = reader.string();
    RegionConversion conversion;
    conversion.family = static_cast<RegionGlobalObligation::Family>(
        reader.count(static_cast<unsigned>(
            RegionGlobalObligation::Family::FunctionPointers)));
    conversion.targetUnit = reader.string();
    conversion.targetBody = reader.string();
    auto key = std::pair{std::move(owner), std::move(site)};
    linkInventoryConversion(inventory, key, conversion);
    if (!inventory.conversions.emplace(std::move(key), std::move(conversion))
             .second)
      invalid();
  }
  if (!reader.rest.empty() || encodeRegionLinkInventory(inventory) != text)
    invalid();
  return inventory;
}

namespace {
constexpr std::string_view linkRecordsMagic = "R1;";

void checkLinkRow(const RegionRelations &row, std::string_view positions) {
  if (!row.determined || !row.globals.known || row.positions != positions ||
      std::ranges::any_of(row.pairs, [](const auto &pair) {
        return pair.first == staticRelationPosition;
      }))
    invalid();
  for (const auto &obligation : row.globals.obligations)
    if (!(obligation.family == RegionGlobalObligation::Family::NativeCallbacks
              ? row.globals.invokesNativeCallbacks
              : row.globals.invokesFunctionPointers))
      invalid();
}
} // namespace

std::string
encodeRegionLinkRecords(const std::optional<RegionLinkInventory> &inventory,
                        const PackageRelations &rows) {
  if (!inventory && rows.empty())
    return {};
  if (!inventory || inventory->positions.size() != rows.size())
    invalid();
  Writer writer;
  writer.text = linkRecordsMagic;
  const auto append = [&](std::string_view field) {
    writer.number(field.size());
    if (writer.text.size() > regionLinkRecordsLimit ||
        field.size() > regionLinkRecordsLimit - writer.text.size())
      invalid();
    writer.text.append(field);
  };
  append(encodeRegionLinkInventory(*inventory));
  // Use the inventory's canonical order, but repeat each owner explicitly.
  // Equal signatures do not make two bodies' effects interchangeable.
  for (const auto &[body, positions] : inventory->positions) {
    const auto found = rows.find(body);
    if (found == rows.end())
      invalid();
    checkLinkRow(found->second, positions);
    append(body);
    append(encodeRegionRelations(found->second));
  }
  return writer.text;
}

RegionLinkRecords decodeRegionLinkRecords(std::string_view text) {
  if (text.empty())
    return {};
  if (text.size() > regionLinkRecordsLimit ||
      !text.starts_with(linkRecordsMagic))
    invalid();
  Reader reader{text.substr(linkRecordsMagic.size())};
  const auto field = [&]() {
    const auto size = reader.number();
    if (size > reader.rest.size())
      invalid();
    const auto result = reader.rest.substr(0, size);
    reader.rest.remove_prefix(size);
    return result;
  };
  RegionLinkRecords records;
  auto &[inventory, rows] = records;
  inventory = decodeRegionLinkInventory(field());
  for (const auto &[body, positions] : inventory->positions) {
    if (field() != body)
      invalid();
    auto row = decodeRegionRelations(field());
    checkLinkRow(row, positions);
    rows.emplace(body, std::move(row));
  }
  if (!reader.rest.empty())
    invalid();
  return records;
}
} // namespace lang
