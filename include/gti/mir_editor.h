#pragma once

#include "gti/mir.h"
#include "gti/mir_verifier.h"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace lang {

class MirBodyAnalysisManager;

void rebuildMirReachability(MirBody &body);
// Whether control can get to `target` when a branch on a literal takes only
// its own side. Reachability above keeps both sides.
[[nodiscard]] bool mirBlockIsExecutable(const MirBody &body, MirBlockId target);
[[nodiscard]] bool rebuildMirValueUses(MirBody &body);
// The use index rebuildMirValueUses stores, built without changing `body`:
// `uses[v - 1]` lists the uses of value `v`. False when a use names no value.
[[nodiscard]] bool
collectMirValueUses(const MirBody &body,
                    std::vector<std::vector<MirValueUse>> &uses);

// One literal operand of a compute fold, carried with the type that fixes its
// evaluation domain.
struct MirComputeFoldOperand {
  Literal literal;
  SemanticType type;
};

struct MirDeadInstructionRewrite {
  MirBodyAddress body;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  HirValueId sourceValue = 0;
  HirStatementId sourceStatement = 0;
  std::optional<MirValueId> result;

  friend bool operator==(const MirDeadInstructionRewrite &,
                         const MirDeadInstructionRewrite &) = default;
};

struct MirUnreachableBlockRewrite {
  MirBlockId block = 0;
  HirValueId sourceValue = 0;
  HirStatementId sourceStatement = 0;
  std::vector<MirInstructionId> removedInstructions;

  friend bool operator==(const MirUnreachableBlockRewrite &,
                         const MirUnreachableBlockRewrite &) = default;
};

// Canonical lower-level operations used by MirEditor and coherence replay.
// Failure leaves the supplied MIR byte-identical.
[[nodiscard]] std::optional<MirScalarPromotionRewrite>
rewriteMirScalarPlace(MirBody &body, MirPlaceId place,
                      const MirProgram *program = nullptr);
[[nodiscard]] std::optional<MirDeadInstructionRewrite>
rewriteMirDeadInstruction(MirProgram &program, MirBodyAddress body,
                          MirInstructionId instruction);
[[nodiscard]] std::optional<MirUnreachableBlockRewrite>
rewriteMirUnreachableBlock(MirBody &body, MirBlockId block,
                           const MirProgram *program = nullptr);

// The single evaluation authority for MIR compute folds. Optimizer admission
// and coherence replay both use this operation.
[[nodiscard]] std::optional<Literal>
evaluateMirComputeFold(MirOperation operation,
                       const std::vector<MirComputeFoldOperand> &operands,
                       const SemanticType &resultType);

struct MirInstructionKey {
  MirBodyAddress body;
  MirInstructionId instruction = 0;

  friend bool operator==(const MirInstructionKey &,
                         const MirInstructionKey &) = default;
};

struct MirAnalysisInvalidation {
  bool instructionFacts = false;
  bool valueUses = false;
  bool controlFlow = false;
  bool reachability = false;
  bool dominance = false;
  bool safetyChecks = false;
};

struct MirEditResult {
  bool changed = false;
  std::size_t appliedPatches = 0;
  bool valueUsesRebuilt = false;
  bool analysesInvalidated = false;
  MirAnalysisInvalidation invalidation;
  std::vector<std::string> invalidatedAnalyses;
  std::vector<MirTransformRecord> transformations;
  MirVerificationResult verification;

  [[nodiscard]] bool valid() const { return verification.valid(); }
};

// The controlled MIR editor exposes only edits with implemented transformation
// clients and independent coherence replay. It accumulates stable-identity
// claims against an immutable snapshot and commits them atomically after repair
// and verification. General insertion, arbitrary erasure/CFG editing, and
// mutable body access remain outside this interface.
class MirEditor final {
public:
  MirEditor(MirProgram &program, std::string pass)
      : program(program), pass(std::move(pass)) {}

  // Compatibility accessors delegate to core MIR navigation. New passes can
  // use enumerateMirBodyAddresses/findMirBody without constructing an editor.
  [[nodiscard]] std::vector<MirBodyAddress> bodies() const {
    return enumerateMirBodyAddresses(program);
  }
  [[nodiscard]] const MirBody *body(MirBodyAddress address) const {
    return findMirBody(program, address);
  }

  void queueLiteralReplacement(MirInstructionKey target,
                               MirOperation expectedOperation, Literal literal);

  // Queues the replacement of one exact compute instruction with its folded
  // literal; the fold's operation and value operands are retained as the
  // ComputeFold provenance the verifier replays.
  void queueComputeFoldReplacement(MirInstructionKey target,
                                   MirOperation expectedOperation,
                                   Literal literal);

  // Queues an SCCP-proven literal. Unlike a local compute fold, operands need
  // not be literal definitions in the same block; apply() reruns canonical
  // SCCP and requires exact evidence before mutating MIR.
  void queueSparseConstantReplacement(
      MirInstructionKey target, MirOperation expectedOperation, Literal literal,
      std::vector<MirBlockId> relatedBlocks,
      std::vector<MirInstructionId> relatedInstructions,
      std::vector<MirValueId> relatedValues);

  // Queues the rewrite of one Branch terminator whose condition value's
  // definition is a dominating literal bool into a Goto to the taken
  // target, retaining the condition as BranchFold provenance. Block
  // reachability recomputes atomically with the application.
  void queueBranchFold(MirBodyAddress body, MirBlockId block,
                       MirValueId expectedCondition, bool taken);

  // Queues one canonical scalar-to-SSA rewrite. The editor and coherence
  // verifier independently rerun the core eligibility/rewrite authority from
  // the pre-transform body; the pass-provided place ID is only a claim.
  void queueScalarPromotion(MirBodyAddress body, MirPlaceId place);

  // Queues canonical destructive cleanup. Both operations preserve stable MIR
  // identities through tombstones and are accepted only when the current
  // value-use/effect or reachability facts prove the removal harmless.
  void queueDeadInstructionRemoval(MirInstructionKey target);
  void queueUnreachableBlockRemoval(MirBodyAddress body, MirBlockId block);

  // Queues an exact local failure outcome for discharge. The supplied proof
  // is an untrusted claim: apply() reruns the canonical safety analysis before
  // attaching metadata to candidate MIR.
  void queueSafetyDischarge(MirInstructionKey target,
                            MirSafetyDischarge discharge);

  void queueExactReceiver(MirInstructionKey target) {
    exactReceivers.push_back(target);
  }

  [[nodiscard]] std::size_t pendingPatchCount() const { return patches.size(); }
  [[nodiscard]] std::size_t pendingBranchFoldCount() const {
    return branchFolds.size();
  }
  [[nodiscard]] std::size_t pendingScalarPromotionCount() const {
    return scalarPromotions.size();
  }
  [[nodiscard]] std::size_t pendingDeadInstructionCount() const {
    return deadInstructions.size();
  }
  [[nodiscard]] std::size_t pendingUnreachableBlockCount() const {
    return unreachableBlocks.size();
  }
  [[nodiscard]] std::size_t pendingSafetyDischargeCount() const {
    return safetyDischarges.size();
  }

  [[nodiscard]] MirEditResult apply();

  // Reuses the analysis manager's immutable, revisioned whole-program safety
  // snapshot. This entry point is reserved for optimizer passes already
  // deriving claims from that manager; apply() remains the standalone
  // canonical replay path.
  [[nodiscard]] MirEditResult apply(MirBodyAnalysisManager &analyses);

private:
  struct LiteralReplacement {
    MirInstructionKey target;
    MirOperation expectedOperation = MirOperation::None;
    Literal literal;
    bool computeFold = false;
    bool sparseConstant = false;
    std::vector<MirBlockId> relatedBlocks;
    std::vector<MirInstructionId> relatedInstructions;
    std::vector<MirValueId> relatedValues;
  };

  struct BranchFold {
    MirBodyAddress body;
    MirBlockId block = 0;
    MirValueId expectedCondition = 0;
    bool taken = false;
  };

  struct ScalarPromotion {
    MirBodyAddress body;
    MirPlaceId place = 0;
  };

  struct UnreachableBlock {
    MirBodyAddress body;
    MirBlockId block = 0;
  };

  struct SafetyDischarge {
    MirInstructionKey target;
    MirSafetyDischarge discharge;
  };

  [[nodiscard]] MirEditResult applyImpl(MirBodyAnalysisManager *analyses);

  MirProgram &program;
  std::string pass;
  std::vector<LiteralReplacement> patches;
  std::vector<BranchFold> branchFolds;
  std::vector<ScalarPromotion> scalarPromotions;
  std::vector<MirInstructionKey> deadInstructions;
  std::vector<UnreachableBlock> unreachableBlocks;
  std::vector<SafetyDischarge> safetyDischarges;
  std::vector<MirInstructionKey> exactReceivers;
};

} // namespace lang
