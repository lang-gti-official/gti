#pragma once

#include "../../src/compiler/staged_region_check.h"
#include "gti/region_check.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace lang {
struct StagedRegionCheckTestAccess {
  // What an analysis hands to the program that a constant or a macro runs.
  static std::unique_ptr<StagedRegionCheck> make(RegionSchemeProvider &schemes,
                                                 const SourceManager &sources,
                                                 std::string compilation) {
    return std::unique_ptr<StagedRegionCheck>(
        new StagedRegionCheck(schemes, sources, std::move(compilation)));
  }
  // The decision about a program that has no message from the checker.
  static std::vector<Diagnostic> decide(RegionSchemeProvider &schemes,
                                        const RegionCheckReport &report,
                                        const HirProgram &hir,
                                        const MirProgram &mir) {
    const SourceManager sources;
    StagedRegionCheck check(schemes, sources, "main.gti");
    const bool accepted = check.decide(report, {}, hir, mir);
    auto errors = check.errors();
    // A refusal without a message, or a message without a refusal.
    if (accepted != errors.empty())
      errors.push_back({});
    return errors;
  }
};
} // namespace lang
