#pragma once

#include "gti/diagnostic.h"
#include "gti/mir.h"
#include "gti/mir_effects.h"
#include "gti/mir_verifier.h"

namespace lang {
namespace mir_detail {
struct LoweringInputs;
class NativeBorrowVerification;
} // namespace mir_detail

// Transient construction diagnostics, not part of serialized executable MIR.
struct MirLoweringError {
  MirBodyAddress body;
  MirBlockId block = 0;
  MirInstructionId instruction = 0;
  std::optional<SourceSpan> source;
  std::string message;
  // Set when the verifier rejected the source program's borrows rather than
  // finding an internal inconsistency.
  MirBorrowRejection borrow;
  // Conflict explanation: where the overlapping loan was created and the
  // first later use that keeps it live past the rejected access.
  std::optional<SourceSpan> loanOrigin;
  std::optional<SourceSpan> laterUse;
  // The path from the rejected access to `laterUse` crosses a loop back edge.
  bool laterIteration = false;
  // Conflict: the live loan protects a resource until its carrier's cleanup.
  bool lifecycleBound = false;
  // Conflict: the rejected write is the end-of-life drop of a temporary that
  // the live loan borrows.
  bool temporaryDestroyed = false;
  // Source spelling for a concrete whole binding borrowed by the rejected
  // loan. Empty for projections and unnamed/indirect storage.
  std::string borrowedBindingName;
};

struct MirLoweringResult {
  MirProgram program;
  std::vector<MirLoweringError> errors;
  // User-facing borrow and lifetime rejections from the MIR borrow checker,
  // the single authority for body-local borrow validity. Unlike `errors`,
  // these are source diagnostics of a well-formed program, not ICEs.
  std::vector<Diagnostic> diagnostics;

  [[nodiscard]] bool valid() const { return program.valid(); }
};

// Counters for shared normal-exit cleanup, thread-local like the switches:
// bodies in which an exit joined another exit's cleanup, and how often the
// body or program fallback lowered again with each exit destroying its own
// owners. Recursive groups count each lowering attempt.
struct MirCleanupSharingStatistics {
  std::size_t exitSharingBodies = 0;
  std::size_t exitSharingBodyFallbacks = 0;
  std::size_t exitSharingProgramFallbacks = 0;
  // The body and verification error of the latest body fallback.
  std::string lastExitSharingBodyFallback;
};

class MirLowerer {
public:
  MirLowerer() = default;
  explicit MirLowerer(mir_detail::VerificationSession *verification)
      : verification(verification) {}
  [[nodiscard]] MirLoweringResult
  lower(const HirProgram &source, const FailureMetadata &failureMetadata) const;

  // Check a short-lived program without retaining a whole-program proof copy.
  [[nodiscard]] MirLoweringResult
  lowerForDiagnostics(const HirProgram &source,
                      const FailureMetadata &failureMetadata) const;

  // Function and lambda bodies share identical normal-exit cleanup suffixes
  // unless this is cleared, which lowers every exit's own cleanup chain. The
  // setting is thread-local; tests and measurements use it to compare both
  // forms of one program.
  static void setShareExitCleanup(bool enabled);
  [[nodiscard]] static bool shareExitCleanup();
  [[nodiscard]] static const MirCleanupSharingStatistics &
  cleanupSharingStatistics();
  static void resetCleanupSharingStatistics();

private:
  friend class Frontend;
  friend struct MirNativeVerificationTestAccess;
  friend class StagedMirProgram;
  // The frontend supplies the root prefix captured during this same HIR
  // lowering, and the complete, successfully checked application MIR.
  [[nodiscard]] std::optional<MirProgram>
  takeReachablePrefix(MirProgram &&program, const HirProgram &reachable,
                      const FailureMetadata &metadata) const;

  const mir_detail::NativeBorrowVerification *nativeVerification = nullptr;
  mir_detail::VerificationSession *verification = nullptr;
  unsigned functionJobs = 1;
  // Fill MirBody::scopeEnds.
  bool recordScopeEnds = false;
  // Only `StagedMirProgram` sets this.
  bool stages = false;
  std::size_t *peakFunctionWorkers = nullptr;
  // Function and lambda bodies share identical failure-cleanup suffixes
  // unless this is cleared, which lowers one cleanup chain per failure edge.
  static thread_local bool shareFailureCleanup_;
  static thread_local bool shareExitCleanup_;
  static thread_local MirCleanupSharingStatistics cleanupSharingStatistics_;

  enum class ProofRetention { Remember, Discard };
  [[nodiscard]] MirLoweringResult lower(const HirProgram &source,
                                        const FailureMetadata &failureMetadata,
                                        ProofRetention retention) const;

  [[nodiscard]] MirLoweringResult
  lowerVerified(const HirProgram &source,
                const FailureMetadata &failureMetadata,
                ProofRetention retention) const;

  [[nodiscard]] MirLoweringResult
  lowerProgram(const HirProgram &source,
               const FailureMetadata &failureMetadata) const;

  [[nodiscard]] MirBody lowerBody(
      mir_detail::LoweringInputs *inputs, const HirProgram &program,
      const FailureMetadata &failureMetadata, const HirBody &body,
      MirBodyKind kind, SemanticType returnType,
      const std::vector<HirValueId> &prologueValues,
      const MirDefinedFailureEffects &definedFailureEffects,
      const MirProgram *retainingProgram, MirCarrierAnalysis *retainingAnalysis,
      bool &valid, std::vector<MirLoweringError> &errors, std::size_t owner,
      bool implicitZeroReturn = false,
      const std::vector<HirConstructorInitializer> *initializers = nullptr,
      const HirFunctionInstance *function = nullptr,
      const HirConstructorInstance *constructor = nullptr,
      const HirLambda *lambda = nullptr,
      const HirProgramInitializationPlan *programInitialization = nullptr,
      MirProgramInitializationPlan *loweredProgramInitialization = nullptr,
      bool compilerTrusted = false,
      const MirClassInstance *constructorOwner = nullptr,
      const HirDestructorInstance *destructor = nullptr) const;

  [[nodiscard]] static bool
  lowerHostedStartup(const HirProgram &source,
                     const FailureMetadata &failureMetadata,
                     MirProgram &program);
};

} // namespace lang
