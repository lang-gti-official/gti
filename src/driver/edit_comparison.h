#pragma once

#include "gti/driver/compilation.h"
#include "gti/instance_identities.h"
#include "gti/llvm_backend.h"
#include "program_data.h"

#include <functional>
#include <string>
#include <vector>

namespace lang::driver::detail {

// A check of edit rebuilds, off by default. With GTI_EDIT_COMPARE=1 each
// accepted edit is also analysed as a whole program. Its diagnostics, its
// dynamic call inventory (apart from implementations the edit assumed
// omitted code still creates) and the verified MIR of every body the edit
// compiled must equal the whole program's. So must the recorded data that the
// edit links to: static storage, its initializers and the dispatch tables. Any
// difference aborts.
[[nodiscard]] bool compareEdits();

void compareAcceptedEdit(
    const CompilationRequest &request, const CompilationInputs &whole,
    std::shared_ptr<const CheckedPackageEntries> application,
    const LlvmReplacement &replacement, const ProgramData &recorded,
    const FunctionAt &functionAt, const std::vector<Diagnostic> &diagnostics,
    ProgressObserver *progress);

// Printed MIR with program-wide numbering made comparable between two
// programs: instance references become their persistent identities, and
// allocation-order ids are numbered by first occurrence.
// `lambdaType` names a semantic lambda, which a type refers to.
[[nodiscard]] std::string canonicalMirText(
    std::string text, const PersistentInstanceIdentities &,
    const std::function<std::string(std::size_t)> &lambdaType = {});

} // namespace lang::driver::detail
