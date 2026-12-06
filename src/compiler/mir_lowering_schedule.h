#pragma once

#include "gti/mir_effects.h"
#include <span>

namespace lang::mir_detail {
void deriveComponentFailures(const MirProgram &program,
                             std::span<const MirBodyAddress> pending,
                             MirDefinedFailureEffects &effects);

// A level contains independent components. Only a recursive component can
// observe a previous version of one of its own members.
struct LoweringLevel {
  std::vector<MirBodyAddress> singletons;
  std::vector<std::vector<MirBodyAddress>> cycles;
};
std::vector<LoweringLevel> loweringSchedule(const HirProgram &source,
                                            const MirProgram &signatures);
} // namespace lang::mir_detail
