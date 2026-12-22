#pragma once

#include "gti/mir.h"
#include "verified_macro_unit.h"

#include "mir_body_verification_key.h"
#include "staged_effects.h"

namespace lang::mir_detail {
struct MacroProof {
  std::shared_ptr<const VerifiedMacroUnit> unit;
  std::size_t steps = 0;
  bool native = false;
  std::vector<Diagnostic> warnings;
  // Callees the program holds only as declarations (see the staged closure's
  // pendingCallees). The proof is stale once one of them is complete.
  std::vector<FunctionId> pendingCallees;
  // What staging the producer left behind for the rest of the build, which a
  // restored proof must leave too.
  StagedEffects effects;
  // The functions staging looked up in the caller's model, sorted. Bounded
  // analysis completes the library bodies among them.
  std::vector<FunctionId> consulted;
};
struct MacroInvocation {
  std::string key;
  HirFunctionInstanceId root = 0;
};
// A cache artifact for the staged MIR interpreter. The driver authenticates
// the bytes. Only a verified staging request may publish or accept them.
// The current HIR supplies the target and failure metadata; sealed intrinsic
// contracts are reissued by the current semantic model.
struct StagedProgramCodec {
  static std::string producerInputs(const SourceGraph &, const SourceManager &,
                                    const TargetInfo &, const SyntaxCapture *,
                                    SourceUnitId,
                                    const VerifiedMacroUnit::SyntaxTypes &,
                                    std::vector<FunctionId> pending,
                                    size_t depth,
                                    const Program *program = nullptr);
  static std::string seal(const MacroProof &);
  static std::optional<MacroProof> load(std::string_view key,
                                        std::string_view instance,
                                        const SemanticModel &, FunctionId,
                                        const VerifiedMacroUnit::SyntaxTypes &);
  static std::string reference(MacroInvocation &);
  static std::optional<MacroInvocation> invocation(std::string_view);
  static std::string encode(const MirProgram &program,
                            const SemanticModel &model,
                            const StagedLocals &locals);
  static std::optional<MirProgram> decode(std::string_view bytes,
                                          const HirProgram &hir,
                                          const FailureMetadata &metadata,
                                          const SemanticModel &model,
                                          const StagedLocals &locals);

private:
  // Decode must bind current failure metadata before this may escape.
  static std::optional<MirProgram>
  restore(std::string_view, const SemanticModel &, const StagedLocals &,
          std::uint64_t placeSnapshot, std::size_t *decodedBytes = nullptr);
  template <class Unit, class Proof, class A>
  static void producer(Unit &, Proof &, A &);
  template <class Program, class Archive>
  static void contents(Program &program, Archive &archive);
};
} // namespace lang::mir_detail
