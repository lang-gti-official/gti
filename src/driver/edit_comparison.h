#pragma once

#include "gti/application_functions.h"
#include "gti/driver/compilation.h"
#include "gti/frontend.h"
#include "gti/instance_identities.h"
#include "gti/llvm_backend.h"
#include "program_data.h"

#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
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

// Returns the whole program.
// `packageSources` says which functions the build that left the record took
// from the sources of packages. The edit kept those.
[[nodiscard]] FrontendResult compareAcceptedEdit(
    const CompilationRequest &request, const CompilationInputs &whole,
    std::shared_ptr<const CheckedPackageEntries> application,
    const LlvmReplacement &replacement, const ProgramData &recorded,
    const FunctionAt &functionAt, const std::vector<Diagnostic> &diagnostics,
    const PackageSourceChoice &packageSources, ProgressObserver *progress);

// Aborts unless the whole program has these diagnostics, with an error.
void compareRefusedEdit(const CompilationRequest &request,
                        CompilationInputs whole,
                        const CheckedPackageEntries &application,
                        const std::vector<Diagnostic> &diagnostics,
                        ProgressObserver *progress);

// An edit keeps what it assumed of an implementation that is gone, so what its
// kept bodies take from a view can be worse than a whole build finds.
struct AssumedViews {
  // The views that lost an implementation.
  std::set<std::string> gone;
  // Those with an implementation that is still there, holds or destroys one of
  // these views, and is for that reason worse in the record than it is now.
  std::set<std::string> behind;
};
[[nodiscard]] AssumedViews assumedViews(const ApplicationInventory &recorded,
                                        const ApplicationInventory &whole);

// Printed MIR with program-wide numbering made comparable between two
// programs: instance references become their persistent identities, and
// allocation-order ids are numbered by first occurrence.
// `lambdaType` names a semantic lambda, which a type refers to.
[[nodiscard]] std::string canonicalMirText(
    std::string text, const PersistentInstanceIdentities &,
    const std::function<std::string(std::size_t)> &lambdaType = {});

// Types and fields are numbered in the order of their declarations, which an
// edit can add to. This writes their names into the text of a body.
[[nodiscard]] std::string nameDeclarations(const std::string &text,
                                           const FrontendResult &);

// The verified MIR of each body of a whole program, by its kind and persistent
// identity, so that those of two programs can be compared.
using BodyTexts = std::map<std::pair<unsigned, std::string>, std::string>;
[[nodiscard]] BodyTexts bodyTexts(const FrontendResult &whole);

} // namespace lang::driver::detail
