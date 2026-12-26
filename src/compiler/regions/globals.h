#pragma once

#include "body.h"

namespace lang::regions {
// Query a body only with its independently verified solution. These helpers
// retain absence separately from a checked empty set of ambient origins.
struct GlobalLoanOrigins {
  bool known = false;
  // Parallel to GeneratedBody::problem.loans. An empty entry means that
  // this loan has no ambient origin; missing provenance clears known.
  std::vector<std::vector<GlobalOrigin>> loans;
};
[[nodiscard]] GlobalLoanOrigins bodyGlobalLoanOrigins(const GeneratedBody &,
                                                      const Solution &,
                                                      TypeTable &,
                                                      const HirProgram &);

struct GlobalObservedAccess {
  Point at = 0;
  MirInstructionId instruction = 0;
  GlobalOrigin origin;
  AccessKind kind = AccessKind::Read;
  std::optional<LoanIndex> through;
};
struct GlobalAccessOrigins {
  bool known = false;
  std::vector<GlobalObservedAccess> accesses;
};
[[nodiscard]] GlobalAccessOrigins bodyGlobalAccessOrigins(const GeneratedBody &,
                                                          const Solution &,
                                                          TypeTable &,
                                                          const HirProgram &);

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
