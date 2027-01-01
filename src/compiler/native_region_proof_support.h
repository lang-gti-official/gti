#pragma once

#include "gti/hir.h"
#include "gti/region_check.h"
#include <algorithm>
#include <utility>

namespace lang {
class Frontend;

// Proof coverage of compile-time instances in one accepted, paired frontend
// graph. This is local to that transaction, never a report flag or cache row.
class NativeConstantCoverage final {
public:
  [[nodiscard]] bool covers(const HirConstantInstances::Instance &instance,
                            const RegionSchemeProvider &provider) const {
    return provider_ == &provider &&
           std::ranges::any_of(instances_, [&](const auto &known) {
             return known.sameBody(instance);
           });
  }

private:
  NativeConstantCoverage(const RegionSchemeProvider &provider,
                         std::vector<HirConstantInstances::Instance> instances)
      : provider_(&provider), instances_(std::move(instances)) {}
  const RegionSchemeProvider *provider_;
  std::vector<HirConstantInstances::Instance> instances_;
  friend class Frontend;
  friend struct NativeConstantCoverageTestAccess;
};

// Public checkRegions remains strict. Only final private issuance supplies
// coverage obtained from its own successfully checked wider graph.
[[nodiscard]] RegionCheckReport
checkRegionsWithConstantCoverage(const HirProgram &hir, const MirProgram &mir,
                                 RegionSchemeProvider &schemes,
                                 const NativeConstantCoverage *coverage,
                                 RegionProgram judged = RegionProgram::Whole);
} // namespace lang
