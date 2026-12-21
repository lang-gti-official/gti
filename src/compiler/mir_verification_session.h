#pragma once

#include "gti/frontend_work.h"
#include "gti/mir_dominance.h"
#include "gti/mir_verification_cache.h"

#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace lang {
class LoweringReuse;
struct StagedEffects;
class SourceGraph;
class SemanticModel;
class HirProgram;
class FailureMetadata;
} // namespace lang
namespace lang::mir_detail {
struct FunctionReceiptIdentities;

// Explicitly scoped to one frontend invocation. The cache owns facts across
// revisions, while the counters belong to this invocation.
class VerificationSession final {
public:
  VerificationSession(MirVerificationCache *cache, FrontendWorkMetrics *work,
                      bool procedural = false);
  const LoweringReuse *lowerings = nullptr;
  unsigned bodyJobs = 1;
  // Set while preparing a staged closure whose effects a proof may keep.
  StagedEffects *effects = nullptr;
  void recordBodyWorkers(unsigned workers) {
    if (work && work->mirVerificationWorkers < workers)
      work->mirVerificationWorkers = workers;
  }
  void recordRoundBody(bool reused);
  void recordEndpointBodyReuse();
  bool enabled() const { return cache != nullptr; }
  bool functionReceiptsEnabled() const;
  // The verified program goes on to a package's backend.
  bool producesPackage = false;
  void prepareFunctionIdentities(const HirProgram &, const SourceGraph &,
                                 const SemanticModel &,
                                 const FailureMetadata &);
  const FunctionReceiptIdentities *identitiesFor(const MirBody &) const;
  bool reuseVerifiedFunction(const std::string &key);
  void rememberVerifiedFunction(std::string key);
  VerificationSession(const VerificationSession &) = delete;
  VerificationSession &operator=(const VerificationSession &) = delete;

  std::optional<MirDominanceInfo>
  dominance(const std::vector<std::size_t> &key);
  void rememberDominance(std::vector<std::size_t> key,
                         const MirDominanceInfo &facts);
  bool knowsExclusiveBoundaries(const std::vector<std::size_t> &key);
  void rememberExclusiveBoundaries(std::vector<std::size_t> key);

private:
  void noteReceipt(const std::string &key);
  void noteBoundaries(const std::vector<std::size_t> &key);
  std::mutex effectsMutex; // Bodies are verified on several threads.
  MirVerificationCache *cache;
  FrontendWorkMetrics *work;
  bool procedural;
  std::shared_ptr<const FunctionReceiptIdentities> identities;
};
// Called after the body verifier validates block, expression and instruction
// identities and derives marker counts from the current executable body.
std::optional<std::pair<MirBlockId, MirInstructionId>>
conflictingExpressionBoundaries(const MirBody &body,
                                const std::vector<std::size_t> &markerCounts,
                                const MirDominanceInfo &dominance,
                                VerificationSession *reuse);
} // namespace lang::mir_detail
