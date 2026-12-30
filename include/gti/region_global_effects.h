#pragma once

// Pointer-free global-storage facts for a region verdict. Missing facts are
// distinct from known conservative effects and from link-time obligations.
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace lang {
struct RegionGlobalProjection {
  enum class Kind : std::uint8_t { Field, Base, Payload, ConstantIndex, Owner };
  Kind kind = Kind::Field;
  // Stable member identity, canonical decimal index, or empty for Owner.
  std::string identity;
  auto operator<=>(const RegionGlobalProjection &) const = default;
};
struct RegionGlobalPlace {
  // The owning storage inventory supplies a persistent identity, never a
  // SymbolId. Unknown indexes widen to the array prefix before recording.
  std::string storage;
  std::vector<RegionGlobalProjection> projections;
  auto operator<=>(const RegionGlobalPlace &) const = default;
};
struct RegionGlobalAccesses {
  bool readsAll = false;
  bool writesAll = false;
  std::vector<RegionGlobalPlace> reads;
  std::vector<RegionGlobalPlace> writes;
  // Native code may touch imported storage independently of GTI callbacks.
  bool readsForeign = false;
  bool writesForeign = false;
  // Whether `readsAll` and `writesAll` only stand for code that another part
  // of the program chooses, as a call through a base does in a library. The
  // program that uses the library knows that code. Not encoded: a row from
  // elsewhere claims the worst.
  bool chosenElsewhere = false;
  bool operator==(const RegionGlobalAccesses &) const = default;
};
struct RegionGlobalObligation {
  enum class Family : std::uint8_t { NativeCallbacks, FunctionPointers };
  Family family = Family::NativeCallbacks;
  RegionGlobalPlace place;
  // Shared loans forbid writes; exclusive loans also forbid reads.
  bool exclusive = false;
  // Stable source identities, retained for a two-site link diagnostic.
  std::string borrowSite;
  std::string callSite;
  auto operator<=>(const RegionGlobalObligation &) const = default;
};
struct RegionGlobalOutput {
  enum class Kind : std::uint8_t { Result, MutableInput };
  Kind kind = Kind::Result;
  // Signature slot of the result or mutable input that carries the loan.
  std::size_t slot = 0;
  RegionGlobalPlace place;
  bool exclusive = false;
  // The place is a conservative prefix (an unknown index or overlapping
  // alternative). A later reborrow must not append selectors to this prefix.
  bool widened = false;
  auto operator<=>(const RegionGlobalOutput &) const = default;
};
struct RegionGlobalEffects {
  bool known = false;
  RegionGlobalAccesses accesses;
  std::vector<RegionGlobalObligation> obligations;
  std::vector<RegionGlobalOutput> outputs;
  // Symbolic effects propagate through callers even when this body has no
  // active ambient loan and therefore no place-specific obligation.
  bool invokesNativeCallbacks = false;
  bool invokesFunctionPointers = false;
  bool operator==(const RegionGlobalEffects &) const = default;
};

// Extends a precise origin, stopping before the first overlapping/unknown
// selector. An already widened origin never regains a narrower suffix.
[[nodiscard]] RegionGlobalOutput
projectRegionGlobalOutput(const RegionGlobalOutput &,
                          std::span<const RegionGlobalProjection> suffix,
                          std::optional<std::size_t> widenAt = std::nullopt);

// Maps each source signature slot to its instantiated caller slot. A missing
// mapping for an output origin is not an empty effect: the call is unproven.
[[nodiscard]] std::optional<RegionGlobalEffects>
remapRegionGlobalEffects(const RegionGlobalEffects *,
                         std::span<const std::optional<std::size_t>> slots,
                         std::size_t targetSlotCount);

// Sorts and deduplicates facts. Invalid identities and contradictory unknown
// rows throw invalid_argument.
[[nodiscard]] RegionGlobalEffects
    canonicalRegionGlobalEffects(RegionGlobalEffects);
// The text of that form, and the only text the decoder accepts.
[[nodiscard]] std::string
encodeRegionGlobalEffects(const RegionGlobalEffects &);
[[nodiscard]] RegionGlobalEffects decodeRegionGlobalEffects(std::string_view);
[[nodiscard]] bool regionGlobalPlacesOverlap(const RegionGlobalPlace &,
                                             const RegionGlobalPlace &);
[[nodiscard]] bool
regionGlobalAccessConflicts(const RegionGlobalAccesses &,
                            const RegionGlobalPlace &, bool exclusive,
                            std::optional<bool> foreignStorage = std::nullopt);
// The supplied family summaries must already include every linked conversion
// and its transitive effects, including library/runtime callbacks. Missing
// summaries never discharge an obligation; this does not discover targets.
// A converted callable cannot expose global acquisitions to its caller, so a
// family with output acquisitions is incomplete for discharging a condition.
// A supplied inventory maps validated storage identities to their foreign
// domain. An absent identity cannot prove that a foreign-wide effect is
// disjoint.
using RegionGlobalStorageKinds = std::map<std::string, bool>;
[[nodiscard]] bool regionGlobalObligationsSatisfied(
    const RegionGlobalEffects &, const RegionGlobalEffects *nativeCallbacks,
    const RegionGlobalEffects *functionPointers,
    const RegionGlobalStorageKinds *storageKinds = nullptr);
} // namespace lang
