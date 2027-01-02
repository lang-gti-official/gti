// What the lifetime check of a build itself saw, without an observer: an
// analysis that an observer can change gets no proof, and nothing is built
// from it.
#pragma once

#include "gti/frontend.h"
#include "gti/region_check.h"

#include <utility>

namespace region_observed {
inline lang::FrontendOptions options() {
  lang::FrontendOptions result;
  result.regionObservation = {.enabled = true, .digests = true};
  return result;
}

inline const lang::RegionCheckReport *
report(const lang::FrontendResult &built) {
  return built.regionObservation ? built.regionObservation->report.get()
                                 : nullptr;
}

// Gives the program the rows by which a later link could judge it. No build
// makes them while no finished body is reused.
inline void judgeForLink(lang::FrontendResult &built) {
  lang::PackageRelations rows;
  if (const auto *checked = report(built))
    for (const auto &body : checked->bodies)
      if (const auto *row = built.mir.regionRelations(body.address);
          row && body.verdict == lang::RegionVerdict::Accepted)
        rows.emplace(
            checked->names.at({body.address.kind, body.address.owner}).instance,
            *row);
  built.regionLinkJudgments = std::move(rows);
}
} // namespace region_observed
