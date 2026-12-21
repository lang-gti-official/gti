#pragma once

#include "gti/driver/compilation.h"
#include "gti/frontend.h"

#include <optional>

namespace lang::driver::detail {
void restoreInstalledDiagnosticSources(FrontendResult &result);

// Separate library producers need the checked public surface before code
// generation.
FrontendResult analyzeForArtifact(
    const CompilationRequest &, CompilationInputs, ProgressObserver *,
    std::shared_ptr<const CheckedPackageEntries> application = {});
// With `retain`, a successful generation moves the analysis there.
CompilationResult generateArtifact(const CompilationRequest &, FrontendResult,
                                   Backend &, ProgressObserver *,
                                   FrontendResult *retain = nullptr);

class ApplicationRecords;
// Compiles only what was edited since a recorded build. Nothing if that does
// not suffice.
std::optional<CompilationResult> compileEdited(const CompilationRequest &,
                                               CompilationInputs,
                                               ProgressObserver *,
                                               ApplicationRecords &);
} // namespace lang::driver::detail
