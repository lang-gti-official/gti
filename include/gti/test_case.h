#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lang {

// The label following the slash in a named test identity. Cached catalogs
// and source attributes must accept the same bytes, including spaces.
[[nodiscard]] bool validTestCaseLabel(std::string_view label);

class SourceGraph;
class SourceManager;
struct TargetInfo;

// For excluding entire suites only. A missing result requires normal
// compilation. An empty catalog denotes a legacy entry point.
[[nodiscard]] std::optional<std::vector<std::string>>
writtenTestCases(const SourceGraph &graph, const SourceManager &sources,
                 const TargetInfo &target);

} // namespace lang
