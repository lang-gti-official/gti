#pragma once

#include "gti/region_relations.h"

namespace lang {
struct FrontendResult;

// Authenticated by the enclosing artifact. These are per-unit observations,
// never a cached decision about the set of units in a later executable.
using RegionLinkRecords =
    std::pair<std::optional<RegionLinkInventory>, PackageRelations>;
inline constexpr std::size_t regionLinkRecordsLimit = 32U * 1024U * 1024U;

[[nodiscard]] std::string
encodeRegionLinkRecords(const std::optional<RegionLinkInventory> &inventory,
                        const PackageRelations &rows);
[[nodiscard]] RegionLinkRecords decodeRegionLinkRecords(std::string_view text);
[[nodiscard]] RegionLinkRecords
regionLinkRecordsForUnit(const FrontendResult &built, std::string_view unit);
} // namespace lang
