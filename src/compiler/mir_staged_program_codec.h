#pragma once

#include "gti/macro_inputs.h"
#include "gti/mir.h"
#include "verified_macro_unit.h"

#include "mir_body_verification_key.h"
#include "staged_effects.h"

namespace lang {
class SemanticVisitor;
}

namespace lang::mir_detail {
// A locator describes one macro specialization. Its evidence describes the
// resolution and inputs against which that specialization was prepared.
// Neither includes a request's traversal state or its invocation tokens.
struct ProducerKey {
  std::string identity;
  std::string dependencies;
  [[nodiscard]] explicit operator bool() const {
    return !identity.empty() && !dependencies.empty();
  }
};

struct ProducerFunction {
  FunctionId id = 0;
  std::string source;
  std::size_t offset = 0;
  std::string name;
  bool required = false;
  bool requiresCThreadRuntime = false;
  bool control = false;
};

struct ProducerConstructor {
  std::string source;
  std::size_t offset = 0;
};

// Slot order is the trusted SyntaxCategory order. A private class number
// is meaningful only inside this graph, never as a live class reference.
struct ProducerSyntax {
  ClassId id = 0;
  std::string source;
  std::size_t offset = 0;
  std::string name;
};

struct ProducerValidation {
  // The root and every definition consulted by the verifier are private
  // ordinals in the archive. Rebind uses that escape to this analysis only
  // after the definition-site evidence agrees.
  std::vector<ProducerSyntax> syntax;
  std::vector<ProducerFunction> functions;
  std::vector<ProducerConstructor> constructors;
  std::vector<MacroObservation> preparation;
  std::vector<MacroObservation> declarationsRead;
  // Diagnostic suppression only. A private symbol number from the prepared
  // graph must never be used to find a variable in the consuming build.
  std::vector<SourceSpan> declarations;
  // Greatest enclosing call depth and staging chain proven to fit.
  std::size_t depth = 0;
  std::size_t nesting = 0;
};

// A build can use the same authenticated body for many invocations. Keep
// the small set of observed files separate from the immutable payload, so
// recording a new read never means sealing the MIR a second time.
struct ProducerExecution {
  std::string caller;
  std::vector<MacroObservation> observations;
};

// An outline keeps all spelling and tokens outside the omitted ranges.
// These coordinates belong to the archived file, not the current build.
struct ProducerPositions {
  struct Interior {
    std::size_t begin = 0, end = 0;
    int lines = 0;
    bool operator==(const Interior &) const = default;
  };
  std::string path;
  std::vector<Interior> omitted;
  bool operator==(const ProducerPositions &) const = default;
};

// Only translate caller-facing coordinates. Verified MIR, receipts and
// the native image retain their original, private source domain.
class ProducerLocations {
public:
  // Without a destination this maps to the shared outline.
  bool bind(const ProducerPositions &from, const ProducerPositions *to);
  bool empty() const { return shifts.empty(); }
  bool move(std::string_view source, std::size_t &offset,
            int *line = nullptr) const;
  bool move(SourceSpan &) const;
  bool move(ProducerValidation &) const;
  bool move(Diagnostic &) const;

private:
  struct Shift {
    std::size_t begin, end, next;
    int lines;
  };
  std::string path;
  std::vector<Shift> shifts;
};

struct ProducerRecord {
  std::string dependencies;
  ProducerValidation evidence;
  ProducerPositions positions;
  std::vector<ProducerExecution> execution;
  std::string program;
};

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
  static std::string producerTarget(const TargetInfo &);
  static std::string
  producerIdentity(const SourceGraph &, const SemanticModel &,
                   const FunctionInfo &, const GenericSubstitution &,
                   const VerifiedMacroUnit::SyntaxTypes &,
                   std::string_view limits, RawPointerAuditMode rawAudit);
  static std::string producerInputs(const SourceGraph &, const SourceManager &,
                                    SourceUnitId definition,
                                    const FunctionDecl *macro,
                                    std::string_view profile,
                                    std::string_view packages,
                                    std::vector<MacroObservation> &prior,
                                    std::string *sourceEvidence = nullptr,
                                    std::string_view sourceProfile = {},
                                    ProducerPositions *positions = nullptr);
  static std::string encodeRecord(const ProducerKey &, const ProducerRecord &);
  static std::optional<ProducerRecord> decodeRecord(const ProducerKey &,
                                                    std::string_view);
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
  friend class lang::SemanticVisitor;
  // Only authenticated host records or the private editor table may enter.
  static std::optional<MacroProof> open(std::string_view bytes,
                                        const SemanticModel &, FunctionId,
                                        const VerifiedMacroUnit::SyntaxTypes &,
                                        const ProducerLocations * = nullptr);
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
