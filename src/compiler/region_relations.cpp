#include "gti/region_relations.h"
#include "gti/region_check.h"

#include <algorithm>
#include <charconv>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include <stdexcept>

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

} // namespace lang
