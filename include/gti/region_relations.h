#pragma once

// What a body requires of its callers beyond its signature (RFC 0021, LC-7),
// for callers that do not have the body: a compiled package's functions, and
// those that an incremental build took from the previous one.
//
// The comparison run can apply a record to an omitted body. Even when a
// signature has no positions, an empty determined row proves something that
// an absent row cannot. The full analysis still judges bodies from source.
//
// Declared lifetime contracts remain obligations. They do not establish that
// foreign or virtual calls have no ambient storage effects; globals are a
// separate part of the row and may require final-link conditions.

#include "gti/region_global_effects.h"

#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lang {

// Pairs of positions in the signature's list of slots: the first outlives the
// second. The second is `staticRelationPosition` when it must be static.
using RegionRelationPairs = std::vector<std::pair<std::size_t, std::size_t>>;
inline constexpr std::size_t staticRelationPosition =
    std::numeric_limits<std::size_t>::max();

struct RegionRelations {
  // Whether the check accepted the body. If not, the pairs say nothing.
  bool determined = false;
  // Digest of the signature that the pairs use the numbering of.
  std::string positions;
  RegionRelationPairs pairs;
  // Whether what the body returns borrows from none of its receiver's own
  // parts, only from what a `mut` reference in it refers to. A loop over an
  // [[unsafe_disjoint]] cursor gives its elements that lifetime (LC-5). A row
  // that is not determined counts as borrowing the cursor.
  bool lends = false;
  // Independent of signature shape: zero lifetime slots do not imply that a
  // function touches no globals. A default row has missing global facts.
  RegionGlobalEffects globals;

  friend bool operator==(const RegionRelations &,
                         const RegionRelations &) = default;
};

// Native symbol -> what its callers must observe. A symbol without a row is
// like one whose row is not determined.
using PackageRelations = std::map<std::string, RegionRelations>;

// The row of an accepted body. `positions` is the checker's text for this
// instance's whole signature. The numbering alone is not enough: a result can
// come to mean another lifetime (as a class's own name did) under the same
// numbers, and what the body was checked against is then another promise.
[[nodiscard]] RegionRelations
determinedRegionRelations(std::string_view positions, RegionRelationPairs pairs,
                          bool lends = false);

// What a call must add for a callee whose signature has `count` positions,
// numbered as `positions` says. Nothing if that is unknown: the row is absent
// or not determined, numbers them another way, or names a position that the
// signature does not have. The caller then needs the callee's body, and
// without it cannot be checked.
[[nodiscard]] std::optional<RegionRelationPairs>
regionRelationsForCall(const RegionRelations *row, std::string_view positions,
                       std::size_t count);

// One canonical text for each row. Decoding any other text throws
// `std::invalid_argument`.
[[nodiscard]] std::string encodeRegionRelations(const RegionRelations &);
[[nodiscard]] RegionRelations decodeRegionRelations(std::string_view);

} // namespace lang
