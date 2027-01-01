#pragma once

#include "gti/mir_procedural.h"

#include <memory>
#include <set>
#include <tuple>

namespace lang {
struct StagedMirInput;

// Compiler-private, pre-optimization input. Only the staging verifier can
// provide the owning proof consumed by extract. No AST, semantic queries,
// arena, expansion, per-call budget or mutable staging cache survives here.
class VerifiedMacroUnit final {
public:
  using SyntaxTypes = decltype(MirProceduralRequest::types);
  // One source origin per producer value. HIR value numbers are unique
  // within this lowering. Instructions and unwind frames name those values.
  struct Origin {
    HirValueId value;
    Token token;
  };
  // A statement's located values, per body (statement numbers are local
  // to their HIR body): a terminator stop names its statement as the
  // source-HIR path does.
  struct StatementOrigin {
    MirBodyKind kind;
    std::size_t owner;
    HirStatementId statement;
    HirValueId condition = 0, value = 0;
    auto operator<=>(const StatementOrigin &other) const {
      return std::tie(kind, owner, statement) <=>
             std::tie(other.kind, other.owner, other.statement);
    }
    bool operator==(const StatementOrigin &other) const {
      return (*this <=> other) == 0;
    }
  };
  struct Layout {
    SemanticType type;
    std::optional<ObjectLayout> object;
    bool native = false;
  };
  // IDs resolve references inside this MIR only. Paths and package provenance
  // are the portable observations used by the producer digest.
  struct Dependency {
    SourceUnitId id;
    std::string path;
    std::optional<std::string> package;
    std::optional<std::string> relativePath;
    bool compilerTrusted;
    std::vector<std::string> imports;
  };
  enum class Restriction {
    UnavailableFunction,
    UnavailableConstructor,
    UnavailableDestructor,
    IndirectCall,
    UnavailableLayout,
    UnsupportedIntrinsic,
    RuntimeOperation
  };

  using QueryLayout = std::function<Layout(const SemanticType &)>;
  [[nodiscard]] static std::unique_ptr<const VerifiedMacroUnit>
  extract(const StagedMirInput &, HirFunctionInstanceId, const SyntaxTypes &,
          const QueryLayout &, std::string &programReference, bool &restored);

  void trace(bool fromProof = false) const;
  [[nodiscard]] const MirProgram &program() const { return mir; }
  [[nodiscard]] HirFunctionInstanceId entry() const { return root; }
  [[nodiscard]] SyntaxCategory grammar() const { return input; }
  [[nodiscard]] const SyntaxTypes &syntaxTypes() const { return types; }
  [[nodiscard]] const auto &objectLayouts() const { return layouts; }
  [[nodiscard]] const auto &intrinsics() const { return services; }
  [[nodiscard]] const auto &nativeRestrictions() const { return restrictions; }
  [[nodiscard]] const auto &producerIdentity() const { return identity; }
  // A detached native plan still uses this private graph's concrete IDs.
  // Only interchangeable graphs can share the plan. This value never
  // selects a producer proof or a native library.
  [[nodiscard]] const auto &planIdentity() const { return planBinding; }
  [[nodiscard]] const auto &dependencies() const { return sources; }
  [[nodiscard]] const TargetInfo &hostTarget() const { return host; }
  [[nodiscard]] const Token *location(MirBodyAddress, MirBlockId,
                                      MirInstructionId) const;
  [[nodiscard]] std::string_view functionName(HirFunctionInstanceId) const;
  [[nodiscard]] std::size_t retainedBytes() const;
  [[nodiscard]] MirConstantEvaluation
      evaluateHelper(HirFunctionInstanceId, std::span<const ConstantValue>,
                     MirConstantLimits = {}) const;
  [[nodiscard]] MirProceduralEvaluation
  evaluate(MirProceduralRequest &invocation, std::size_t steps,
           std::size_t callDepth, bool &nativeLayout) const;
  static constexpr std::string_view profile = "gti-procedural-mir-v1";
  VerifiedMacroUnit(const VerifiedMacroUnit &) = delete;
  VerifiedMacroUnit &operator=(const VerifiedMacroUnit &) = delete;

private:
  friend struct mir_detail::StagedProgramIdentity;
  friend struct mir_detail::StagedProgramCodec;
  void sealIdentity(const HirProgram &, const SourceGraph &,
                    const SemanticModel &);
  explicit VerifiedMacroUnit(MirProgram &&program, HirFunctionInstanceId entry,
                             const SyntaxTypes &syntax)
      : mir(std::move(program)), root(entry), types(syntax) {}
  MirProgram mir;
  HirFunctionInstanceId root;
  SyntaxTypes types;
  SyntaxCategory input = SyntaxCategory::Tokens;
  TargetInfo host = TargetInfo::host();
  std::vector<Layout> layouts;
  std::vector<Origin> origins;
  std::vector<StatementOrigin> statements;
  std::vector<std::string> names;
  std::set<IntrinsicKind> services;
  std::set<Restriction> restrictions;
  std::string identity;
  std::vector<Dependency> sources;
  std::string planBinding;
};
// A host can install a forced executor once at startup, before starting
// analysis threads. The driver owns process management. The frontend owns
// verification, cancellation and caller publication.
// The final argument is null when replay is disabled. Otherwise the host
// sets it only after committing a validated replay.
using ProceduralExecutor = MirProceduralEvaluation (*)(
    std::shared_ptr<const VerifiedMacroUnit>, MirProceduralRequest &, size_t,
    size_t, std::uint64_t, bool *replayed);
// Installed by the native driver. Only this host can authenticate a record.
// The codec never accepts producer proofs from the project MIR cache.
struct MacroProofAccess {
  // Who may read a proof prepared now: every build if no record of an earlier
  // build can have decided it, otherwise later builds with the same records.
  enum class Reach { None, Project, Shared };
  bool (*enabled)();
  // Authentication identifies a candidate. The compiler validates it against
  // current dependencies. A project keeps one proof per instance.
  std::string (*read)(std::string_view key, std::string_view instance);
  void (*write)(std::string_view key, std::string_view instance,
                std::string_view proof, Reach);
  Reach (*saves)();
  // A shared proof can be authentic yet out of date. A host with separate
  // stores lets the compiler try the project's proof independently, subject
  // to exactly the same authority checks as read().
  std::string (*readFrom)(std::string_view key, std::string_view instance,
                          Reach) = nullptr;
};
const MacroProofAccess *macroProofAccess();
void installProceduralExecutor(ProceduralExecutor,
                               const MacroProofAccess * = nullptr);
ProceduralExecutor proceduralExecutor();
// The engine that runs procedural macros in this process, as traces and every
// identity of a saved result name it: "aot" or "interpreter".
const char *proceduralEngine();
} // namespace lang
