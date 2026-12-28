#pragma once

#include "gti/diagnostic.h"
#include "gti/hir.h"
#include "gti/mir.h"
#include "gti/semantic_model.h"

#include <string>
#include <vector>

namespace lang {
namespace mir_detail {
class NativeBorrowVerification;
}

// User diagnostics for MIR's borrow audits (mir_borrow_audits.h). MIR is the
// authority for both: the raw-pointer audit's live-borrow finding
// (GTI-S2102, an audit warning that strict mode promotes) and the
// cross-function persistent-storage rejection (GTI-S2045). Every finding is
// anchored at its instruction's HIR source; `fallbackSource` names the file
// for the rare instruction with no source at all.
[[nodiscard]] std::vector<Diagnostic>
mirRawAuditDiagnostics(const MirProgram &program, const HirProgram &hir,
                       const std::string &fallbackSource);

[[nodiscard]] std::vector<Diagnostic> mirPersistentStorageDiagnostics(
    const MirProgram &program, const HirProgram &hir,
    const std::string &fallbackSource,
    std::vector<MirBodyAddress> &packageSources,
    const mir_detail::NativeBorrowVerification *native = nullptr);

// Task consumption (draft RFC 0015): a task that a normal path may destroy
// while it is still owned (GTI-S2137), or that a `?` exit leaves owned
// (GTI-S2138).
[[nodiscard]] std::vector<Diagnostic>
mirTaskConsumptionDiagnostics(const MirProgram &program, const HirProgram &hir,
                              const std::string &fallbackSource);

// Values of [[not_across_await]] types held across a suspension (GTI-S2141),
// anchored at the `await`, or at the `?` whose exit waits for tasks.
// `semantics` says which classes are declared so.
[[nodiscard]] std::vector<Diagnostic>
mirAwaitHoldDiagnostics(const MirProgram &program, const HirProgram &hir,
                        const SemanticModel &semantics,
                        const std::string &fallbackSource);

} // namespace lang
