#pragma once

#include "body.h"

namespace lang::mir_detail {
class MirInvocationQueries;
}

namespace lang::regions {
// Intern one complete set of ambient places into fresh ordinary solver roots.
// Mixed selector kinds at a common prefix widen there, preserving the effect
// codec's overlap relation. Callers must reserve every returned root and reuse
// this one table for loans and accesses; adding paths requires rebuilding it.
[[nodiscard]] std::optional<std::vector<Place>>
internGlobalPlaces(std::span<const RegionGlobalPlace>, std::uint32_t firstRoot);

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
struct GlobalInvocation {
  MirInstructionId instruction = 0;
  RegionGlobalEffects direct{.known = true};
  std::vector<CalleeKey> invokes;
};
// Actual invocation points and their sealed ambient effects. A missing boundary
// is an explicit unknown event; pure formation contributes no invocation.
[[nodiscard]] std::vector<GlobalInvocation>
bodyGlobalInvocations(const MirBody &, const MirProgram &, TypeTable &,
                      mir_detail::MirInvocationQueries &);
// Least fixed point of the actual invocation graph, separate from conversions
// used by lifetime inference. No old borrow/storage summary is proof here.
[[nodiscard]] GlobalEffectsTable
programGlobalEffects(const HirProgram &, const MirProgram &, TypeTable &,
                     const GlobalEffectsTable &local);
} // namespace lang::regions
