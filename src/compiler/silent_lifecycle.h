#pragma once

#include "gti/mir.h"
#include "mir_storage_effects.h"
#include "mir_text_contracts.h"

#include <set>
#include <string_view>
#include <vector>

namespace lang::mir_detail {

// A caller that sees only the declaration of a constructor or destructor
// takes it to use no storage but the object's own, to form no callback and to
// leave no borrow behind. Returns what makes that wrong, or nothing.
[[nodiscard]] std::string_view
silentLifecycle(const MirProgram &, const std::vector<MirStorageSummary> &,
                std::size_t id, HirClassInstanceId owner, const MirBody &,
                const std::set<SymbolId> &constants);
[[nodiscard]] std::string_view
silentConstructor(const MirProgram &, const std::vector<MirStorageSummary> &,
                  const MirConstructorInstance &,
                  const std::set<SymbolId> &constants);
[[nodiscard]] std::string_view
silentDestructor(const MirProgram &, const std::vector<MirStorageSummary> &,
                 const MirDestructorInstance &,
                 const std::set<SymbolId> &constants);

} // namespace lang::mir_detail
