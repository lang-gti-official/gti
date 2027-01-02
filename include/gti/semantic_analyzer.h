#pragma once

#include "gti/compile_limits.h"
#include "gti/region_scheme.h"
#include "gti/semantic_model.h"

#include <atomic>
#include <functional>
#include <memory>
#include <span>

namespace lang {

class InstanceAnalysisCache;
class MirVerificationCache;
class VerifiedMacroUnit;
class SemanticPreamble;
class SourceManager;
class SemanticInstanceProvider;
class HirConstantInstances;
class HirProgram;

struct EditedFunctionBody {
  const Program &program;
  const SemanticModel &model;
  const SourceGraph &graph;
  const SourceManager &sources;
  const FunctionDecl &declaration;
  const BlockStmt &body;
  std::function<std::optional<std::vector<Diagnostic>>(
      const SemanticModel &, SemanticInstanceProvider &, FunctionId)>
      verify;
};

// Narrow mutable capability used only by HIR's concrete-instance discovery.
// Consumers receive the immutable base SemanticModel separately and cannot
// initiate a fresh program/expression analysis through this interface.
struct DeclaredLambda {
  const LambdaInfo *info = nullptr;
  std::vector<BindingInfo> parameters;
};

class SemanticInstanceProvider {
public:
  virtual ~SemanticInstanceProvider() = default;

  // HIR uses the request's budget even for staged and edited-body providers.
  [[nodiscard]] virtual std::size_t genericInstanceLimit() const {
    return CompileLimits{}.genericInstances;
  }

  [[nodiscard]] virtual SemanticTypeTraits
  traitsFor(const SemanticType &type) const = 0;
  [[nodiscard]] virtual bool
  requiresActiveCleanupFor(const SemanticType &type) const = 0;
  // Concrete enum descriptions are produced by semantic generic substitution;
  // HIR must not reinterpret the declaration's dependent payload syntax.
  [[nodiscard]] virtual std::optional<EnumTypeInfo>
  enumTypeFor(const SemanticType &) const {
    return std::nullopt;
  }

  // A type with known arguments can name one that only the declarations of a
  // program decide, such as that of a reflected field. This is that type.
  [[nodiscard]] virtual SemanticType computedType(SemanticType type) const {
    return type;
  }

  // Cleanup which can use/release checked dependencies retains them through
  // destruction. Implementations refine this conservative fallback using
  // source destructors and recursively borrowed fields/bases; unrelated owned
  // fields alone do not turn a view into a resource guard.
  [[nodiscard]] virtual bool
  lifecycleBoundBorrowCarrierFor(const SemanticType &type) const {
    return type.kind == SemanticType::Class &&
           traitsFor(type).containsBorrowedState &&
           requiresActiveCleanupFor(type);
  }

  [[nodiscard]] virtual SemanticInstanceAnalysis analyzeFunctionInstance(
      FunctionId functionId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &functionTypeArguments,
      const std::vector<CompileTimeValue> &functionValueArguments) = 0;
  // What the signature of an instance states with its types in place, for a
  // caller that does not need its body.
  [[nodiscard]] virtual std::optional<FunctionInfo>
  functionInstanceSignature(FunctionId, const std::vector<SemanticType> &,
                            const std::vector<CompileTimeValue> &,
                            const std::vector<SemanticType> &,
                            const std::vector<CompileTimeValue> &) {
    return std::nullopt;
  }
  [[nodiscard]] virtual SemanticInstanceAnalysis analyzeConstructorInstance(
      ConstructorId constructorId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &constructorTypeArguments,
      const std::vector<CompileTimeValue> &constructorValueArguments) = 0;
  // An instance's default arguments alone, for a caller that leaves some of
  // them to it. None if the provider can only check the whole instance.
  [[nodiscard]] virtual std::optional<SemanticInstanceAnalysis>
  analyzeFunctionDefaults(FunctionId, const std::vector<SemanticType> &,
                          const std::vector<CompileTimeValue> &,
                          const std::vector<SemanticType> &,
                          const std::vector<CompileTimeValue> &) {
    return std::nullopt;
  }
  [[nodiscard]] virtual std::optional<SemanticInstanceAnalysis>
  analyzeConstructorDefaults(ConstructorId, const std::vector<SemanticType> &,
                             const std::vector<CompileTimeValue> &,
                             const std::vector<SemanticType> &,
                             const std::vector<CompileTimeValue> &) {
    return std::nullopt;
  }
  [[nodiscard]] virtual SemanticInstanceAnalysis analyzeDestructorInstance(
      ClassId classId, const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) = 0;
  [[nodiscard]] virtual SemanticInstanceAnalysis analyzeClassFieldInitializers(
      ClassId classId, const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) = 0;

  // Concrete discovery selected a primary body that bounded (Reachable)
  // analysis deferred. A provider that can complete that body's primary
  // analysis in the base model now (late demand) does so and returns true;
  // otherwise the caller reports the body as a semantic request so a fresh
  // analysis includes it.
  [[nodiscard]] virtual bool analyzeDemandedPrimaryBody(const FunctionDecl &) {
    return false;
  }

  // Give a lambda whose function this build does not check a type in the base
  // model. The caller supplies all that its record says; its identifiers and
  // what follows from its types are filled in. Without `info` if the provider
  // cannot.
  [[nodiscard]] virtual DeclaredLambda declareLambda(LambdaInfo) { return {}; }

  // What the analysis has evaluated constants from so far, if it keeps that.
  [[nodiscard]] virtual const HirConstantInstances *constantInstances() const {
    return nullptr;
  }
};

class SemanticVisitor final : public SemanticInstanceProvider,
                              public RegionSchemeProvider {
public:
  explicit SemanticVisitor(
      TargetInfo target = TargetInfo::host(),
      const SourceGraph *sourceGraph = nullptr, bool toolingOccurrences = true,
      FrontendWorkMetrics *workMetrics = nullptr,
      const SourceManager *sources = nullptr,
      RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off,
      bool requireFunctionDefinitions = false,
      TrustedBodyAnalysis trustedBodies = TrustedBodyAnalysis::Complete,
      SourceDebugProfile sourceDebugProfile = SourceDebugProfile::None,
      CompileLimits compileLimits = {});
  ~SemanticVisitor();

  SemanticVisitor(const SemanticVisitor &) = delete;
  SemanticVisitor &operator=(const SemanticVisitor &) = delete;
  SemanticVisitor(SemanticVisitor &&) noexcept;
  SemanticVisitor &operator=(SemanticVisitor &&) noexcept;

  // A subsequent check invalidates references borrowed from model() or
  // errors(), including when a rejected preamble adoption restarts the request.
  bool check(const Program &program);
  // A captured member list needs only the declaration and body facts that
  // produced it. The resulting partial model cannot be lowered.
  void setMemberCompletionQuery(bool enabled);
  using EntryDiagnosticObserver =
      std::function<void(std::span<const Diagnostic>)>;
  bool check(const Program &program, const EntryDiagnosticObserver &observer,
             const std::function<void()> &onRegistered = {});
  // Stops check(program) at its next safe point once `cancellation` is set;
  // check then returns false and cancelled() reports why.
  void setCancellation(const std::atomic<bool> *cancellation);
  // Offer review-only scaffolds for ordinary enums in the edited source.
  void setEnumSwitchCaseSuggestions(bool enabled);
  // Keep what lambdaScheme needs from checked generic lambdas. Set before
  // check(); without it those schemes are incomplete.
  void setLambdaSchemeRecording(bool record);
  // Comparison-only, nonpersistent projected-store observations. Resets any
  // prior observations; set before check(). No acceptance consumer exists.
  void setProjectedStoreRecording(bool record);
  // FrontendOptions::reuseConstantEvaluations. Set before check().
  void setConstantEvaluationReuse(bool reuse);
  // Keep what constants are evaluated from, for an inspection. No result that
  // an earlier build saved is then used in place of an evaluation. Set before
  // check().
  void setConstantInstanceRecording(bool record);
  // BorrowCheckOptions::enforce: the lifetime check judges what a
  // constant or a macro runs, before it runs. Set before check() and before a
  // preamble is built or adopted.
  void setNativeBorrowCheck(bool native);
  [[nodiscard]] bool nativeBorrowCheck() const;
  [[nodiscard]] const HirConstantInstances *constantInstances() const override;
  // Keep which of the application's functions each constant runs. A result that
  // an earlier build saved is then used only if it can have run none of them.
  // Set before check().
  void recordConstantUses(std::shared_ptr<ConstantUses> uses);
  [[nodiscard]] DeclaredLambda declareLambda(LambdaInfo info) override;
  [[nodiscard]] std::vector<GenericBody> genericBodies() const override;
  using MacroUnitObserver =
      std::function<void(std::shared_ptr<const VerifiedMacroUnit>)>;
  void setMacroUnitObserver(MacroUnitObserver observer);
  void
  setProceduralVerificationCache(std::shared_ptr<MirVerificationCache> cache,
                                 unsigned bodyJobs = 1);
  // FrontendOptions::deferConstexprBodies (test-only). Set before check() or
  // buildPreamble().
  void setConstexprBodyDeferral(bool defer);
  void setDeclarationsOnly(bool enabled);
  [[nodiscard]] bool cancelled() const;
  // Trusted prefix preamble (see SemanticPreambleCache). buildPreamble
  // analyses `prefix`, a program made of a larger program's leading
  // compiler-trusted units, completely and freezes this analyzer's state
  // into the returned preamble; this analyzer is spent afterwards.
  // Invalid or cancelled prefixes return null; cancellation is caught at the
  // same boundary as check(program) and reported by cancelled().
  // adoptPreamble makes the next check(program) start from a copy of that
  // state and analyse only the declarations after the first
  // `prefixDeclarationCount`, which must be exactly the preamble's.
  [[nodiscard]] std::shared_ptr<const SemanticPreamble>
  buildPreamble(Program prefix);
  void adoptPreamble(std::shared_ptr<const SemanticPreamble> preamble,
                     std::size_t prefixDeclarationCount);
  // Lets bounded (Reachable) analysis reuse concrete instance analyses of
  // compiler-trusted declarations from earlier snapshots that shared `cache`
  // (see InstanceAnalysisCache). `context` identifies the frontend
  // configuration the caller analyses under. Set before check().
  // With `withLocal`, an independent editor sweep cache can serve application
  // instances without publishing them to the supplied cache.
  // With `buildLocal`, the cache belongs to this one analysis: every
  // declaration and type is fixed for its lifetime, so instances of any
  // declaration qualify, and the program-effect sweep's analyses are offered
  // to the HIR requests that follow it.
  void useInstanceAnalysisCache(std::shared_ptr<InstanceAnalysisCache> cache,
                                std::string context, bool buildLocal = false,
                                bool withLocal = false);
  // Offers this analysis's reusable instance analyses to the cache. Call
  // once HIR is final, never for an analysis that will be repeated.
  void publishInstanceAnalyses();
  // Select additional primary bodies for the next check, after HIR discovery.
  // AST identities must belong to that same parsed program.
  void
  requireFunctionBodies(const std::unordered_set<const FunctionDecl *> &bodies);
  void requireConstructorBodies(
      const std::unordered_set<const ConstructorDecl *> &bodies);
  bool check(const Expr &expr);
  // Applies artifact-level entry/export policy after ordinary language
  // semantics have resolved every declaration.
  bool applyProgramRequest(const Program &program,
                           const ProgramRequest &request);

  [[nodiscard]] bool hadError() const;
  [[nodiscard]] const std::vector<SemanticDiagnostic> &errors() const;
  // The constants that the lifetime check refused and `reported` does not
  // mention. An analysis that ends reports its own; others can follow while
  // concrete instances are made.
  [[nodiscard]] std::vector<Diagnostic>
  constantRefusals(std::span<const Diagnostic> reported) const;
  [[nodiscard]] SemanticType expressionType() const;
  [[nodiscard]] const SemanticModel &model() const;
  [[nodiscard]] SemanticModel takeModel();
  [[nodiscard]] std::size_t genericInstanceLimit() const override;
  [[nodiscard]] SemanticTypeTraits
  traitsFor(const SemanticType &type) const override;
  [[nodiscard]] bool
  requiresActiveCleanupFor(const SemanticType &type) const override;
  [[nodiscard]] bool
  lifecycleBoundBorrowCarrierFor(const SemanticType &type) const override;
  [[nodiscard]] std::optional<EnumTypeInfo>
  enumTypeFor(const SemanticType &type) const override;
  [[nodiscard]] SemanticType computedType(SemanticType type) const override;

  // Semantic type/entry selection only; callers still need a represented
  // invocation loan and join-all lifetime proof before executable admission.
  [[nodiscard]] std::optional<ScopedThreadTaskShape>
  scopedThreadTaskShapeFor(const SemanticType &type);

  [[nodiscard]] SemanticInstanceAnalysis analyzeFunctionInstance(
      FunctionId functionId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &functionTypeArguments,
      const std::vector<CompileTimeValue> &functionValueArguments) override;
  [[nodiscard]] std::optional<FunctionInfo> functionInstanceSignature(
      FunctionId functionId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &functionTypeArguments,
      const std::vector<CompileTimeValue> &functionValueArguments) override;
  [[nodiscard]] SemanticInstanceAnalysis analyzeConstructorInstance(
      ConstructorId constructorId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &constructorTypeArguments,
      const std::vector<CompileTimeValue> &constructorValueArguments) override;
  [[nodiscard]] std::optional<SemanticInstanceAnalysis> analyzeFunctionDefaults(
      FunctionId functionId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &functionTypeArguments,
      const std::vector<CompileTimeValue> &functionValueArguments) override;
  [[nodiscard]] std::optional<SemanticInstanceAnalysis>
  analyzeConstructorDefaults(
      ConstructorId constructorId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &constructorTypeArguments,
      const std::vector<CompileTimeValue> &constructorValueArguments) override;
  [[nodiscard]] SemanticInstanceAnalysis analyzeDestructorInstance(
      ClassId classId, const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) override;
  [[nodiscard]] SemanticInstanceAnalysis analyzeClassFieldInitializers(
      ClassId classId, const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) override;
  [[nodiscard]] bool
  analyzeDemandedPrimaryBody(const FunctionDecl &body) override;

  // Late demand (see analyzeDemandedPrimaryBody) that could not keep the
  // analysis equivalent to analysing these bodies in the pass. The caller
  // must discard this analysis and require the returned bodies instead.
  [[nodiscard]] bool lateDemandFailed() const;
  [[nodiscard]] std::vector<const FunctionDecl *> lateDemandedBodies() const;
  // Deferred bodies a compile-time path needed where they could not be made
  // available; a Reachable request repeats with them required (#398).
  [[nodiscard]] std::vector<const FunctionDecl *> unmetBodyDemands() const;
  // The same, of constructors that an earlier build checked.
  [[nodiscard]] std::unordered_set<const ConstructorDecl *>
  unmetConstructorDemands() const;

  // The bodies that a constant lacked when the lifetime check refused it. The
  // refusal is an error only if the request can't be repeated with new ones.
  [[nodiscard]] std::vector<const FunctionDecl *>
  bodiesMissingInConstants() const;

  [[nodiscard]] std::optional<RegionStorageDeclaration>
  storageDeclaration(SymbolId symbol) const override;
  [[nodiscard]] std::optional<std::string>
  storageMemberIdentity(SymbolId symbol) const override;

  // RFC 0021 lifetime schemes, built when asked for. Valid after check()
  // succeeded and until takeModel().
  [[nodiscard]] const RegionScheme &
  regionScheme(const SchemeOwner &owner) override;
  [[nodiscard]] PersistentInstanceIdentities
  instanceIdentities(const HirProgram &program) const override;
  [[nodiscard]] RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh) override;
  [[nodiscard]] RegionTypes freshRegionType(const SemanticType &type,
                                            const RegionSource &fresh) override;
  [[nodiscard]] RegionTypes
  instanceRegionType(const SemanticType &type,
                     const RegionSource &fresh) override;
  [[nodiscard]] const RegionScheme &
  lambdaScheme(const SemanticType &type) override;
  [[nodiscard]] WrittenLocal
  writtenLocalType(const SchemeOwner &body, const VariableDecl &local,
                   const RegionSource &fresh) override;
  [[nodiscard]] WrittenRegions
  writtenRegions(const SchemeOwner &body, const Expr &expression,
                 const RegionSource &fresh) override;
  [[nodiscard]] std::optional<std::vector<std::optional<WrittenLocal>>>
  typeDefaults(const SchemeOwner &function, const RegionSource &fresh) override;
  [[nodiscard]] std::vector<SchemeOwner>
  intrinsicDeclarations(IntrinsicKind kind) override;
  [[nodiscard]] std::vector<const Stmt *> declarations() override;
  // Every declaration that has a scheme, in declaration order, or those of
  // one source unit.
  [[nodiscard]] std::vector<SchemeOwner>
  regionSchemeOwners(SourceUnitId unit = 0);

private:
  friend class Frontend;
  void setApplicationBodies(class ApplicationBodyRequest *request);
  friend class EditorBodyDiagnostics;
  void detachBodyQueryContext();
  // A foreground semantic query for an edit confined to a single body.
  // nullopt delegates to the full frontend. This result is never an MIR proof.
  [[nodiscard]] std::optional<std::vector<Diagnostic>>
  diagnoseEditedBody(const EditedFunctionBody &input,
                     const std::atomic<bool> *cancellation) const;
  // The limits this analysis ran with, which also bounded source loading.
  [[nodiscard]] const CompileLimits &compileLimits() const;

  // A scoped lookup yields one missing name or an observed binding (empty).
  // Missing evidence returns nullopt. Neither result certifies a body.
  std::optional<std::vector<Diagnostic>>
  diagnoseRegisteredLookup(const Program &, const SourceManager &,
                           const Token &, const FunctionDecl *,
                           const std::atomic<bool> *cancellation,
                           const SourceSpan *requiredLocal) const;

  class Impl;
  friend class SemanticPreamble;
  std::unique_ptr<Impl> impl;
};

} // namespace lang
