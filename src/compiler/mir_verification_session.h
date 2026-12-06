#pragma once

#include "gti/frontend_work.h"
#include "gti/mir_dominance.h"
#include "gti/mir_verification_cache.h"

#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace lang {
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
  unsigned bodyJobs = 1;
  void recordBodyWorkers(unsigned workers) {
    if (work && work->mirVerificationWorkers < workers)
      work->mirVerificationWorkers = workers;
  }
  void recordRoundBody(bool reused);
  void recordEndpointBodyReuse();
  bool enabled() const { return cache != nullptr; }
  bool functionReceiptsEnabled() const;
  void prepareFunctionIdentities(const HirProgram &, const SourceGraph &,
                                 const SemanticModel &,
                                 const FailureMetadata &);
  const FunctionReceiptIdentities *identitiesFor(const MirBody &) const;
  bool reuseVerifiedFunction(const std::string &key);
  void rememberVerifiedFunction(std::string key);
  bool hasLoweringProof(const MirProgram *program, const MirBody &body,
                        std::size_t owner) const;
  VerificationSession(const VerificationSession &) = delete;
  VerificationSession &operator=(const VerificationSession &) = delete;

  std::optional<MirDominanceInfo>
  dominance(const std::vector<std::size_t> &key);
  void rememberDominance(std::vector<std::size_t> key,
                         const MirDominanceInfo &facts);
  bool knowsExclusiveBoundaries(const std::vector<std::size_t> &key);
  void rememberExclusiveBoundaries(std::vector<std::size_t> key);

private:
  friend struct LoweringRounds;
  // Only the lowerer can lend a batch to one synchronous program check.
  // The final program and any optimizer snapshots get their own checks.
  struct LoweringProofs {
    const MirProgram &program;
    std::span<const unsigned char> functions;
  };
  const LoweringProofs *lowered = nullptr;
  class ProofScope {
  public:
    ProofScope(VerificationSession *session, const LoweringProofs &proofs)
        : session(session), previous(session ? session->lowered : nullptr) {
      if (session)
        session->lowered = &proofs;
    }
    ~ProofScope() {
      if (session)
        session->lowered = previous;
    }
    ProofScope(const ProofScope &) = delete;
    ProofScope &operator=(const ProofScope &) = delete;

  private:
    VerificationSession *session;
    const LoweringProofs *previous;
  };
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
