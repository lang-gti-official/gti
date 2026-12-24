#pragma once

#include "gti/hir.h"
#include "gti/mir.h"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lang {

// Loan end points derived by MIR from a body's own statement tree and value
// uses. MIR is the single authority for body-local borrow validity (see
// docs/architecture/mir.md, "Body-local lifetime validity"); this derivation
// replaces the semantic end points that HIR used to transport.
struct MirDerivedLoanEnds {
  // Loans retired after a statement completes.
  std::unordered_map<HirStatementId, std::vector<MirLoanId>> after;
  // Loans retired on entry to an if statement's then/else branch.
  std::unordered_map<HirStatementId, std::vector<MirLoanId>> thenEntry;
  std::unordered_map<HirStatementId, std::vector<MirLoanId>> elseEntry;
  // Loans retired on entry to one switch arm.
  std::map<std::pair<HirStatementId, std::size_t>, std::vector<MirLoanId>>
      switchArmEntry;
  // Loans retired once the first operand of a logical or conditional value
  // completes, before it branches, with the statement that evaluates it. No
  // operand it evaluates later uses them. They also keep the endpoint above,
  // which then finds them already retired.
  std::unordered_map<HirValueId, std::vector<MirLoanId>> afterFirstOperand;
  std::unordered_map<MirLoanId, HirStatementId> retiredInOperand;
  // Development: loans left to their region's exit, with the statement whose
  // completion would otherwise have ended them.
  std::unordered_map<MirLoanId, HirStatementId> regionExit;
  // Stored groups that the first lowering rooted at the storage they borrow.
  std::unordered_set<MirLoanId> rooted;

  [[nodiscard]] bool empty() const {
    return after.empty() && thenEntry.empty() && elseEntry.empty() &&
           switchArmEntry.empty() && regionExit.empty();
  }
};

// The loan facts liveness reads, independent of which layer recorded them.
struct LoanFacts {
  std::size_t id = 0;
  // A reference loan (as opposed to a stored carrier group).
  bool reference = false;
  std::vector<HirBindingId> carriers;
  // When the finalized MIR carrier flow is complete, these occurrences
  // replace binding-global reader lists. Copies and replacement versions
  // then keep separate uses even when they occupied the same source binding.
  std::optional<std::vector<HirValueId>> exactUseValues;
  std::vector<HirStatementId> exactUseStatements;
  // Partial MIR facts add uses to the conservative reader lists. They must
  // never replace those lists unless the complete-flow proof succeeded.
  std::vector<HirValueId> additionalUseValues;
  std::vector<HirStatementId> additionalUseStatements;
  bool scopeBound = false;
  // Carriers added because MIR carrier flow shows they retain this loan
  // through other storage (a record holding a reference to the carrier, for
  // example). They are uses of the loan, not exclusive aliases of its place.
  std::vector<HirBindingId> retainedCarriers;
  HirValueId producedBy = 0;
  std::size_t parent = 0;
  std::size_t storedDependency = 0;
  std::vector<std::size_t> dependencyParents;
  bool entry = false;
  bool lifecycleBound = false;
  AccessMode access = AccessMode::ReadOnly;
  // Root symbol of the borrowed place, for conflicting-write detection.
  SymbolId placeRoot = 0;
};

[[nodiscard]] MirDerivedLoanEnds
deriveLoanEnds(const HirBody &body, const std::vector<LoanFacts> &loans,
               const std::function<std::size_t(HirBindingId)> &retainedLoanOf);

} // namespace lang
