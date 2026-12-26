#pragma once

#include "body.h"

namespace lang::regions {
// Ambient effects from generated accesses and solved reference origins. The
// caller adds actual invocation effects separately. Missing provenance is
// unknown, never a checked empty set.
[[nodiscard]] RegionGlobalEffects bodyGlobalEffects(const GeneratedBody &,
                                                    const Solution &,
                                                    TypeTable &,
                                                    const HirProgram &);
using GlobalEffectsTable = std::map<CalleeKey, RegionGlobalEffects>;
// Least fixed point of the actual invocation graph, separate from conversions
// used by lifetime inference. No old borrow/storage summary is proof here.
[[nodiscard]] GlobalEffectsTable
programGlobalEffects(const HirProgram &, const MirProgram &, TypeTable &,
                     const GlobalEffectsTable &local);
} // namespace lang::regions
