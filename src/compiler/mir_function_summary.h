#pragma once

#include "mir_carrier_flow.h"
#include "mir_storage_effects.h"

namespace lang::mir_detail {

// Inputs whose opaque owned contents can be read, by source formal (a pack
// occupies a single slot). These seed candidates only. The verifier proves
// each entry dependency independently from executable MIR.
struct OwnedContentInputs {
  bool receiver = false;
  std::vector<std::size_t> parameters;
  bool operator==(const OwnedContentInputs &) const = default;
};

// The caller-visible projection deliberately has no callee-local write sites,
// places or loan numbers. A missing formal mapping never authorizes a store.
struct CallRetention {
  std::vector<MirRetainingStoreEffect> effects;
  std::optional<std::vector<MirCarrierRoot>> returnedOrigins;
  std::map<MirCarrierRoot, std::size_t> formals;
  bool complete = false;

  [[nodiscard]] std::optional<std::size_t> parameter(MirCarrierRoot root) const;
};

// A summary borrows the immutable signature table. Project expensive dimensions
// only when consumed. Unrequested dimensions stay unknown, never empty proofs.
// These values do not grant authority to skip verification of executable MIR.
struct MirFunctionSummary {
  const MirFunctionContract &contract;
  std::optional<std::size_t> copiedReferenceParameter;
  // Disengaged means the solver has not run. Even a known incomplete
  // projection may contain obligations that a caller must inherit.
  std::optional<CallRetention> retention;
  // Caller storage a call may store a borrow into, once a finished component
  // has settled it: disengaged until then, an engaged nullopt when unknown.
  std::optional<std::optional<std::vector<MirCarrierRoot>>> storeTargets;
  OwnedContentInputs ownedContents;
  MirStorageSummary storage;

  static std::optional<std::size_t>
  copiedParameter(const MirFunctionInstance &);
  static CallRetention projectRetention(const MirFunctionInstance &,
                                        const MirRetainingStoreEffects &);
  static MirFunctionSummary derive(const MirFunctionInstance &,
                                   MirCarrierAnalysis &, MirStorageSummary,
                                   OwnedContentInputs);
};

// Domain-separated canonical encoding for one checked instance universe.
// Stable cross-build declaration identities are a separate concern.
[[nodiscard]] std::string functionSummaryKey(const MirFunctionSummary &summary);

} // namespace lang::mir_detail
