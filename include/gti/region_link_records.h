#pragma once

#include "gti/region_relations.h"

namespace lang {
struct FrontendResult;
enum class MirBodyKind;
// Verified generated boundary coverage for comparison only. Absence means
// incomplete; no runtime provider is retained from inspectMir.
[[nodiscard]] std::optional<RegionRelations>
hostedStartupRegionComparison(const FrontendResult &);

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
// Same persistent owner identity as the producer, including a separately
// named hosted-startup owner. Unknown/ambiguous names cannot prove coverage.
using RegionLinkBodyNames =
    std::map<std::pair<MirBodyKind, std::size_t>, std::string>;
[[nodiscard]] RegionLinkBodyNames
regionLinkBodyNames(const FrontendResult &built);
} // namespace lang
