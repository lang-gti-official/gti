#include "gti/mir_procedural.h"
#pragma once

#include "gti/semantic_analyzer.h"

#include "application_body_cache.h"
#include "diagnostic_registry.h"
#include "gti/application_functions.h"
#include "gti/ast_clone.h"
#include "gti/compiled_scalar_signature.h"
#include "gti/failure_metadata.h"
#include "gti/frontend_work.h"
#include "gti/generic_instantiation_limits.h"
#include "gti/instance_analysis_cache.h"
#include "gti/instance_identities.h"
#include "gti/instance_requests.h"
#include "gti/lowered_program.h"
#include "gti/object_layout.h"
#include "gti/standard_library.h"
#include "gti/support.h"
#include "gti/test_case.h"
#include "gti/work_census.h"
#include "semantic_body_context.h"
#include "semantic_declaration_index.h"
#include "semantic_diagnostics.h"
#include "semantic_overload_set.h"
#include "semantic_reflection_traits.h"
#include "semantic_spelling.h"
#include "source_text.h"
#include "staged_closure_journal.h"
#include "staged_effects.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <tuple>
#include <unordered_set>

namespace lang {
class DeclarationNames;

// Diagnostic text spelling lives in its own translation unit
// (semantic_spelling.cpp); the analyzer consumes it unqualified.
using semantic_spelling::callableSpelling;
using semantic_spelling::classKindSpelling;
using semantic_spelling::pathSpelling;
using semantic_spelling::qualifiedName;
using semantic_spelling::typeRefSpelling;

enum class BindingDependencyKind {
  Reference,
  StoredValue,
};

// What one binding retains: the place it borrows or the owner its stored
// references designate, with the access and field paths the semantic
// borrow-origin rules select by. A summary is an immutable value: the
// binding that formed it holds it, a binding copied or moved from that one
// holds the same value, and a dependency reborrowed through it keeps it as its
// parent. Nothing compares summaries by address, no later phase can name one,
// and MIR derives every loan without them.
struct BindingDependency {
  // The binding whose initialization or entry formed this summary.
  SymbolId binding = 0;
  // The body that formed it (LoanFlowState::body).
  std::size_t body = 0;
  BindingDependencyKind kind = BindingDependencyKind::Reference;
  const Expr *origin = nullptr;
  SymbolId owner = 0;
  bool receiverOrigin = false;
  // The dependency reborrowed to form this one.
  BindingDependencyRef parent;
  // A reference to a borrowed-state carrier protects the carrier's physical
  // storage separately from the external owners the carrier's own StoredValue
  // dependency retains. Unlike parent, this edge neither denotes containment
  // nor suspends the dependency's access permission.
  BindingDependencyRef storedDependency;
  bool entry = false;
  // Receiver-only abstract entry dependencies have no source binding; this
  // keeps them in their declaring body.
  const Stmt *entryDeclaration = nullptr;
  SemanticLoanPlace place;
  AccessMode access = AccessMode::ReadOnly;
  bool protectsStorage = false;
  // A lifecycle-bound owner dependency lasts until its one carrier is
  // destroyed: the carrier's destructor performs the operation that releases
  // the protected resource.
  bool lifecycleBound = false;
  // For a StoredValue parameter dependency, this exact nominal field path
  // ends at the reference designating its external referent.
  std::vector<SymbolId> designatedFields;
  // The primary dependency has the same typed alternative qualification as
  // additionalDependencies. An empty list denotes an unconditional path.
  std::vector<BorrowDependencyCondition> conditions;
  std::vector<SemanticLoanDependency> additionalDependencies;
  std::optional<SemanticReferenceSelection> referenceSelection;
};

[[nodiscard]] bool sameBindingDependency(const BindingDependency &left,
                                         const BindingDependency &right);

// A fresh name for one analyzed body's dependency summaries.
[[nodiscard]] inline std::size_t nextLoanFlowBody() {
  static std::atomic<std::size_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

// Reads a model for a staged constant instead of copying it: while open, no
// lookup records a demand in the model, and `lent` is the synthesised
// function its readers see. Only a model whose reads nothing else observes
// qualifies (SemanticModel::onlyDemandObservesReads). A null model makes the
// scope inert.
class StagedModelReading {
public:
  StagedModelReading(const SemanticModel *model,
                     const SemanticModel::LentFunction *lent)
      : model(model), lent(lent) {
    if (model == nullptr)
      return;
    assert(model->onlyDemandObservesReads());
    sink = model->setFunctionDemandSink(nullptr);
    previous = model->lendFunction(lent);
  }
  ~StagedModelReading() {
    if (model != nullptr)
      restore();
  }
  StagedModelReading(const StagedModelReading &) = delete;
  StagedModelReading &operator=(const StagedModelReading &) = delete;

  // A query the enclosing analyzer answers for itself while the scope is
  // open: it reads the model exactly as it does outside the scope.
  class Suspended {
  public:
    explicit Suspended(const StagedModelReading *reading)
        : reading(reading && reading->model ? reading : nullptr) {
      if (this->reading != nullptr)
        this->reading->restore();
    }
    ~Suspended() {
      if (reading == nullptr)
        return;
      reading->model->setFunctionDemandSink(nullptr);
      reading->model->lendFunction(reading->lent);
    }
    Suspended(const Suspended &) = delete;
    Suspended &operator=(const Suspended &) = delete;

  private:
    const StagedModelReading *reading;
  };

private:
  void restore() const {
    model->setFunctionDemandSink(sink);
    model->lendFunction(previous);
  }
  const SemanticModel *model;
  const SemanticModel::LentFunction *lent;
  std::unordered_set<FunctionId> *sink = nullptr;
  const SemanticModel::LentFunction *previous = nullptr;
};

struct MacroProofAccess;

class SemanticVisitor::Impl final : public ExprVisitor,
                                    public StmtVisitor,
                                    public SemanticInstanceProvider {
public:
  std::size_t genericInstanceLimit() const override {
    return compileLimits.genericInstances;
  }
  const CompileLimits &limits() const { return compileLimits; }

  enum class ThreadTransferBoundary { Owned, Scoped };

  [[nodiscard]] std::optional<ScopedThreadTaskShape>
  scopedThreadTaskShapeFor(const SemanticType &type);

  enum class ProgramEffectOwnerKind {
    None,
    Initializer,
    Function,
    Constructor,
    FunctionDefaultArgument,
    ConstructorDefaultArgument,
    Destructor,
    FieldInitializers,
    Lambda,
    ConcreteInstance,
    ConcreteLocal,
  };

  struct ProgramEffectOwner {
    ProgramEffectOwnerKind kind = ProgramEffectOwnerKind::None;
    std::size_t id = 0;

    [[nodiscard]] bool valid() const {
      return kind != ProgramEffectOwnerKind::None && id != 0;
    }

    friend bool operator==(const ProgramEffectOwner &,
                           const ProgramEffectOwner &) = default;
  };

  struct ProgramEffectOwnerHash {
    [[nodiscard]] std::size_t
    operator()(const ProgramEffectOwner &owner) const {
      return (owner.id << 3U) ^ static_cast<std::size_t>(owner.kind);
    }
  };

  struct ProgramStorageEffectUse {
    SymbolId symbol = 0;
    SourceSpan span;
    const Expr *expression = nullptr;
    bool deferredConstantCandidate = false;
  };

  struct ProgramEffectEdge {
    ProgramEffectOwner target;
    SourceSpan span;
    bool cleanup = false;
  };

  struct ProgramUnknownEffect {
    SourceSpan span;
    std::string reason;
    bool cleanup = false;
  };

  struct ProgramExpressionEffects {
    ProgramEffectOwner owner;
    std::size_t order = 0;
    std::size_t edgeStart = 0;
    std::size_t edgeEnd = 0;
    std::size_t unknownStart = 0;
    std::size_t unknownEnd = 0;
    std::size_t storageUseStart = 0;
  };

  struct ProgramTemporaryCleanup {
    const Expr *producer = nullptr;
    SemanticType type = SemanticType::Unknown;
    bool consumed = false;
  };

  struct ProgramFullExpressionState {
    SemanticFullExpression source;
    ProgramEffectOwner owner;
    std::vector<ProgramTemporaryCleanup> temporaries;
  };

  // These indices and typed-operation slices belong to one SemanticModel
  // snapshot. A new instance delta restarts its local full-expression order;
  // restoring only that model without this cache would mix specializations.
  struct ProgramExpressionCache {
    std::size_t indexedFullExpressions = 0;
    std::vector<const Expr *> evaluationOrder;
    std::unordered_map<const Expr *, SemanticFullExpression>
        fullExpressionRoots;
    std::unordered_map<const Expr *, ProgramExpressionEffects>
        programExpressionEffects;
  };

  struct ProgramEffectSummary {
    // An effect query cannot certify an invalid body. Its ordinary instance
    // analysis owns diagnostics, including discovery of independent type
    // assertions; retained errors gate that path if its result later changes.
    bool invalidBody = false;
    std::vector<ProgramStorageEffectUse> uses;
    std::vector<ProgramEffectEdge> edges;
    std::vector<ProgramUnknownEffect> unknown;
    // The contract of a lambda that is not checked again. The last build says
    // what it does.
    std::string recorded;
  };

  struct ProgramConcreteEffectQuery {
    ProgramEffectOwner target;
    SemanticType owner = SemanticType::Unknown;
    std::vector<SemanticType> types;
    std::vector<CompileTimeValue> values;
    SourceSpan site;
    bool complete = false;
    std::vector<SemanticDiagnostic> invalidDiagnostics;
  };
  struct ProgramConcreteEffectState {
    std::vector<ProgramConcreteEffectQuery> queries;
    // Source-local owner IDs are scoped to instance deltas. Exported graph
    // nodes retain the selecting query as well as that local source identity.
    std::vector<std::pair<std::size_t, ProgramEffectOwner>> localOwners;
    // Hash buckets accelerate lookup; the ordered vector alone assigns IDs.
    std::unordered_map<std::size_t, std::vector<std::size_t>> buckets;
    std::unordered_map<InstanceAnalysisKey, std::vector<std::size_t>,
                       InstanceAnalysisKeyHash>
        invalidInstances;
    std::size_t analyzed = 0;
  };

  void recordConcreteProgramEffect(ProgramEffectOwner target,
                                   const SemanticType &owner,
                                   const std::vector<SemanticType> &types,
                                   const std::vector<CompileTimeValue> &values,
                                   const SourceSpan &site);
  // The index of the query for this exact concrete target, registered if new.
  static std::size_t
  concreteProgramQueryHash(ProgramEffectOwner target, const SemanticType &owner,
                           const std::vector<SemanticType> &types,
                           const std::vector<CompileTimeValue> &values);
  static std::size_t concreteProgramQuery(
      ProgramConcreteEffectState &state, ProgramEffectOwner target,
      const SemanticType &owner, const std::vector<SemanticType> &types,
      const std::vector<CompileTimeValue> &values, const SourceSpan &site);
  void closeConcreteProgramEffects(const ProgramInitializationPlan &plan);
  void preserveInvalidProgramEffectDiagnostics(
      const InstanceAnalysisKey &key, SemanticInstanceAnalysis &analysis) const;

  explicit Impl(
      TargetInfo target, const SourceGraph *sourceGraph,
      bool toolingOccurrences, FrontendWorkMetrics *workMetrics,
      const SourceManager *sources,
      RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off,
      bool requireFunctionDefinitions = false,
      TrustedBodyAnalysis trustedBodies = TrustedBodyAnalysis::Complete,
      SourceDebugProfile sourceDebugProfile = SourceDebugProfile::None,
      CompileLimits compileLimits = {},
      const SemanticModel *summaryBase = nullptr)
      : target(std::move(target)), sourceGraph(sourceGraph), sources(sources),
        toolingOccurrences(toolingOccurrences), workMetrics(workMetrics),
        rawPointerAudit(rawPointerAudit),
        requireFunctionDefinitions(requireFunctionDefinitions),
        trustedBodies(trustedBodies), sourceDebugProfile(sourceDebugProfile),
        compileLimits(compileLimits), summaryBase(summaryBase) {
    semanticModel.setToolingOccurrencesEnabled(toolingOccurrences);
    semanticModel.setSourceDebugProfile(sourceDebugProfile);
  }

  // Every public analysis entry point establishes one complete request state.
  // Constructor configuration remains on Impl; no result, AST pointer, flow
  // fact, diagnostic, or identity counter survives this operation.
  void resetRequestState(const Program *program);

  // Lifetime schemes (semantic_region_schemes.cpp). Null until one is asked
  // for.
  class RegionSchemes;
  std::shared_ptr<RegionSchemes> regionSchemes;
  [[nodiscard]] RegionSchemes &regionSchemeBuilder();
  const RegionScheme &regionScheme(const SchemeOwner &owner);
  std::optional<RegionStorageDeclaration> storageDeclaration(SymbolId) const;
  std::optional<std::string> storageMemberIdentity(SymbolId) const;

  RegionTypes
  substituteRegionTypes(const std::vector<RegionType> &types,
                        const RegionSubstitution &substitution,
                        const std::unordered_set<SchemeRegion> &repeated,
                        const RegionSource &fresh);
  RegionTypes freshRegionType(const SemanticType &type,
                              const RegionSource &fresh);
  RegionTypes instanceRegionType(const SemanticType &type,
                                 const RegionSource &fresh);
  const RegionScheme &lambdaScheme(const SemanticType &type);
  WrittenLocal writtenLocalType(const SchemeOwner &body,
                                const VariableDecl &local,
                                const RegionSource &fresh);
  WrittenRegions writtenRegions(const SchemeOwner &body, const Expr &expression,
                                const RegionSource &fresh);
  std::optional<std::vector<std::optional<WrittenLocal>>>
  typeDefaults(const SchemeOwner &function, const RegionSource &fresh);
  std::vector<SchemeOwner> intrinsicDeclarations(IntrinsicKind kind);
  std::vector<const Stmt *> regionDeclarations() const;
  std::vector<SchemeOwner> regionSchemeOwners(SourceUnitId unit);

  [[nodiscard]] bool rawAuditEnabled() const {
    return rawPointerAudit != RawPointerAuditMode::Off;
  }

  bool check(const Program &program);

  bool suggestEnumSwitchCases = false;
  std::unordered_set<const FunctionDecl *> requiredFunctionBodies;
  std::unordered_set<const ConstructorDecl *> requiredConstructorBodies;
  // Bodies late demand completes for HIR, which could not bind them.
  std::unordered_set<const FunctionDecl *> lateDemandRoots;
  // Cooperative cancellation of check(program) (see SemanticVisitor). Safe
  // points throw AnalysisCancelled, which only SemanticVisitor::check catches;
  // the abandoned analyzer is discarded. Speculative workers never receive it.
  struct AnalysisCancelled {};
  struct ErrorLimitReached {};
  void finishLimitedAnalysis();
  bool enforceErrorLimit = false;
  bool memberCompletionQuery = false;
  std::optional<bool> concreteMemberCapture;
  [[nodiscard]] bool isConcreteMemberQuerySite(const Token &token) const;
  [[nodiscard]] bool capturedMemberQuery() const;
  const std::atomic<bool> *cancellation = nullptr;
  const std::function<void()> *registrationObserver = nullptr;
  const SemanticVisitor::EntryDiagnosticObserver *entryDiagnosticObserver =
      nullptr;
  // FrontendOptions::reuseConstantEvaluations; workers share the request's
  // StagedConstantResults, which carries it.
  bool reuseConstantEvaluations = true;
  // Whether specializedLambdaCalls is filled.
  bool recordsLambdaSchemes = false;
  bool recordsProjectedStores = false;
  void setProjectedStoreRecording(bool record) {
    recordsProjectedStores = record;
    semanticModel.projectedStores_.rows.clear();
  }
  // Workers share the request's StagedConstantResults, which carries it.
  std::shared_ptr<HirConstantInstances> constantInstances;
  std::shared_ptr<ConstantUses> constantUses;
  struct ConstantRuns {
    std::vector<const FunctionDecl *> functions;
    // The declarations whose lines they read.
    std::vector<ConstantUses::Place> lines;
  };
  void noteConstantUses(const ConstantRuns &, const Token &callSite);
  void noteOutOfOrder(const FunctionDecl *callee) const;
  bool nativeBorrowCheck = false;
  // While the expression of a constant is judged: the scheme of the function
  // that stands for it, which no declaration describes.
  const RegionScheme *stagedExpressionScheme = nullptr;
  class StagedRegionSchemes;
  // Whether the lifetime check judges what constants run, in a worker too.
  [[nodiscard]] bool nativeConstants() const {
    return nativeBorrowCheck ||
           (requestSession.stagedConstants &&
            requestSession.stagedConstants->nativeBorrowCheck);
  }
  // What outlives this analysis: stores of finished macro programs, of their
  // proofs and of their results, in memory or on disk. Another checker may have
  // judged what they hold, and no row says which. So with the lifetime check
  // an analysis neither reads nor fills one.
  [[nodiscard]] const MacroProofAccess *storedMacroProofs() const;
  void setProceduralVerificationCache(std::shared_ptr<MirVerificationCache>);
  [[nodiscard]] std::vector<GenericBody> genericBodies() const {
    std::vector<GenericBody> found;
    for (const SourceUnit &unit : sourceGraph->sourceUnits())
      if (!sourceGraph->isCompilerTrusted(unit.id))
        model().collectGenericBodies(unit.id, found);
    return found;
  }
  SemanticVisitor::MacroUnitObserver onMacroUnit;
  std::shared_ptr<MirVerificationCache> proceduralVerificationCache;
  unsigned proceduralBodyJobs = 1;
  // FrontendOptions::deferConstexprBodies: reachableDeferrable accepts
  // trusted constexpr definitions too.
  bool deferConstexprBodies = true;
  // FrontendOptions::declarationsOnly.
  bool declarationsOnly = false;
  bool analysisCancelled = false;
  void throwIfCancelled() const {
    if (enforceErrorLimit && compileLimits.errorLimit != 0) {
      std::size_t errors = errorDiagnosticCount(diagnostics);
      for (const auto &held : heldDiagnostics)
        errors += errorDiagnosticCount(held);
      if (errors >= compileLimits.errorLimit)
        throw ErrorLimitReached{};
    }
    if (cancellation != nullptr &&
        cancellation->load(std::memory_order_relaxed))
      throw AnalysisCancelled{};
  }
  // An initializer-effect worker reaches preamble bodies in its own copy of
  // the analysis; only the analysis it serves reports them, so only that one
  // counts them in `semanticPreambleReachedBodies`.
  bool countsPreambleReach = true;

  bool check(const Expr &expr);

  bool applyProgramRequest(const Program &program,
                           const ProgramRequest &request);

  [[nodiscard]] bool hadError() const;
  // The refused constants (see StagedConstantResults::Refusal) from `first`
  // on that `reported` does not mention.
  [[nodiscard]] std::vector<Diagnostic>
  constantRefusals(std::span<const Diagnostic> reported,
                   std::size_t first = 0) const;
  void settleConstantRefusals();
  // Ends an analysis: whatever became of the errors that explained omitted
  // refusals (Diagnostic::omittedRefusal), a list without an error reports
  // them. An unexpanded macro can therefore never pass.
  void settleOmittedRefusals();

  [[nodiscard]] const std::vector<SemanticDiagnostic> &errors() const;

  [[nodiscard]] SemanticType expressionType() const;

  [[nodiscard]] const SemanticModel &model() const;
  [[nodiscard]] SourceDebugProfile requestedSourceDebugProfile() const {
    return sourceDebugProfile;
  }

  // Moves the accumulated model out of the visitor. The visitor must not run
  // further analysis (including concrete instance reanalysis) afterwards.
  [[nodiscard]] SemanticModel takeModel();

  [[nodiscard]] SemanticTypeTraits
  traitsFor(const SemanticType &type) const override;

  [[nodiscard]] bool
  requiresActiveCleanupFor(const SemanticType &type) const override;
  [[nodiscard]] bool
  lifecycleBoundBorrowCarrierFor(const SemanticType &type) const override;
  [[nodiscard]] std::optional<EnumTypeInfo>
  enumTypeFor(const SemanticType &type) const override;
  [[nodiscard]] SemanticType computedType(SemanticType type) const override {
    return selectExactClassSpecialization(std::move(type));
  }

  void attachDeclarationDocumentation(SymbolId symbol, const Stmt &declaration);

  void attachTokenDocumentation(SymbolId symbol, const Token &declaration);

  // Concrete instance reanalysis runs on this visitor inside a detach/
  // restore bracket instead of copying the whole visitor per instance. The
  // bracket detaches the accumulated model and diagnostics, analysis writes
  // into an empty delta that reads through to the detached base, and the
  // bracket then restores the base and identity counters. Analyses are
  // strictly sequential: a bracket must close before the next one opens.
  // A summary worker already has a suspended caller. It can read that
  // caller's model in place and use exactly the same private delta. While
  // the bracket is open, reanalysisBase names the model being read and the
  // instance is on the staging chain's list of open reanalyses.
  struct InstanceAnalysisScope {
    InstanceAnalysisScope(Impl &visitor, InstanceAnalysisKey instance)
        : visitor(visitor), detachedModel(std::move(visitor.semanticModel)),
          baseModel(visitor.borrowedInstanceBase(detachedModel)),
          baseDiagnostics(std::move(visitor.diagnostics)),
          savedGenericParameterId(visitor.nextGenericParameterId),
          savedConstructorId(visitor.nextConstructorId),
          savedFunctionId(visitor.nextFunctionId),
          savedLambdaId(visitor.nextLambdaId),
          savedPlaceSelectionId(visitor.nextPlaceSelectionId),
          savedProgramExpressionCache(
              std::move(visitor.requestSession.programExpressionCache)),
          savedFullExpressionStates(
              std::move(visitor.requestSession.fullExpressionStates)),
          openReanalyses(visitor.openReanalyses()) {
      visitor.catalog.assertUnchangedSinceSeal();
      visitor.semanticModel.beginInstanceDelta(baseModel,
                                               visitor.instanceSymbolCeiling);
      // Keep recording the functions consulted for late body demand, even
      // when the worker itself started with an empty model.
      visitor.semanticModel.setFunctionDemandSink(baseModel.functionDemandSink);
      if (visitor.summaryBase && visitor.workMetrics)
        ++visitor.workMetrics->semanticBorrowSummaryBaseReuses;
      if (auto *tables = visitor.semanticModel.sourceDebug_.tables.get())
        tables->instance = {.concrete = true,
                            .kind = static_cast<std::uint8_t>(instance.kind),
                            .declaration = instance.declaration,
                            .classTypes = instance.classTypes,
                            .classValues = instance.classValues,
                            .types = instance.types,
                            .values = instance.values};
      visitor.requestSession.programExpressionCache = {};
      visitor.requestSession.fullExpressionStates.clear();
      if (visitor.journalNextInstance)
        visitor.semanticModel.beginInstanceReuseJournal();
      visitor.diagnostics.clear();
      visitor.reanalysisBase = &baseModel;
      key = instance;
      enclosingKey = std::exchange(visitor.reanalysisKey, &key);
      // A constant that one of the instance's static assertions requires can
      // need the instance itself (reflecting on its own fields, constructing
      // it), so staging may reanalyse it in a nested worker. The enclosing
      // reanalysis owns those assertions and an assertion yields no value,
      // so the nested one supplies the instance's facts without them.
      nested = std::find(openReanalyses->begin(), openReanalyses->end(),
                         instance) != openReanalyses->end();
      if (!nested)
        openReanalyses->push_back(std::move(instance));
      visitor.requestSession.assertionsOwnedUpChain = nested;
    }

    ~InstanceAnalysisScope() { visitor.catalog.assertUnchangedSinceSeal(); }

    // Takes the delta and diagnostics and restores the visitor. A detached
    // base moves back with it. A borrowed base never moved. Call exactly once.
    [[nodiscard]] SemanticInstanceAnalysis finish() {
      // A build-local reuse places another analyzer's delta in a reserved
      // gap only where no delta of this analyzer lies.
      if ((visitor.buildLocalInstanceReuse || visitor.localInstances) &&
          !visitor.summaryBase)
        visitor.reserveInstanceRange(visitor.semanticModel);
      visitor.instanceSymbolCeiling =
          visitor.semanticModel.database().symbolIdentityCeiling();
      visitor.instanceLambdaCeiling =
          std::max(visitor.instanceLambdaCeiling, visitor.nextLambdaId);
      // A reusable delta must not carry an identity another snapshot could
      // assign to something else; these counters restart for every instance.
      visitor.lastInstanceAllocatedIdentities =
          visitor.nextGenericParameterId != savedGenericParameterId ||
          visitor.nextConstructorId != savedConstructorId ||
          visitor.nextFunctionId != savedFunctionId ||
          visitor.nextLambdaId != savedLambdaId;
      visitor.settleOmittedRefusals();
      SemanticInstanceAnalysis result{.model = std::move(visitor.semanticModel),
                                      .diagnostics =
                                          std::move(visitor.diagnostics)};
      visitor.semanticModel = std::move(detachedModel);
      visitor.requestSession.programExpressionCache =
          std::move(savedProgramExpressionCache);
      visitor.requestSession.fullExpressionStates =
          std::move(savedFullExpressionStates);
      visitor.diagnostics = std::move(baseDiagnostics);
      visitor.nextGenericParameterId = savedGenericParameterId;
      visitor.nextConstructorId = savedConstructorId;
      visitor.nextFunctionId = savedFunctionId;
      visitor.nextLambdaId = savedLambdaId;
      visitor.nextPlaceSelectionId = savedPlaceSelectionId;
      visitor.instanceBaseModel = nullptr;
      visitor.reanalysisBase = nullptr;
      visitor.reanalysisKey = enclosingKey;
      visitor.instanceAnalysisActive = false;
      visitor.requestSession.assertionsOwnedUpChain = false;
      if (!nested)
        openReanalyses->pop_back();
      if (!visitor.summaryBase && !visitor.stagedBase)
        result.model.rebase(&visitor.semanticModel);
      return result;
    }

    Impl &visitor;
    SemanticModel detachedModel;
    const SemanticModel &baseModel;
    std::vector<SemanticDiagnostic> baseDiagnostics;
    GenericParameterId savedGenericParameterId;
    ConstructorId savedConstructorId;
    FunctionId savedFunctionId;
    LambdaId savedLambdaId;
    std::size_t savedPlaceSelectionId;
    ProgramExpressionCache savedProgramExpressionCache;
    std::vector<ProgramFullExpressionState> savedFullExpressionStates;
    std::shared_ptr<std::vector<InstanceAnalysisKey>> openReanalyses;
    InstanceAnalysisKey key;
    const InstanceAnalysisKey *enclosingKey = nullptr;
    bool nested = false;
  };

  // Concrete instances whose reanalysis is open along the current staging
  // chain: this analyzer's own and those of the analyzers whose constants
  // staged into it. Staged workers share the list.
  [[nodiscard]] std::shared_ptr<std::vector<InstanceAnalysisKey>>
  openReanalyses() {
    if (!requestSession.openReanalyses)
      requestSession.openReanalyses =
          std::make_shared<std::vector<InstanceAnalysisKey>>();
    return requestSession.openReanalyses;
  }

  // New concrete-only declarations must not reuse another instance's IDs.
  // Primary declaration IDs remain inherited; the base snapshot stays
  // immutable.
  SymbolId instanceSymbolCeiling = 0;
  // Lambda identities issued by any instance delta so far. A late demand
  // continues the base above it, so a base lambda never shares an identity
  // with a concrete-only lambda of an existing delta.
  LambdaId instanceLambdaCeiling = 0;

  // ---- Late demand ------------------------------------------------------
  // Reachable analysis finishes with compiler-trusted bodies that nothing it
  // analysed demanded. Concrete discovery (HIR, through the public
  // SemanticVisitor provider) can still select one. Rather than discarding
  // the analysis and repeating it with that body required, analyzeLateDemand
  // completes the body's primary analysis in the base model, exactly as the
  // deferred-body drain would have, and finalizes precisely the bodies it
  // analysed. Conditions under which that would not equal analysing the body
  // in the pass make it refuse or fail, and the caller falls back to the
  // bounded repeated analysis.
  struct LateFinalizationScope {
    const std::unordered_set<const FunctionDecl *> *functions = nullptr;
    const std::unordered_set<const Call *> *calls = nullptr;
    std::size_t forwardings = 0;
    std::size_t cThreadCallUses = 0;
    std::size_t unsafeBlockCandidates = 0;
    std::size_t mutableLocalCandidates = 0;
    std::size_t genericDefaultConstantUses = 0;
    // Occurrence counts per source unit before the batch, and the units the
    // batch extended.
    std::unordered_map<SourceUnitId, std::size_t> occurrenceCounts;
    std::unordered_set<SourceUnitId> units;
    // Program-effect owners of the batch: its functions and the lambdas it
    // created (identities from firstLambda on).
    std::unordered_set<FunctionId> functionIds;
    LambdaId firstLambda = 0;
  };
  // Set once the complete request (body phase and finalization) is done.
  bool lateDemandReady = false;
  [[nodiscard]] std::unordered_set<const ConstructorDecl *>
  unmetConstructorDemandList() const {
    return requestSession.bodyContext == nullptr
               ? std::unordered_set<const ConstructorDecl *>{}
               : requestSession.bodyContext->neededConstructors();
  }
  // Needs left for the request (see SemanticVisitor::unmetBodyDemands).
  [[nodiscard]] std::vector<const FunctionDecl *> unmetBodyDemandList() const {
    auto needs = requestSession.bodyContext == nullptr
                     ? std::vector<const FunctionDecl *>{}
                     : requestSession.bodyContext->outstandingNeeds();
    needs.insert(needs.end(), initializerBodyNeeds.begin(),
                 initializerBodyNeeds.end());
    return needs;
  }
  // See SemanticVisitor::bodiesMissingInConstants.
  [[nodiscard]] std::vector<const FunctionDecl *>
  bodiesMissingInConstants() const;
  // Bound package functions that may access storage, and that code outside
  // main reaches.
  std::vector<const FunctionDecl *> initializerBodyNeeds;
  void needInitializerBody(ProgramEffectOwner owner);
  [[nodiscard]] const std::set<std::string> *
  recordedStorage(ProgramEffectOwner owner) const;
  [[nodiscard]] const std::set<std::string> *
  recordedStorage(const Token &name) const;
  // A late batch broke an equivalence condition after analysing; the
  // analysis must be repeated with lateDemandedBodies required.
  bool lateDemandFailed = false;
  std::vector<const FunctionDecl *> lateDemandedBodies;
  // Deferred declarations by position in deferredBodies.
  std::unordered_map<const FunctionDecl *, std::size_t> deferredBodyIndex;
  // Program-effect owners the initializer-effect validation visited.
  std::unordered_set<ProgramEffectOwner, ProgramEffectOwnerHash>
      initializerEffectOwners;
  // Bodies analysed by the current late batch, in analysis order.
  std::vector<const FunctionDecl *> *lateAnalyzedBodies = nullptr;
  const LateFinalizationScope *lateFinalization = nullptr;

  // ---- Trusted prefix preamble (semantic_preamble.cpp) -------------------
  // Set while buildPreamble analyses the prefix: bodies Reachable analysis
  // would defer are bucketed instead of reported.
  bool buildingPreamble = false;
  // Set by adoptPreamble: the next check() resumes from this preamble's
  // state and analyses only the declarations after the first
  // adoptedPrefixDeclarations.
  std::shared_ptr<const SemanticPreamble> adoptedPreamble;
  std::size_t adoptedPrefixDeclarations = 0;
  // The declarations a resumed analysis adds; lexical frames point into it,
  // so it lives as long as the analyzer.
  StmtList resumeDeclarations;
  // Registration below these positions/identities was adopted from the
  // preamble; whole-catalog registration passes start here.
  struct RegistrationFloor {
    std::size_t classes = 0;
    std::size_t enums = 0;
    std::size_t typeAliases = 0;
    std::size_t concepts = 0;
    FunctionId functions = 0;
  } registrationFloor;
  template <class T>
  [[nodiscard]] static std::span<T> registering(std::vector<T> &items,
                                                std::size_t floor) {
    return std::span<T>(items).subspan(std::min(floor, items.size()));
  }
  template <class T>
  [[nodiscard]] static std::span<const T>
  registering(const std::vector<T> &items, std::size_t floor) {
    return std::span<const T>(items).subspan(std::min(floor, items.size()));
  }
  // Whether bounded analysis would defer this body (its kind and unit), as
  // seen at its declaration; deferTrustedBody adds the mode and context.
  [[nodiscard]] bool reachableDeferrable(const FunctionDecl &stmt) const;
  // A deferred checked package definition the application binds to its
  // native entry: reaching it is no reason to analyse it or its callees.
  [[nodiscard]] bool boundPackageBody(const FunctionDecl &declaration) const;
  [[nodiscard]] const CheckedBody *
  recordedBody(const FunctionDecl &declaration) const;
  [[nodiscard]] const CheckedBody *recordedCheck(const Token &name) const;
  [[nodiscard]] bool bindRecordedFacts(const FunctionDecl &declaration);
  bool bindRecordedText(const FunctionDecl &declaration,
                        const CheckedBody &row);
  void requireBodyFacts(const FunctionInfo &function);
  // Whether the toolchain or a package's own build checked the declaration
  // `name` names.
  [[nodiscard]] bool declarationChecked(const Token &name) const;
  // The same, of a whole unit.
  [[nodiscard]] bool unitChecked(SourceUnitId id) const;
  // Whether a constructor or destructor body that was checked before is left
  // alone until a concrete analysis needs it.
  [[nodiscard]] bool leavesLifecycleBody(const ConstructorDecl &stmt) const;
  [[nodiscard]] bool leavesLifecycleBody(const DestructorDecl &stmt) const;
  [[nodiscard]] bool lifecycleChecked(const Token &name) const;
  // check() for an adopted preamble.
  [[nodiscard]] bool checkResumed(const Program &program);
  // The registration passes over `declarations`, honouring registrationFloor
  // for the whole-catalog ones; shared by check() and checkResumed().
  void registerDeclarations(const StmtList &declarations);
  // The body phase over `declarations` (between beginScope and endScope).
  void analyzeBodies(const StmtList &declarations,
                     const LateFinalizationScope *scope);
  void freezePreamble();
  // Drops the caller-owned graph, sources and metrics a frozen preamble
  // must not keep, and makes an unused analyzer of the same configuration.
  void detachFromCaller();
  std::optional<std::vector<Diagnostic>>
  diagnoseRegisteredLookup(const Program &, const SourceManager &,
                           const Token &, const FunctionDecl *,
                           const std::atomic<bool> *cancellation,
                           const SourceSpan *requiredLocal) const;
  std::optional<std::vector<Diagnostic>>
  diagnoseEditedBody(const EditedFunctionBody &, const std::atomic<bool> *,
                     const Token *lookup = nullptr,
                     const SourceSpan *requiredLocal = nullptr) const;
  [[nodiscard]] std::unique_ptr<Impl> blankLikeThis() const;
  [[nodiscard]] std::unique_ptr<Impl> freshRequest() const;
  void adoptPreambleState();
  // Reports the preamble bodies reached from `roots`, the demanded
  // functions and (with `all`) every preamble body, with the bodies they in
  // turn consulted. Returns whether a reported diagnostic is an error.
  bool reachPreambleBodies(std::span<const FunctionDecl *const> roots,
                           bool all);
  // Reaches the preamble bodies among `consulted` that are not reported
  // yet. When one of them reports an error, marks late demand failed with
  // those bodies required, exactly as a failed late analysis, and returns
  // true.
  bool
  reachConsultedPreambleBodies(const std::unordered_set<FunctionId> &consulted);

  bool analyzeLateDemand(std::span<const FunctionDecl *const> roots);

  // See SemanticInstanceProvider::declareLambda.
  DeclaredLambda declareLambda(LambdaInfo info) override;
  void finalizeLateDemand(const LateFinalizationScope &scope);
  void drainDemandedDeferredBodies();
  // A deferred trusted body that no analysis has demanded yet.
  [[nodiscard]] bool pendingDeferredBody(const FunctionDecl *declaration) const;
  // For the body context's owner, a tracked body is Deferred exactly when
  // pendingDeferredBody holds (GTI_COMPILER_VALIDATION; see BodyContext).
  void checkBodyContextConsistency(const FunctionDecl *declaration,
                                   bool pending) const;
  // Finalization covers every analysed body, or one late batch.
  [[nodiscard]] bool finalizesFunction(const FunctionInfo &function) const;
  [[nodiscard]] bool infersOwnedCallables(const FunctionInfo &function) const;
  [[nodiscard]] bool finalizesCall(const Call *call) const;

  struct InstanceReuseProbe {
    const InstanceAnalysisKey &key;
    bool privateTier = false;
    bool lookup = true;
    bool hit = false;
  };

  // Runs one concrete instance analysis for an external (HIR) consumer. An
  // instance that consulted a pending deferred function is analysed again
  // after that function's late demand, so it never keeps a fact that a body
  // analysed in the pass would have changed.
  // `finalConsulted`, when given, receives the functions the returned
  // analysis consulted.
  template <typename Analyze>
  [[nodiscard]] SemanticInstanceAnalysis
  withLateDemand(Analyze analyze,
                 std::unordered_set<FunctionId> *finalConsulted = nullptr,
                 InstanceReuseProbe *reuse = nullptr) {
    lateDemandResultClean = true;
    if (!lateDemandReady || bodyPhaseActive || instanceAnalysisActive)
      return analyze();
    const std::shared_ptr<BodyContext> context = requestSession.bodyContext;
    const std::uint64_t refusalsBefore = constantRefusalSerial();
    const std::size_t firstRefusal =
        requestSession.stagedConstants
            ? requestSession.stagedConstants->refusals.size()
            : 0;
    for (std::size_t round = 0;; ++round) {
      if (reuse != nullptr && reuse->lookup) {
        if (auto cached =
                reuseInstance(reuse->key, reuse->lookup, reuse->privateTier)) {
          reuse->hit = true;
          return std::move(*cached);
        }
      }
      std::unordered_set<FunctionId> consulted;
      SemanticInstanceAnalysis result;
      // The instance analysis is an attempt (see withBodyDemands): the
      // bodies its compile-time paths needed are taken before anything below
      // makes them available, and it is repeated once any of them is.
      BodyContext::AttemptNeeds needs;
      const std::size_t diagnosticMark = diagnostics.size();
      {
        const FunctionDemandScope probe(semanticModel, &consulted);
        if (context != nullptr && context->anyUnfinished()) {
          const BodyAttemptScope scope(*context, needs);
          result = analyze();
        } else {
          result = analyze();
        }
      }
      result.model.setFunctionDemandSink(nullptr);
      const std::vector<const FunctionDecl *> needed =
          context == nullptr ? std::vector<const FunctionDecl *>{}
                             : attemptOutstandingNeeds(*context, needs);
      // A failure the attempt reported may be an artefact of a missing body;
      // its diagnostics are set aside so they cannot refuse the late demand
      // that completes it, and return unless the attempt is repeated.
      std::vector<Diagnostic> attemptDiagnostics;
      if (!needed.empty()) {
        attemptDiagnostics.assign(
            std::make_move_iterator(
                diagnostics.begin() +
                static_cast<std::ptrdiff_t>(diagnosticMark)),
            std::make_move_iterator(diagnostics.end()));
        diagnostics.resize(diagnosticMark);
      }
      const auto finish = [&]() -> SemanticInstanceAnalysis {
        diagnostics.insert(diagnostics.end(),
                           std::make_move_iterator(attemptDiagnostics.begin()),
                           std::make_move_iterator(attemptDiagnostics.end()));
        for (const FunctionDecl *body : needed)
          if (context->pending(body))
            context->need(*body);
        if (context != nullptr)
          context->carryRequests(needs);
        // Such an error belongs to the instance that asked, like its others.
        for (Diagnostic &refusal :
             constantRefusals(result.diagnostics, firstRefusal))
          result.diagnostics.push_back(std::move(refusal));
        lateDemandResultClean =
            needed.empty() && constantRefusalSerial() == refusalsBefore;
        if (needed.empty() && context != nullptr)
          context->commitWrites(needs);
        if (finalConsulted != nullptr)
          *finalConsulted = std::move(consulted);
        return std::move(result);
      };
      // A preamble body it consulted is complete already; reaching it reports
      // what the body held back, and an error there fails the request as a
      // fresh late analysis would have.
      if (adoptedPreamble != nullptr && reachConsultedPreambleBodies(consulted))
        return finish();
      std::vector<const FunctionDecl *> demanded;
      for (const FunctionId id : consulted) {
        const FunctionInfo *function = semanticModel.findFunction(id);
        if (function != nullptr && pendingDeferredBody(function->declaration) &&
            !boundPackageBody(*function->declaration) &&
            !recordedBody(*function->declaration))
          demanded.push_back(function->declaration);
      }
      std::vector<const FunctionDecl *> heldBack;
      for (const FunctionDecl *body : needed) {
        if (context->state(body) == BodyState::HeldBack)
          heldBack.push_back(body);
        else if (pendingDeferredBody(body) &&
                 std::find(demanded.begin(), demanded.end(), body) ==
                     demanded.end())
          demanded.push_back(body);
      }
      // A held-back preamble body a compile-time path needed is reached like
      // one the instance consulted.
      if (!heldBack.empty() && reachPreambleBodies(heldBack, false)) {
        lateDemandFailed = true;
        lateDemandedBodies.insert(lateDemandedBodies.end(), heldBack.begin(),
                                  heldBack.end());
        return finish();
      }
      const bool late = !demanded.empty() && analyzeLateDemand(demanded);
      const bool available = std::any_of(
          needed.begin(), needed.end(), [&](const FunctionDecl *body) {
            return context->state(body) == BodyState::Analysed;
          });
      if ((!late && !available) || round + 1 >= bodyDemandRoundLimit)
        return finish();
    }
  }

  // ---- Instance reuse ---------------------------------------------------
  // Bounded (Reachable) analysis may reuse a concrete instance analysis of an
  // earlier snapshot through an InstanceAnalysisCache owned by the frontend
  // caller. Only instances of compiler-trusted declarations whose arguments
  // name only compiler-trusted types qualify, and only within a generation
  // whose trusted units and registration identities are identical. A reused
  // delta must also pass its own journal: every base identity it read still
  // denotes the same declaration, its own identity range is free, and every
  // function it consulted is analysed (pending ones are late-demanded first,
  // exactly as a fresh analysis would). Reuse never replaces analysis with a
  // second path: the delta is this analyzer's own earlier output.
  std::shared_ptr<InstanceAnalysisCache> instanceCache;
  std::string instanceCacheContext;
  // The cache lives only as long as this analysis (an artifact build), so
  // every unit is as fixed as a trusted one is across editor snapshots.
  bool buildLocalInstanceReuse = false;
  bool privateSweep = false;
  // A private tier alongside the editor cache. Its keys can name application
  // declarations. Neither the generation nor its entries are published.
  std::shared_ptr<InstanceAnalysisCache> localInstances;
  InstanceAnalysisCache::Generation localGeneration;
  enum class InstanceReuseState { Unprepared, Active, Unavailable };
  InstanceReuseState instanceReuseState = InstanceReuseState::Unprepared;
  InstanceAnalysisCache::Generation instanceGeneration;
  const Program *analyzedProgram = nullptr;
  // Symbol identities registration assigned (stage 1-7); body analysis
  // continues above it.
  SymbolId registrationSymbolCeiling = 0;
  bool journalNextInstance = false;
  bool lastInstanceAllocatedIdentities = false;
  // Instance-delta identity ranges (first, last) live in this request.
  std::vector<std::pair<SymbolId, SymbolId>> instanceSymbolRanges;
  std::vector<std::pair<InstanceAnalysisKey, InstanceAnalysisCacheEntry>>
      pendingInstanceEntries;

  std::unordered_set<InstanceAnalysisKey, InstanceAnalysisKeyHash>
      requestedInstances;
  bool tracingInstances() const {
    return (workMetrics && workMetrics->traceInstanceRequests) ||
           traceInstanceWork.load(std::memory_order_relaxed);
  }
  void recordInstanceWork(WorkKind kind) const {
    countWork(kind);
    if (workMetrics)
      ++workMetrics->instanceWork.counts[static_cast<std::size_t>(kind)];
  }
  void recordInstanceRequest(const InstanceAnalysisKey &key, WorkKind phase);
  void resetInstanceReuse();
  [[nodiscard]] bool prepareInstanceReuse();
  [[nodiscard]] std::uint64_t trustedRegistrationFingerprint() const;
  [[nodiscard]] bool trustedUnit(SourceUnitId unit) const;
  // A unit whose declarations an instance delta may name: a trusted unit,
  // or any unit when the cache is local to this analysis.
  [[nodiscard]] bool reusableInstanceUnit(SourceUnitId unit, bool local) const {
    return local ? unit != 0 : trustedUnit(unit);
  }
  [[nodiscard]] bool reusableInstanceType(const SemanticType &type,
                                          bool local) const;
  [[nodiscard]] bool reusableInstanceKey(const InstanceAnalysisKey &key,
                                         bool local);
  [[nodiscard]] const Stmt *
  instanceDeclarationSyntax(const InstanceAnalysisKey &key) const;
  [[nodiscard]] const ConstructorInfo *
  constructorInfoById(ConstructorId id, bool *generated = nullptr) const;
  [[nodiscard]] bool instanceRangeFree(const SemanticModel &delta,
                                       bool local) const;
  void reserveInstanceRange(const SemanticModel &delta);
  [[nodiscard]] std::optional<SemanticInstanceAnalysis>
  reuseInstance(const InstanceAnalysisKey &key, bool &retryAfterDemand,
                bool privateTier);
  void retainInstance(InstanceAnalysisKey key,
                      SemanticInstanceAnalysis &analysis,
                      const std::unordered_set<FunctionId> &consulted);
  void publishInstanceAnalyses();
  void finishInstanceDiscovery() {
    publishInstanceAnalyses();
    // Release the staging worker after discovery. A retry that evaluates
    // another constant recreates it from the current catalog and flow state.
    stagedWorker = {};
  }

  void finishInstanceResult(const InstanceAnalysisKey &key,
                            SemanticInstanceAnalysis &result);

  template <typename Analyze>
  [[nodiscard]] SemanticInstanceAnalysis
  analyzeReusableInstance(InstanceAnalysisKey key, Analyze analyze) {
    recordInstanceRequest(key, WorkKind::InstanceProviderRequests);
    if (!lateDemandReady || bodyPhaseActive || instanceAnalysisActive ||
        !prepareInstanceReuse()) {
      recordInstanceWork(WorkKind::InstanceUnavailable);
      auto result = withLateDemand(analyze);
      finishInstanceResult(key, result);
      return result;
    }
    // Keep trusted queries in the session tier, so fresh analyses still
    // populate it and later requests exercise its stricter checks.
    const bool privateTier = !reusableInstanceKey(key, buildLocalInstanceReuse);
    if (privateTier && (!localInstances || !reusableInstanceKey(key, true))) {
      recordInstanceWork(WorkKind::InstanceIneligible);
      if (workMetrics != nullptr)
        ++workMetrics->semanticInstanceReuseIneligible;
      SemanticInstanceAnalysis result = withLateDemand(analyze);
      finishInstanceResult(key, result);
      reserveInstanceRange(result.model);
      return result;
    }
    InstanceReuseProbe reuse{key, privateTier};
    std::unordered_set<FunctionId> consulted;
    // The editor's private tier only transfers completed sweep work to
    // HIR. Avoid journaling and retaining one-off application requests.
    journalNextInstance = !privateTier;
    SemanticInstanceAnalysis result =
        withLateDemand(analyze, &consulted, &reuse);
    journalNextInstance = false;
    finishInstanceResult(key, result);
    if (reuse.hit) {
      if (!privateTier && workMetrics != nullptr)
        ++workMetrics->semanticInstanceReuseHits;
      return result;
    }
    if (!privateTier && workMetrics != nullptr)
      ++workMetrics->semanticInstanceReuseMisses;
    reserveInstanceRange(result.model);
    if (!privateTier && lateDemandResultClean)
      retainInstance(std::move(key), result, consulted);
    // Nothing outlives a build-local cache, so its entries serve this
    // analysis's own later requests at once.
    if (buildLocalInstanceReuse)
      publishInstanceAnalyses();
    return result;
  }

  // The next analysis of an instance is one of its default arguments only.
  bool defaultArgumentsOnly = false;
  template <typename Analyze>
  [[nodiscard]] std::optional<SemanticInstanceAnalysis>
  analyzeInstanceDefaults(Analyze analyze) {
    if (!lateDemandReady || bodyPhaseActive || instanceAnalysisActive)
      return std::nullopt;
    auto result = withLateDemand([&] {
      defaultArgumentsOnly = true;
      return analyze();
    });
    reserveInstanceRange(result.model);
    return result;
  }

  [[nodiscard]] FunctionInfo concreteSignature(const FunctionInfo &function);
  [[nodiscard]] std::optional<FunctionInfo> functionInstanceSignature(
      FunctionId functionId,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &functionTypeArguments,
      const std::vector<CompileTimeValue> &functionValueArguments) override;
  [[nodiscard]] SemanticInstanceAnalysis analyzeFunctionInstance(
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

  [[nodiscard]] SemanticInstanceAnalysis analyzeDestructorInstance(
      ClassId classId, const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) override;

  [[nodiscard]] SemanticInstanceAnalysis analyzeClassFieldInitializers(
      ClassId classId, const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) override;

  void visitAccessSpecifierDecl(const AccessSpecifierDecl &) override;

  void visitEnumDecl(const EnumDecl &stmt) override;

  void visitBlockStmt(const BlockStmt &stmt) override;

  void visitClassDecl(const ClassDecl &stmt) override;

  void visitConditionalStmt(const ConditionalStmt &stmt) override;
  void visitConstexprForStmt(const ConstexprForStmt &stmt) override;

  void visitCompileErrorDirective(const CompileErrorDirective &stmt) override;

  void visitStaticAssertDecl(const StaticAssertDecl &stmt) override;

  void visitConstructorDecl(const ConstructorDecl &stmt) override;

  void visitDestructorDecl(const DestructorDecl &stmt) override;

  void visitDoWhileStmt(const DoWhileStmt &stmt) override;

  void visitEmptyStmt(const EmptyStmt &) override;

  void visitExternCDecl(const ExternCDecl &stmt) override;

  void visitExpressionStmt(const ExpressionStmt &stmt) override;

  void visitForStmt(const ForStmt &stmt) override;

  void visitRangeForStmt(const RangeForStmt &stmt) override;
  void analyzeRangeForStatement(const RangeForStmt &stmt);
  void analyzeInitStatement(const StmtPtr &initializer, bool constantBranch);

  void visitFunctionDecl(const FunctionDecl &stmt) override;
  void
  validateCodegenAttributes(const std::vector<FunctionAttribute> &attributes,
                            bool sourceBody, bool lifecycle = false);
  // Trusted-body deferral; see TrustedBodyAnalysis and analyzeDeferredBodies.
  [[nodiscard]] bool deferTrustedBody(const FunctionDecl &stmt) const;
  std::shared_ptr<BlockStmt> reflectedEnumBody(const FunctionDecl &method,
                                               const FunctionInfo &function);
  std::shared_ptr<BlockStmt> payloadEnumEqualBody(const FunctionDecl &function,
                                                  const FunctionInfo &info);
  ApplicationBodyRequest *applicationBodies = nullptr;
  bool analyzeApplicationReturn(const FunctionDecl &stmt);
  void analyzeFunctionBody(const FunctionDecl &stmt,
                           const FunctionInfo *functionInfo,
                           bool declarationErrors,
                           bool constexprDeclarationValid,
                           bool explainMissingReturnAfterBody = false,
                           const BlockStmt *editedBody = nullptr);
  void analyzeDeferredBodies();

  void visitIfStmt(const IfStmt &stmt) override;
  void analyzeIfStatement(const IfStmt &stmt);

  void visitLoopControlStmt(const LoopControlStmt &stmt) override;

  void visitMutableFieldGroupDecl(const MutableFieldGroupDecl &stmt) override;

  void visitNamespaceAliasDecl(const NamespaceAliasDecl &stmt) override;
  void visitUsingDecl(const UsingDecl &stmt) override;

  void visitNamespaceDecl(const NamespaceDecl &stmt) override;

  void visitReturnStmt(const ReturnStmt &stmt) override;

  void visitSwitchStmt(const SwitchStmt &stmt) override;
  void analyzeSwitchStatement(const SwitchStmt &stmt);

  void visitStructuredBindingDecl(const StructuredBindingDecl &stmt) override;

  void visitTypeAliasDecl(const TypeAliasDecl &stmt) override;

  void visitConceptDecl(const ConceptDecl &stmt) override;
  void visitConformanceDecl(const ConformanceDecl &stmt) override;

  void visitVariableDecl(const VariableDecl &stmt) override;

  void visitWhileStmt(const WhileStmt &stmt) override;

  void visitAssignExpr(const Assign &expr) override;

  void visitArrayInitializerExpr(const ArrayInitializer &expr) override;
  void analyzeCollectionInitializer(const ArrayInitializer &expr,
                                    const SemanticType &target);

  void visitBinaryExpr(const Binary &expr) override;

  void visitCallExpr(const Call &expr) override;
  void analyzeEmbedBytes(const Call &call, const Token &keyword);

  [[nodiscard]] static bool
  isCharacterCodeConversion(const SemanticType &source,
                            const SemanticType &target);

  bool analyzeConstantCharacterConversion(const Expr &source,
                                          const ExprPtr &operand,
                                          const SemanticType &valueType,
                                          const SemanticType &targetType);

  void analyzeTypeParameterCall(const Call &expr,
                                const SemanticType &targetType);

  void analyzeAliasConversion(const Call &expr, const SemanticType &targetType,
                              const std::string &aliasName);

  void visitConditionalExpr(const ConditionalExpr &expr) override;

  void visitConversionExpr(const Conversion &expr) override;

  void visitDirectInitializerExpr(const DirectInitializer &expr) override;

  void visitDereferenceSetExpr(const DereferenceSet &expr) override;
  void visitPlaceSetExpr(const PlaceSet &expr) override;

  void visitGetExpr(const Get &expr) override;

  void visitGroupingExpr(const Grouping &expr) override;

  void visitIndexExpr(const Index &expr) override;

  void visitIndexSetExpr(const IndexSet &expr) override;

  void visitLambdaExpr(const Lambda &expr) override;
  void checkLambda(const Lambda &expr, const LambdaInfo *environment,
                   std::shared_ptr<const ExpressionStmt> specialization,
                   std::vector<SemanticType> deductions);
  std::optional<LambdaInfo>
  specializeLambda(const LambdaInfo &environment,
                   const std::vector<SemanticType> &arguments);

  enum class LayoutEvaluationError {
    None,
    UnsupportedType,
    SymbolicType,
    SymbolicExtent,
    ZeroExtent,
    SizeOverflow,
  };

  struct LayoutEvaluation {
    std::uint64_t sizeBytes = 0;
    std::uint32_t abiAlignmentBytes = 0;
    LayoutEvaluationError error = LayoutEvaluationError::None;
    bool nativeRepresentation = false;

    [[nodiscard]] explicit operator bool() const {
      return error == LayoutEvaluationError::None;
    }
  };

  [[nodiscard]] static std::optional<TargetScalarKind>
  layoutScalarKind(const SemanticType &type);

  [[nodiscard]] LayoutEvaluation
  evaluateLayout(const SemanticType &type,
                 std::vector<SemanticType> *completeClasses = nullptr) const;
  [[nodiscard]] bool validateLayoutClassAssertions(
      const std::vector<SemanticType> &completeClasses, const Token &query);
  struct ObjectLayoutContext {
    struct Completed {
      SemanticType type;
      bool storedReference;
      LayoutEvaluation layout;
    };
    std::vector<SemanticType> active;
    std::vector<Completed> completed;
  };
  struct LayoutAssertionWork {
    std::size_t instances = 0;
    std::optional<SemanticDiagnostic> failure;
  };
  [[nodiscard]] LayoutEvaluation
  evaluateObjectLayout(const SemanticType &type, ObjectLayoutContext &context,
                       bool storedReference = false) const;
  [[nodiscard]] LayoutEvaluation
  computeObjectLayout(const SemanticType &type, ObjectLayoutContext &context,
                      bool storedReference) const;

  [[nodiscard]] static const Token &
  lastArrayExtentToken(const ArrayExtentExpr &extent);

  [[nodiscard]] static SourceSpan typeNameSpan(const TypeRef &type);

  [[nodiscard]] const Token *
  directLayoutExtentErrorToken(const TypeRef &type,
                               LayoutEvaluationError error) const;

  [[nodiscard]] SourceSpan
  layoutDiagnosticSpan(const TypeRef &type, LayoutEvaluationError error) const;

  void visitLayoutQueryExpr(const LayoutQuery &expr) override;
  void visitMemberRequirementExpr(const MemberRequirement &expr) override;
  void visitConceptTestExpr(const ConceptTest &expr) override;
  [[nodiscard]] std::vector<AppliedConceptRequirement>
  conceptConditionRequirements(const Expr &expr) const;

  void visitLiteralExpr(const LiteralExpr &expr) override;

  void visitLogicalExpr(const Logical &expr) override;

  void visitPackFoldExpr(const PackFold &expr) override;

  void visitPackExpansionExpr(const PackExpansion &expr) override;

  void visitPostfixExpr(const Postfix &expr) override;

  void visitQualifiedNameExpr(const QualifiedName &expr) override;

  void visitThisExpr(const This &expr) override;

  void visitSetExpr(const Set &expr) override;

  void visitUnaryExpr(const Unary &expr) override;

  void visitVariableExpr(const Variable &expr) override;

private:
  using ValueState = OwnershipStateSet;

  [[nodiscard]] static std::optional<OverloadedOperator>
  binaryOperator(TokenKind kind);

  [[nodiscard]] static std::optional<OverloadedOperator>
  compoundOperator(TokenKind kind);

  [[nodiscard]] static std::optional<OverloadedOperator>
  unaryValueOperator(TokenKind kind);

  [[nodiscard]] static bool isCompoundOperator(OverloadedOperator kind);

  [[nodiscard]] static bool
  isArithmeticOrBitwiseValueOperator(OverloadedOperator kind);

  struct ProjectedValueState {
    std::vector<PlaceProjection> projections;
    ValueState state = ValueState::Available;
    // Diagnostic provenance only; never participates in ownership decisions.
    SemanticMoveOrigins moveOrigins;
  };

  // The catalog owns exactly one declaration record for each source callable.
  // Registration completes these records before the catalog is sealed; body
  // analysis publishes and queries them but never mutates them.
  struct CallableDeclaration {
    FunctionId id = 0;
    SourceUnitId sourceUnit = 0;
    const FunctionDecl *syntax = nullptr;
    const FunctionDecl *definition = nullptr;
    std::string qualifiedName;
    std::vector<std::string> namespaceScope;
    SemanticType returnType = SemanticType::Unknown;
    std::vector<SemanticType> parameterTypes;
    std::size_t requiredParameterCount = 0;
    std::vector<std::size_t> defaultArgumentEffectOwners;
    std::vector<GenericParameterInfo> genericParameters;
    std::vector<AppliedConceptRequirement> requirements;
    bool parameterPack = false;
    ClassId ownerClass = 0;
    bool entryPoint = false;
    ProgramEntryKind entryKind = ProgramEntryKind::None;
    FunctionId entryArgumentAppendFunction = 0;
    bool staticMember = false;
    bool internalLinkage = false;
    bool constexprFunction = false;
    bool requiresUnsafe = false;
    bool neverReturns = false;
    bool tracksCaller = false;
    FunctionCodegenAttributes codegenAttributes;
    bool discardableResult = false;
    bool macroExpansion = false;
    bool threadConfinedCallback = false;
    bool testFunction = false;
    bool asyncCompletion = false;
    // `std::async::run` of the standard scheduler unit.
    bool asyncRun = false;
    CThreadRuntimeOperation cThreadOperation = CThreadRuntimeOperation::None;
    ProcessMemoryRuntimeOperation processMemoryOperation =
        ProcessMemoryRuntimeOperation::None;
    LanguageLinkage linkage = LanguageLinkage::Gti;
    std::string externalSymbol;
    std::optional<std::size_t> cArrayCountParameter;
    bool virtualMethod = false;
    bool pureVirtual = false;
    bool overrideMethod = false;
    IntrinsicKind intrinsic = IntrinsicKind::None;
    BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
    std::size_t returnBorrowParameter = 0;
    AccessMode returnBorrowAccess = AccessMode::ReadOnly;
    std::vector<std::size_t> returnBorrowParameters;
    std::vector<BorrowedFieldOrigin> returnBorrowFields;
    std::optional<BorrowOriginPlace> returnBorrowPlace;
    std::optional<OwnerlessTextField> returnedTextReference;
    std::vector<FunctionId> virtualRoots;
    bool compilerPrivate = false;
  };

  // Resolution may copy this bounded view to substitute types and adjust the
  // receiver/access/dispatch context. Declaration identity and source policy
  // stay in the catalog-owned record referenced by `declarationRecord`.
  struct CallableCandidate {
    const CallableDeclaration *declarationRecord = nullptr;
    FunctionId id = 0;
    const FunctionDecl *declaration = nullptr;
    SemanticType returnType = SemanticType::Unknown;
    std::vector<SemanticType> parameterTypes;
    std::size_t requiredParameterCount = 0;
    std::vector<AppliedConceptRequirement> requirements;
    bool parameterPack = false;
    ClassId ownerClass = 0;
    ReceiverMutability receiverMutability = ReceiverMutability::ReadOnly;
    AccessModifier access = AccessModifier::Public;
    bool staticMember = false;
    bool virtualMethod = false;
    bool pureVirtual = false;
    bool overrideMethod = false;
    BorrowOriginKind returnBorrowOrigin = BorrowOriginKind::None;
    std::size_t returnBorrowParameter = 0;
    AccessMode returnBorrowAccess = AccessMode::ReadOnly;
    std::vector<std::size_t> returnBorrowParameters;
    std::vector<BorrowedFieldOrigin> returnBorrowFields;
    std::optional<BorrowOriginPlace> returnBorrowPlace;
    std::optional<OwnerlessTextField> returnedTextReference;
    std::vector<FunctionId> virtualRoots;
    SemanticType dispatchOwner = SemanticType::Unknown;
    bool compilerPrivate = false;
    // Only provisional open-body candidates lack a declaration record.
    bool requiresUnsafeFact = false;

    [[nodiscard]] const CallableDeclaration &record() const {
      assert(declarationRecord != nullptr);
      return *declarationRecord;
    }
    [[nodiscard]] const FunctionDecl *bodyDeclaration() const {
      return declarationRecord != nullptr &&
                     declarationRecord->definition != nullptr
                 ? declarationRecord->definition
                 : declaration;
    }
  };

  void bindOutOfClassDefinitions(const StmtList &statements,
                                 std::vector<std::string> scope);

  [[nodiscard]] static std::size_t
  requiredParameterCount(std::span<const Parameter> parameters);

  [[nodiscard]] static std::vector<const Expr *>
  omittedDefaultArguments(std::span<const Parameter> parameters,
                          std::size_t suppliedArguments);

  [[nodiscard]] std::vector<std::size_t>
  allocateDefaultArgumentEffectOwners(std::span<const Parameter> parameters);

  enum class DefaultArgumentOwnerKind {
    Function,
    Constructor,
  };

  void recordDefaultArgumentDependencies(std::span<const Expr *const> defaults);

  // An instance leaves the cycles of field defaults to the program's own pass:
  // constant evaluation reports a cycle that it ran into by itself.
  void validateDefaultArgumentCycles(bool reportFieldDefaults = true);

  void analyzeParameterDefaults(std::span<const Parameter> parameters,
                                std::span<const SemanticType> parameterTypes,
                                std::span<const std::size_t> effectOwners,
                                DefaultArgumentOwnerKind ownerKind,
                                bool defaultsPermitted,
                                std::string_view unsupportedContext,
                                bool hasParameterPack,
                                bool validateDeclarationRules);

  struct FunctionReturnBorrowSummary {
    BorrowOriginKind origin = BorrowOriginKind::None;
    std::size_t parameter = 0;
    AccessMode access = AccessMode::ReadOnly;
    std::vector<std::size_t> parameters;
    std::vector<BorrowedFieldOrigin> fields;
    std::optional<BorrowOriginPlace> place;
    std::size_t eligibleParameters = 0;
    bool hasMutableCandidate = false;
  };

  [[nodiscard]] std::optional<OwnedPointeeProjection>
  ownedPointeeReturnProjection(const FunctionInfo &function);

  struct AnalyzedCallArgument {
    SemanticType type = SemanticType::Unknown;
    const ExprPtr *expression = nullptr;
    bool forwardedPackElement = false;
    bool deferred = false;
    // The exact element identity of a flattened concrete pack argument.
    // A type alone cannot recover origins when repeated element types occur.
    std::vector<std::size_t> packPath;
  };

  struct ContextualCallArguments {
    std::vector<SemanticType> types;
    std::vector<bool> deferred;

    [[nodiscard]] bool hasDeferred() const {
      return std::any_of(deferred.begin(), deferred.end(),
                         [](bool value) { return value; });
    }
  };

  using ConstraintFailure = SemanticConstraintFailure;

  struct ExpandedStructuralRequirement {
    StructuralConstraintKind kind = StructuralConstraintKind::None;
    std::vector<SemanticType> arguments;
    const ConceptApplication *application = nullptr;
    std::string memberName;
    bool mutableReceiver = false;
    bool requiresUnsafe = false;
    // Present only for a moved receiver. Each operand retains whether the
    // requirement explicitly moved it, including an empty list for f().
    std::optional<std::vector<bool>> consumingOperands;
    // Index in arguments: receiver=0, result=1 (never an origin), operands>=2.
    std::optional<std::size_t> borrowSource;
    // Free calls retain their declaration-site query and lookup scope. Their
    // arguments are the read-only parameter types followed by the result.
    const MemberRequirement *freeCallQuery = nullptr;
    std::vector<std::string> freeCallScope;
  };

  struct ContextualCallableResult {
    const Call *call = nullptr;
    SemanticType type = SemanticType::Unknown;
    bool inferResultFromInstantiation = false;
    // The call is the operand of `await`; `type` is then its task type.
    bool awaited = false;
  };

  // How one expression's result is used, for choosing between otherwise exact
  // read-only and mutable-receiver overloads of an accessor. Steps are the
  // projections applied to the result, innermost first; `top` is the access
  // the outermost use needs. Unknown keeps the mutable-receiver preference.
  enum class ResultUseAccess { Unknown, ReadOnly, Mutable };
  struct ResultUseStep {
    enum class Kind { Field, Member, Operator, Bind };
    Kind kind = Kind::Field;
    std::string name;
    OverloadedOperator operation = OverloadedOperator::Subscript;
    // Bind: the declared types the value may initialize, such as each
    // candidate's parameter at the argument's position.
    std::vector<SemanticType> targets;
  };
  struct ResultUse {
    const Expr *expression = nullptr;
    std::vector<ResultUseStep> steps;
    ResultUseAccess top = ResultUseAccess::Unknown;
    // Keyed by a call to its `p->member` callee: the steps already begin
    // with that member, applied to the `operator->` step's referent.
    bool arrowCallee = false;
  };

  struct RetainedDependencySource {
    BindingDependencyRef summary;
    const Variable *carrier = nullptr;
    bool transfer = false;
    std::optional<SemanticLoanDependency> dependency;
  };

  enum class StoredCarrierReturnProvenance {
    None,
    CarrierValue,
    CarrierShellProjection,
    ExternalReferent,
    ExternalReferentProjection,
  };

  struct LoanFlowLoop {
    // Writable bindings whose complete borrow dependency set this loop's entry
    // dropped. Diagnostic provenance only; never an ownership fact.
    std::vector<SymbolId> droppedBorrowSets;
  };

  // Text a lambda capture provided has an owner the compiler cannot name: it
  // may be used locally, but no return or store may let it escape. A local
  // view that is ever given such text holds it for its whole scope, as MIR,
  // which sees every write of a local, does: an escape it took while it
  // still held ownerless text is rejected once the body is complete.
  enum class LocalTextEscapeKind { Storage, Return, LambdaReturn, Argument };
  struct LocalTextEscape {
    // The local view that escapes, or 0 for a capture's text itself.
    SymbolId local = 0;
    const Expr *value = nullptr;
    LocalTextEscapeKind kind = LocalTextEscapeKind::Storage;
    std::string destination;
  };
  // Body-local flow facts that are not loans: they gate return-path and
  // captured-text diagnostics and outlive the semantic loan flow. Every site
  // that saves, resets or restores `loanFlow` does the same to `bodyFlow`.
  struct BodyFlowState {
    // Local views given text a lambda capture provided, local views each
    // copies into, and escapes of such text or of local views that held
    // ownerless text when checked (`finalizeCapturedText`).
    std::unordered_set<SymbolId> capturedTextLocals;
    std::vector<std::pair<SymbolId, SymbolId>> localTextFlows;
    std::vector<LocalTextEscape> localTextEscapes;
    // A symbolic constexpr branch has unknown control/ownership effects.
    // Name/type checking continues, but this body's flow is not a proof until
    // concrete instance analysis selects every branch and reruns the checks.
    bool deferredGenericFlow = false;
    // A synthetic early return needs its own complete result evidence;
    // explicit ReturnStmt facts alone cannot describe the callable's result.
    bool unknownImplicitResultReturn = false;
    // The complete result sets of synthetic early returns that have that
    // evidence, in addition to the body's explicit ReturnStmt facts.
    std::vector<SemanticBorrowDependencySet> implicitResultReturns;
  };
  struct LoanFlowState {
    bool finalized = false;
    // Closures over a dynamic view, and local views given a call result
    // returning such a capture's text, with the dynamic views each carries
    // (L-OWN-02).
    std::unordered_map<SymbolId, std::vector<SymbolId>> capturedTextCarriers;
    std::size_t rawConditionalExpressionDepth = 0;
    // Conditional and switch arms the analysis is currently inside.
    std::size_t conditionalArmDepth = 0;
    // Names this body in the binding dependencies it forms. A saved and
    // restored state remains the same body.
    std::size_t body = nextLoanFlowBody();
    std::vector<LoanFlowLoop> loops;
    std::vector<std::size_t> activeLoops;
    std::size_t nextRegion = 1;
    std::size_t currentRegion = 0;
    std::size_t currentOrder = 0;
    const Stmt *currentStatement = nullptr;
  };

  // Address provenance is not a loan: copying it neither retains the source
  // nor prevents movement. It only preserves facts needed at an unsafe use.
  struct RawPointerOrigin {
    PlaceKey place;
    SourceSpan addressSite;
    BindingDependencyRef throughDependency;
    bool invalidated = false;
    // Symbolic input pointee, not the address of the parameter's stack slot.
    bool parameterPointee = false;
    // Ephemeral loop transfer variable; place names a pointer, not a pointee.
    std::size_t loopInput = 0;
    bool expired = false;
    // An unresolved source result is not a foreign address. It may be copied
    // inertly, but memory access requires a completed provenance query.
    std::size_t sourceResultQuery = 0;
    std::vector<PlaceKey> lifetimeInvalidations;
    // A type-only origin has no place and grants no lifetime/access proof.
    SemanticType pointeeType = SemanticType::Unknown;
    // A may-origin survives a choice or conservative source summary; even a
    // singleton then does not prove that this storage is selected at the use.
    bool possible = false;
    friend bool operator==(const RawPointerOrigin &,
                           const RawPointerOrigin &) = default;
  };

  struct ProjectedRawPointerOrigins {
    std::vector<PlaceProjection> projections;
    std::vector<RawPointerOrigin> origins;
    friend bool operator==(const ProjectedRawPointerOrigins &,
                           const ProjectedRawPointerOrigins &) = default;
  };

  struct RawResultOrigin {
    RawPointerOrigin origin;
    std::optional<std::size_t> parameter;
    bool receiver = false;
    bool pointerInput = false;
    bool globalInput = false;
  };

  struct RawResultField {
    std::vector<PlaceProjection> projections;
    std::vector<RawResultOrigin> origins;
  };

  struct RawResultWrite {
    RawResultOrigin destination;
    std::vector<RawResultField> fields;
    bool strong = false;
  };

  struct RawResultAccess {
    std::vector<RawResultField> fields;
    AccessMode access = AccessMode::ReadOnly;
    bool checksLoans = true;
    SourceSpan site;
  };

  // Identifies one raw-pointer-bearing global or static field independently
  // of which analyzer snapshot holds its flow symbol.
  struct RawStorageInputKey {
    int space = 0;
    SourceUnitId unit = 0;
    std::string name;
    const VariableDecl *staticField = nullptr;
    friend auto operator<=>(const RawStorageInputKey &,
                            const RawStorageInputKey &) = default;
  };

  struct RawResultQuery {
    FunctionId function = 0;
    ConstructorId constructor = 0;
    ClassId defaultOwner = 0;
    std::vector<SemanticType> ownerTypes;
    std::vector<CompileTimeValue> ownerValues;
    std::vector<SemanticType> types;
    std::vector<CompileTimeValue> values;
    std::vector<RawResultField> fields;
    std::vector<RawResultWrite> writes;
    std::vector<RawResultAccess> accesses;
    bool linearWrites = false;
    bool writesComplete = true;
    bool accessesComplete = true;
    std::size_t identity = 0;
    // A top-level outcome has its own budget and is reused by later root
    // demands. A nested result is reused outside its family only under the
    // conditions in reuseRawResult.
    bool topLevel = false;
    bool complete = false;
    bool valid = false;
    // Cut short by the family's entry or depth budget; its facts are not a
    // summary of the body and depend on where in the family it was demanded.
    bool truncated = false;
    // This result observed state outside its key: a family cycle member
    // still in progress, a truncated entry, another dependent result, a
    // change of the raw-global answer, or the request's growing set of
    // available constexpr definitions. An independent nested result is a
    // function of its key and recorded inputs alone, and is reusable.
    bool familyDependent = false;
    // What a fresh analysis of this demand would spend of the family budgets:
    // an upper bound on the entries it would add (its own and every callee's,
    // counting reused callees by their own cost) and the query depth it would
    // reach below its own level. A reused result is only exact where a fresh
    // analysis would also finish inside both budgets.
    std::size_t cost = 0;
    std::size_t height = 0;
    // Charge counter when this query began; entries charged after it belong
    // to its own analysis and are already part of its cost.
    std::size_t chargedAt = 0;
    // Raw program storage the analysis described as symbolic inputs, and the
    // shared request's raw-global answer it ran under. Neither may differ
    // when the result is reused.
    std::vector<RawStorageInputKey> storageInputs;
    bool rawGlobals = false;
    // The program-level declarations the analysis could see; see
    // rawDeclarationView.
    std::vector<std::size_t> declarationView;
    // Sorted rawCallableKey of this query and of every query its analysis
    // demanded, transitively, however each demand was answered.
    std::vector<std::uint64_t> reached;
    std::optional<Diagnostic> failure;
  };

  struct SemanticCatalog;

  struct ValueFlowState;
  struct RawResultQueryState {
    // Interned diagnostic records only. Keeping evidence is independent of
    // admitting a complete root result to the bounded reuse cache.
    std::vector<std::shared_ptr<RawResultQuery>> entries;
    std::vector<std::shared_ptr<RawResultQuery>> cachedRoots;
    std::vector<std::shared_ptr<RawResultQuery>> familyEntries;
    // Completed nested results that did not depend on their family, reusable
    // by any later demand at any depth. Without this, every root re-analyses
    // the same shared callee graph up to the family budget.
    std::vector<std::shared_ptr<RawResultQuery>> independentEntries;
    std::size_t nextIdentity = 1;
    std::size_t depth = 0;
    // Monotonic charge counter: one per entry added to a family, plus a
    // reused result's cost. The difference across a query is its cost.
    std::size_t charged = 0;
    // Deepest query level reached, or that a reused result implies, since the
    // innermost running query began.
    std::size_t deepest = 0;
    // chargedAt of the innermost running query.
    std::size_t runningSince = 0;
    // The callables each running query has demanded so far, innermost last.
    std::vector<std::vector<std::uint64_t>> reaching;
    // Charge counter when a running query last reused each result. Kept here,
    // not in the shared result, so a speculative fork's charges stay its own.
    std::unordered_map<const RawResultQuery *, std::size_t> reusedAt;
    std::optional<bool> hasRawGlobals;
    // Sealed catalog snapshots released by completed query workers. The
    // request catalog is sealed and asserted unchanged across every instance
    // analysis, so each snapshot has the same content; a later worker takes a
    // released one instead of re-registering every callable declaration.
    std::vector<SemanticCatalog> idleCatalogs;
    // Model storage released by completed query workers. A worker
    // copy-assigns the caller's current model into one, so its content is
    // exactly a fresh copy; reusing the storage avoids rebuilding and freeing
    // it per query. Value-flow namespace indexes are shared instead.
    std::vector<SemanticModel> idleModels;
    // Facts derived from a namespace index's storage while query workers
    // share it unchanged (DeclarationIndex::sharedVersion), so that each
    // worker need not rescan every index of the visible program. A top-level
    // query's end returns all storage to its only holder; the facts are then
    // discarded.
    struct SharedBindingFacts {
      std::optional<std::size_t> unknownTypes;
      // Globals and static fields, in index order.
      std::optional<std::vector<const void *>> programStorage;
      bool rawPointerStorage = false;
      // The sealed callable registry no symbol needs rebinding against.
      std::shared_ptr<const void> rebound;
    };
    std::unordered_map<std::uint64_t, SharedBindingFacts> sharedBindingFacts;
  };

  struct CompleteReturnQuery {
    std::optional<FunctionBorrowDependencySummary> result;
  };
  struct CompleteReturnQueryState {
    std::unordered_map<InstanceAnalysisKey,
                       std::shared_ptr<const CompleteReturnQuery>,
                       InstanceAnalysisKeyHash>
        entries;
    std::unordered_set<InstanceAnalysisKey, InstanceAnalysisKeyHash> discovered;
    std::size_t depth = 0;
    // Retention is independent of the compilation resource policy: completed
    // entries can be discarded and recomputed without changing acceptance.
    // Keep common concrete borrow summaries resident across a large source
    // unit's call graph without retaining any instance's semantic delta.
    static constexpr std::size_t maximumRetainedResults = 512;
    std::deque<InstanceAnalysisKey> completed;
    std::vector<SemanticCatalog> idleCatalogs;

    // A probe inherits the active cycle markers (null entries), completed
    // immutable answers and work already charged. Its inserts, evictions
    // and idle workers remain private.
    [[nodiscard]] std::shared_ptr<CompleteReturnQueryState> fork() const;
  };

  struct Symbol {
    SemanticType type = SemanticType::Unknown;
    SemanticRecoveryIdentity recoveryCause;
    std::optional<ConstantValue> constant;
    SourceUnitId sourceUnit = 0;
    bool assignable = false;
    ValueState valueState = ValueState::Available;
    // Diagnostic provenance only; never participates in ownership decisions.
    SemanticMoveOrigins moveOrigins;
    std::vector<RawPointerOrigin> rawPointerOrigins;
    std::vector<ProjectedRawPointerOrigins> rawPointerFields;
    SemanticOverloadSet<CallableCandidate> overloads;
    ClassId ownerClass = 0;
    Token declaration;
    const VariableDecl *variableDeclaration = nullptr;
    const Parameter *parameterDeclaration = nullptr;
    // Exact executable region that creates a lexical automatic binding.
    // Independent persistent initializers may use their own locals, never
    // surrounding automatic storage or a different initializer's locals.
    ProgramEffectOwner declarationEffectOwner;
    // Lexical order of a namespace global's declaration statement; 0 for
    // every other symbol. See symbolVisibleNow.
    std::size_t declarationOrder = 0;
    BindingDependencyRef retainedDependency;
    // A concrete parameter pack's elements cannot be named by source: each
    // element with stored references keeps its own entry dependency here,
    // indexed by element.
    std::vector<BindingDependencyRef> packElementDependencies;
    // This binding holds a borrowed dependency (a reference's referent or a
    // borrowed-state value's owner), whatever loan records that dependency.
    bool retainsDependency = false;
    // This local text view holds an owner's text, though MIR alone records its
    // loan: a view made through a mutable reference. A call that relays it
    // yields that owner's text.
    bool viewsOwnerText = false;
    // This reference binding designates a reference stored in an enum
    // payload, selected by a switch pattern or reborrowed at that same
    // referent. A binding fact, independent of any loan record.
    bool selectedReference = false;
    // The payload stores a read-only reference, and no other alternative of its
    // enum borrows anything, so the enum's one lifetime is this reference's.
    bool selectedOnlySharedReference = false;
    // Conditional dependency facts follow value flow. Existing valueState and
    // loan flow remain the authority for availability and liveness.
    std::optional<SemanticBorrowDependencySet> completeBorrowSet;
    bool lambdaCapture = false;
    // This text binding holds ownerless text wherever it is read: an
    // immutable local whose initializer is ownerless text, or a copy or move
    // capture of such a binding (L-OWN-02).
    bool ownerlessText = false;
    SemanticBindingKind bindingKind = SemanticBindingKind::None;
    std::string qualifiedName;
    bool staticMember = false;
    bool internalLinkage = false;
    SymbolId toolingSymbol = 0;
    AccessModifier access = AccessModifier::Public;
    std::vector<ProjectedValueState> projectedValueStates;
    bool compilerPrivate = false;
  };

  struct SemanticPlace {
    Symbol *root = nullptr;
    SymbolId rootIdentity = 0;
    std::vector<PlaceProjection> projections;
    bool receiver = false;
  };

  struct RawProgramStorageState {
    Symbol *symbol = nullptr;
    enum class Namespace {
      Global,
      Internal,
      Visible,
      StaticField
    } space = Namespace::Global;
    SourceUnitId unit = 0;
    std::string name;
    std::vector<RawPointerOrigin> origins;
    std::vector<ProjectedRawPointerOrigins> fields;
    const VariableDecl *staticField = nullptr;
  };

  struct OperatorReceiverState {
    SemanticPlace place;
    bool mutableReceiver = false;
    std::optional<ExpressionInfo> info;
  };

  // One resolved source invocation, independent of its surface syntax. Operator
  // resolution supplies this while synthetic receiver places are still alive.
  struct RawInvocation {
    ResolvedCallInfo resolved;
    std::span<const ExprPtr> arguments;
    const Expr *receiver = nullptr;
    std::optional<SemanticPlace> receiverPlace;
    SemanticType receiverType = SemanticType::Unknown;
    Token site;
  };

  struct ResolvedFieldUse {
    const Token *use = nullptr;
    const Symbol *symbol = nullptr;
  };

  struct UsingBinding {
    const UsingDecl *declaration = nullptr;
    std::string targetNamespace;
    std::vector<std::string> declarationScope;
  };

  struct ScopeIdentity {};
  struct Scope : std::unordered_map<std::string, Symbol> {
    // Value state so existing scope snapshots and transactions retain exact
    // descriptive identity without another owner registry or semantic IDs.
    std::optional<std::size_t> sourceDebugBody;
    const void *sourceDebugOwner = nullptr;
    SourceScopeId sourceDebugScope = 0;
    std::size_t sourceDebugNextChild = 0;
    // Only isolated query frames need an identity. Ordinary lexical frames
    // remain allocation-free; snapshots retain the same lexical identity.
    std::shared_ptr<const ScopeIdentity> identity;
    // A lambda frame can carry multiple enclosing lexical using scopes
    // without exposing those scopes' automatic variables to its body.
    std::vector<std::vector<UsingBinding>> usingScopes;
  };
  using ScopeStack = std::vector<Scope>;

  // An initializer is a source region, not a new semantic lookup scope.
  struct SourceDebugRegionGuard {
    Impl &visitor;
    std::size_t scopeIndex = 0;
    bool active = false;
    std::optional<std::size_t> body;
    const void *owner = nullptr;
    SourceScopeId scope = 0;
    std::size_t nextChild = 0;

    SourceDebugRegionGuard(Impl &visitor, const VariableDecl &declaration);
    ~SourceDebugRegionGuard();
  };

  enum class ValueControlFlowKind {
    Loop,
    Switch,
  };

  struct ValueControlFlowContext {
    ValueControlFlowKind kind = ValueControlFlowKind::Loop;
    const Stmt *statement = nullptr;
    std::vector<ScopeStack> breakStates;
    std::vector<ScopeStack> continueStates;
  };

  struct RawPointerLoopUse {
    std::vector<RawPointerOrigin> origins;
    std::vector<Diagnostic> diagnostics;
    std::size_t pendingLoops = 0;
  };

  struct RawPointerLoop {
    struct Write {
      RawPointerOrigin destination;
      std::vector<PlaceProjection> projections;
      std::vector<ProjectedRawPointerOrigins> fields;
    };
    struct Access {
      std::vector<RawPointerOrigin> origins;
      Token site;
      std::shared_ptr<RawPointerLoopUse> deferred;
      // A type-only use is inert: check contradictions, not pointee lifetime.
      SemanticType expectedPointee = SemanticType::Unknown;
      std::optional<AccessMode> memoryAccess;
    };
    std::size_t identity = 0;
    std::vector<Access> accesses;
    std::vector<Write> writes;
  };

  struct MemberInfo {
    Symbol symbol;
    AccessModifier access = AccessModifier::Private;
  };

  struct MemberTypeAliasInfo {
    TypeAliasId id = 0;
    const TypeAliasDecl *declaration = nullptr;
    SemanticType type = SemanticType::Unknown;
    std::string qualifiedName;
    ClassId ownerClass = 0;
    AccessModifier access = AccessModifier::Private;
    bool compilerPrivate = false;
  };

  struct FieldInfo {
    const VariableDecl *declaration = nullptr;
    // Registration precedes evaluation of some constexpr array bounds.
    // Structural traits depend on the element, even before the layout is known.
    std::shared_ptr<const SemanticType> deferredArrayElement;

    [[nodiscard]] const SemanticType &
    typeForTraits(const SemanticType &declared) const {
      return deferredArrayElement ? *deferredArrayElement : declared;
    }
  };

  // `@compiler_type` bindings of classes in the trusted std/meta unit.
  // MetaList, MetaField and MetaType are ordinary classes the compiler must
  // be able to name; MetaFieldList and MetaFieldType are computed types whose
  // concrete instances canonicalization rewrites.
  enum class CompilerTypeKind {
    None,
    MetaList,
    MetaField,
    MetaType,
    MetaFieldList,
    MetaFieldType,
    MetaFieldAttributes,
    MetaTypeAttributes,
    MetaEnumerator,
    MetaPayloadField,
    MetaEnumeratorList,
    MetaPayloadList,
    MetaPayloadType,
    MetaBaseList,
    MetaArgumentList,
    MetaMethod,
    MetaParameter,
    MetaConstructor,
    MetaConstructorParameter,
    MetaMethodList,
    MetaOperatorList,
    MetaLookupMethodList,
    MetaLookupOperatorList,
    MetaParameterList,
    MetaParameterType,
    MetaReturnType,
    MetaCallableReturnType,
    MetaCallableSignature,
    MetaConstructorList,
    MetaConstructorParameterList,
    MetaConstructorParameterType,
    // `list<First, Rest...>` -> First / `list<Rest...>`.
    MetaListFirst,
    MetaListRest,
    SyntaxTokens,
    SyntaxExpression,
    SyntaxSpan,
    SyntaxBinding,
    SyntaxDecodedString,
    SyntaxSource,
    MacroPackage,
    MacroFile,
  };

  static constexpr ComputedTypeProjectionKind
  callableProjection(CompilerTypeKind kind) {
    if (kind == CompilerTypeKind::MetaCallableReturnType)
      return ComputedTypeProjectionKind::CallableReturn;
    if (kind == CompilerTypeKind::MetaCallableSignature)
      return ComputedTypeProjectionKind::CallableSignature;
    return ComputedTypeProjectionKind::None;
  }

  struct ClassInfo {
    enum class DefaultsState { Unresolved, Resolving, Resolved, Invalid };
    ClassId id = 0;
    SourceUnitId sourceUnit = 0;
    const ClassDecl *declaration = nullptr;
    Token name;
    ClassKind kind = ClassKind::Class;
    std::vector<std::string> namespaceScope;
    ClassId enclosingClass = 0;
    AccessModifier enclosingAccess = AccessModifier::Public;
    std::unordered_map<std::string, ClassId> nestedTypes;
    ClassId exactSpecializationPrimary = 0;
    bool hasExactSpecializations = false;
    // Disjoint source definitions share a lookup name, not a
    // concrete class identity. The first registered definition owns the list.
    ClassId definitionFamilyPrimary = 0;
    std::vector<ClassId> definitionFamilyMembers;
    std::vector<SemanticType> exactTypeArguments;
    std::vector<CompileTimeValue> exactValueArguments;
    std::vector<GenericParameterInfo> genericParameters;
    DefaultsState defaultsState = DefaultsState::Unresolved;
    std::vector<SemanticType> genericArgumentPatterns;
    bool argumentPatternsResolving = false;
    bool argumentPatternsResolved = false;
    std::unordered_map<std::string, MemberInfo> members;
    std::unordered_map<std::string, MemberTypeAliasInfo> typeAliases;
    std::vector<FieldInfo> fields;
    std::vector<FieldInfo> staticFields;
    std::vector<ConstructorInfo> constructors;
    std::optional<ConstructorInfo> designatedConstructor;
    // The same generated constructor with its parameters in reverse field
    // order; std::meta::construct selects it because a GTI call can only
    // extend a parameter pack at its front.
    std::optional<ConstructorInfo> reversedDesignatedConstructor;
    std::optional<ConstructorInfo> copyConstructor;
    std::optional<ConstructorInfo> moveConstructor;
    std::optional<DestructorInfo> destructor;
    std::optional<StoredReferenceInfo> storedReference;
    std::vector<ClassBaseTypeInfo> bases;
    bool abstract = false;
    bool polymorphic = false;
    bool cAbiRecord = false;
    std::optional<Token> cAbiAttribute;
    bool cOpaqueHandle = false;
    std::optional<Token> cOpaqueAttribute;
    // `[[attribute]]`: a struct whose constant instances annotate
    // declarations; `[[reflect_private]]`: reflected access reaches private
    // fields from anywhere.
    bool attributeType = false;
    std::optional<Token> attributeAttribute;
    bool reflectPrivate = false;
    std::optional<Token> reflectPrivateAttribute;
    std::optional<CAbiRecordLayout> cAbiLayout;
    std::optional<UnionLayout> unionLayout;
    ConcurrencyCapabilityPolicy transferPolicy =
        ConcurrencyCapabilityPolicy::Structural;
    ConcurrencyCapabilityPolicy sharePolicy =
        ConcurrencyCapabilityPolicy::Structural;
    std::optional<Token> transferPolicySource;
    std::optional<Token> sharePolicySource;
    std::optional<CapabilityCondition> transferCondition;
    std::optional<CapabilityCondition> shareCondition;
    bool unsafeOwned = false;
    // `[[not_across_await]]`: values may not be live across a suspension.
    bool notAcrossAwait = false;
    // `[[releases_memory_only]]`: beyond releasing memory, the destructor only
    // destroys values of the class's type arguments.
    bool releasesMemoryOnly = false;
    bool unsafeDisjoint = false;
    // `[[unsafe_drop_unobserved]]`: the source destructor destroys what the
    // object holds without reading a borrowed value in it.
    bool unobservedDrop = false;
    bool compilerPrivate = false;
    CompilerCapabilityTypeKind compilerCapability =
        CompilerCapabilityTypeKind::None;
    NativeCScalarKind nativeCScalar = NativeCScalarKind::None;
    CompilerTypeKind compilerType = CompilerTypeKind::None;

    [[nodiscard]] bool requiresConcurrentProfile() const {
      return compilerCapability == CompilerCapabilityTypeKind::ThreadHandle ||
             compilerCapability == CompilerCapabilityTypeKind::MutexStorage ||
             compilerCapability == CompilerCapabilityTypeKind::MutexLockToken;
    }
  };

  struct ExactClassSpecialization {
    ClassId primary = 0;
    ClassId specialization = 0;
    std::vector<SemanticType> typeArguments;
    std::vector<CompileTimeValue> valueArguments;
  };

  struct CapabilityPolicyRegistration {
    std::optional<Token> unsafeOwnedSource;
    std::optional<Token> notAcrossAwaitSource;
    std::optional<Token> releasesMemoryOnlySource;
    std::optional<Token> unsafeDisjointSource;
    std::optional<Token> unobservedDropSource;
    ConcurrencyCapabilityPolicy transfer =
        ConcurrencyCapabilityPolicy::Structural;
    ConcurrencyCapabilityPolicy share = ConcurrencyCapabilityPolicy::Structural;
    std::optional<Token> transferSource;
    std::optional<Token> shareSource;
    std::optional<CapabilityCondition> transferCondition;
    std::optional<CapabilityCondition> shareCondition;
    bool cAbiRecord = false;
    std::optional<Token> cAbiSource;
    bool cOpaqueHandle = false;
    std::optional<Token> cOpaqueSource;
    bool attributeType = false;
    std::optional<Token> attributeSource;
    bool reflectPrivate = false;
    std::optional<Token> reflectPrivateSource;
  };

  struct ShareCapabilityDenial {
    const Token *source = nullptr;
    std::string message;
  };

  struct TransferCapabilityDenial {
    const Token *source = nullptr;
    std::string message;
  };

  struct EnumeratorRecord {
    const EnumeratorDecl *declaration = nullptr;
    EnumConstant value;
    std::size_t variantIndex = 0;
    std::vector<SemanticType> payloadTypes;
    std::vector<SymbolId> payloadSymbols;
    Symbol symbol;
  };

  struct EnumInfo {
    enum class DefaultsState { Unresolved, Resolving, Resolved, Invalid };
    EnumId id = 0;
    SourceUnitId sourceUnit = 0;
    const EnumDecl *declaration = nullptr;
    Token name;
    std::vector<std::string> namespaceScope;
    std::vector<GenericParameterInfo> genericParameters;
    DefaultsState defaultsState = DefaultsState::Unresolved;
    SemanticType underlyingType = SemanticType::Int32;
    std::unordered_map<std::string, EnumeratorRecord> enumerators;
    bool payload = false;
    bool compilerPrivate = false;
  };

  struct NamespaceAliasInfo {
    std::string target;
    SourceUnitId sourceUnit = 0;
    bool compilerPrivate = false;
    Token declaration;
    SymbolId symbol = 0;
  };

  struct ResolvedNamespaceSegment {
    std::string declaration;
    std::string target;
  };

  enum class TypeAliasResolution {
    Unresolved,
    Resolving,
    Resolved,
    Invalid,
  };

  struct RegisteredTypeAlias {
    SourceUnitId sourceUnit = 0;
    const TypeAliasDecl *declaration = nullptr;
    const ClassDecl *ownerDeclaration = nullptr;
    std::string qualifiedName;
    std::vector<std::string> namespaceScope;
    std::vector<std::string> lookupScope;
    ClassId ownerClass = 0;
    AccessModifier access = AccessModifier::Public;
    SemanticType type = SemanticType::Unknown;
    TypeAliasResolution resolution = TypeAliasResolution::Unresolved;
    bool compilerPrivate = false;
  };

  struct ResolvedTypeAlias {
    TypeAliasId id = 0;
    const TypeAliasDecl *declaration = nullptr;
    SemanticType type = SemanticType::Unknown;
    std::string qualifiedName;
    ClassId ownerClass = 0;
    AccessModifier access = AccessModifier::Public;
    bool compilerPrivate = false;
    bool specializedOwner = false;
    SemanticType ownerType = SemanticType::Unknown;
    std::vector<ResolvedTypeAlias> qualifiers;
  };

  enum class ConceptResolution {
    Unresolved,
    Resolving,
    Resolved,
    Invalid,
  };

  struct RegisteredConcept {
    ConceptId id = 0;
    SourceUnitId sourceUnit = 0;
    const ConceptDecl *declaration = nullptr;
    std::string qualifiedName;
    std::vector<std::string> namespaceScope;
    GenericConstraintSet constraints = 0;
    std::vector<GenericConstraintSet> parameterConstraints;
    struct StructuralPattern {
      struct Argument {
        std::optional<std::size_t> parameter;
        SemanticType concrete = SemanticType::Unknown;

        friend bool operator==(const Argument &, const Argument &) = default;
      };
      StructuralConstraintKind kind = StructuralConstraintKind::None;
      std::vector<Argument> arguments;
      std::string memberName;
      bool mutableReceiver = false;
      bool requiresUnsafe = false;
      // Present only for a moved receiver. Each operand retains whether the
      // requirement explicitly moved it, including an empty list for f().
      std::optional<std::vector<bool>> consumingOperands;
      std::optional<std::size_t> borrowSource;
      const MemberRequirement *freeCallQuery = nullptr;
      std::vector<std::string> freeCallScope;

      friend bool operator==(const StructuralPattern &,
                             const StructuralPattern &) = default;
    };
    struct RequirementPattern {
      ConceptId conceptId = 0;
      const ConceptApplication *syntax = nullptr;
      std::vector<StructuralPattern::Argument> arguments;
      std::size_t expressionApplication =
          ConstraintExpressionNode::invalidIndex;
    };
    std::vector<StructuralPattern> structuralConstraints;
    std::vector<RequirementPattern> definitionRequirements;
    const ConstraintExpression *definitionExpression = nullptr;
    bool hasStructuralRequirements = false;
    ConceptResolution resolution = ConceptResolution::Unresolved;
    SymbolId symbol = 0;
    std::vector<SymbolId> parameterSymbols;
    std::vector<GenericParameterId> parameterIds;
    bool compilerPrivate = false;
    // A concept with a body is satisfied only through conformance blocks.
    // Operation types are in the concept parameters' space, where an
    // associated name types as a projection of those parameters.
    struct ProtocolOperation {
      std::string name;
      const FunctionDecl *declaration = nullptr;
      SemanticType returnType = SemanticType::Unknown;
      std::vector<SemanticType> parameterTypes;
      // A declaration-relative result origin. The contract is inert for
      // concrete owned results and binds checked borrowed results.
      std::optional<std::size_t> returnBorrowParameter;
    };
    bool protocol = false;
    std::vector<std::string> associatedTypes;
    std::vector<std::vector<GenericParameterInfo>> associatedTypeParameters;
    std::vector<ProtocolOperation> operations;

    // `[[unsatisfied("...")]]`: what satisfies the concept, in its author's
    // words.
    [[nodiscard]] std::optional<std::string> explanation() const {
      if (declaration == nullptr || !declaration->explanation())
        return std::nullopt;
      return std::string(declaration->explanation()->text());
    }
  };

  // One `for <Parameters> concept Concept<Patterns...>` block. Its patterns
  // and associated types are in the block's parameter space; selecting the
  // block for concrete arguments binds those parameters.
  struct RegisteredConformance {
    ConceptId conceptId = 0;
    SourceUnitId sourceUnit = 0;
    const ConformanceDecl *declaration = nullptr;
    // The enclosing namespace, and the generated namespace holding the
    // block's functions.
    std::vector<std::string> namespaceScope;
    std::vector<std::string> functionScope;
    std::vector<GenericParameterInfo> genericParameters;
    // One pattern per concept parameter: a closed concrete type, or one class
    // or enum template applied to block parameters (an open pattern).
    std::vector<SemanticType> patterns;
    std::vector<AppliedConceptRequirement> requirements;
    std::vector<SemanticType> associatedTypes;
    std::vector<std::vector<GenericParameterInfo>> associatedTypeParameters;
    std::vector<Symbol> operations;
    bool operationsBound = false;
  };

  // A block's written patterns and `using` types, with the scope they are
  // written in, kept for validateConformanceTypes whether or not the block
  // registered.
  struct ConformanceTypeCheck {
    const ConformanceDecl *declaration = nullptr;
    SourceUnitId sourceUnit = 0;
    std::vector<std::string> namespaceScope;
    std::vector<GenericParameterInfo> genericParameters;
    std::vector<const TypeRef *> types;
    ConceptId conceptId = 0;
    std::vector<SemanticType> patterns;
    struct AssociatedType {
      const TypeAliasDecl *declaration = nullptr;
      std::vector<GenericParameterInfo> parameters;
    };
    std::vector<AssociatedType> associatedTypes;
  };

  struct ConformanceMatch {
    std::size_t conformance = 0;
    std::vector<SemanticType> binding;
  };

  struct ProtocolOperationTarget {
    Symbol symbol;
    std::vector<SemanticType> typeArguments;
  };

  struct FlowSummary {
    bool canFallThrough = true;
    bool breaksEnclosingControl = false;
    bool continuesEnclosingLoop = false;
    const ReturnStmt *normalReturn = nullptr;
  };

  struct ConstexprEvaluation {
    std::optional<ConstantValue> value;
    bool voidCompletion = false;
    ConstantEvaluationFailure failure = ConstantEvaluationFailure::None;
    // Evaluation stopped at an unresolved generic input. Immediate calls
    // defer this obligation to concrete reanalysis, without publishing a
    // value or relaxing independent nonconstant-input failures.
    bool genericDependency = false;
    Token location;
    std::string detail;
    // A failure inside a compiler-trusted library body is anchored at the
    // user's evaluation site; this keeps the library location for a note.
    std::optional<Token> libraryLocation;
    SemanticConstantTrace trace;
    // Set with a resource-limit failure whose limit is known: how to
    // configure that limit (see describeLimitExhaustion).
    std::string limitHint;

    [[nodiscard]] explicit operator bool() const { return value.has_value(); }
  };

  using ConstexprLocalValue = std::optional<ConstantValue>;

  struct ConstexprWorkBudget {
    std::size_t steps = 0;
    std::size_t stagingDepth = 0;
    // Additional enclosing calls and staging frames which every operation
    // so far would also have admitted. Each child intersects its allowance
    // into the parent, including deferred or replayed constant evaluations.
    struct Headroom {
      std::size_t calls = 0, stages = 0;
      void restrictTo(Headroom other) {
        calls = std::min(calls, other.calls);
        stages = std::min(stages, other.stages);
      }
      Headroom above(std::size_t depth, std::size_t nesting) const {
        return {calls - std::min(calls, depth),
                stages - std::min(stages, nesting)};
      }
    };
    Headroom headroom;
    // The staged evaluations currently being lowered, outermost first, by
    // target declaration (see stagedNestingLimit); also names a cycle. The
    // instance is the one whose reanalysis asked for the evaluation.
    struct StagedTarget {
      const void *declaration = nullptr;
      std::optional<InstanceAnalysisKey> instance;
    };
    std::vector<StagedTarget> stagingChain;
    // The per-request limit this request last exhausted, and the function
    // executing when it did. Failure-only evidence for the diagnostic.
    struct Exhaustion {
      std::size_t CompileLimits::*limit = nullptr;
      std::string function;
    };
    std::optional<Exhaustion> exhaustion;
  };

  // The successful staged evaluations of one request, shared like its work
  // budget by the primary analysis, its concrete reanalyses and every worker
  // they stage through. A staged evaluation is a pure function of its target,
  // substitution, arguments and receiver and of the constexpr definitions and
  // constructors it may execute (its environment), so a success is replayed
  // wherever all of those match: the replay charges the steps the evaluation
  // took, reports its warnings again, and is used only where the evaluation's
  // step and depth limits still hold. Failures are never recorded; they run
  // and report as before.
  //
  // The lowered call closure (HIR and verified MIR) of a successful staging
  // is kept too, keyed like a result without its arguments and receiver: an
  // evaluation of the same closure with other arguments executes it again
  // without lowering it again. A reuse charges the steps lowering consumed
  // (nested staged constants) and replays its warnings, under the same depth
  // rule, so neither cache can change which requests succeed. Both live for
  // one analysis request (see resetRequestState) and therefore for one
  // compilation or editor snapshot.
  //
  // Extension contract (for example lazy closure staging): any producer of a
  // staged closure stores it here through recordClosure under the result key
  // with arguments and receiver cleared, and consumers look it up with
  // findClosure before lowering; there is no second closure cache. A closure
  // records every step its lowering charged to the request (Closure::steps)
  // and the staging depth it was lowered at, and a lookup is honored only
  // where those still fit; work added to a closure after it is recorded must
  // either be charged on every reuse or be recorded as a new closure.
  // The key counts pending constexpr definitions as available, but a closure
  // has only the bodies complete when it was lowered: the pending ones it
  // calls are declarations (Closure::pendingCallees), which other arguments
  // may reach. Once any of them is complete the closure is stale, so a lookup
  // is honored only while all of them are still pending, and the closure
  // lowered in its place replaces it.
  // Resource exhaustion is attributed through ConstexprWorkBudget (see
  // recordLimitExhaustion and describeLimitExhaustion), never by matching
  // failure text.
  struct StagedConstantResults {
    struct Key {
      FunctionId function = 0;
      ConstructorId constructor = 0;
      const ConstructorDecl *declaration = nullptr;
      SemanticType constructedType = SemanticType::Unknown;
      std::vector<SemanticType> typeArguments;
      std::vector<CompileTimeValue> valueArguments;
      std::vector<SemanticType> parameterTypes;
      std::vector<const Expr *> defaultArguments;
      std::vector<const Expr *> designatedArguments;
      ConstructorKind kind = ConstructorKind::Ordinary;
      bool generatedDefault = false;
      bool directInitialization = false;
      GenericSubstitution substitution;
      std::vector<ConstantValue> arguments;
      std::optional<ConstantValue> receiver;
      std::size_t environment = 0;
    };
    struct Result {
      Key key;
      ConstantValue value;
      // A successful void execution (an immediate void statement).
      bool voidCompletion = false;
      std::size_t steps = 0;
      // The enclosing staging plus call depth the evaluation succeeded at; a
      // shallower or equal depth leaves every nested limit at least as wide.
      std::size_t depth = 0;
      // Supplemental evidence for a macro that replays this constant while
      // preparing. Does not affect eligibility of an ordinary result.
      ConstexprWorkBudget::Headroom ceilings;
      std::vector<Diagnostic> warnings;
      bool nativeObjectLayout = false;
      // Of the closure it executed, for a closure that replays it.
      std::shared_ptr<const StagedEffects> effects;
      std::shared_ptr<const ConstantRuns> runs;
    };
    // The effects of the closures being prepared now, outermost first.
    // Recorded only while macro proofs are saved.
    struct Preparation {
      StagedEffects *effects;
      // Resident closures already merged; one use says all.
      std::set<std::shared_ptr<const StagedEffects>> merged;
    };
    std::vector<Preparation> preparing;
    // A nested program already resident in the build that saved the
    // producer may be introduced by the producer in this request.
    std::map<std::string, std::size_t> introducedPrograms;
    bool introduced(const StagedEffects::Program &row) const {
      auto it = introducedPrograms.find(row.key);
      return it != introducedPrograms.end() && it->second >= row.depth;
    }
    void noteEffects(const std::shared_ptr<const StagedEffects> &nested,
                     bool resident) {
      if (nested && !resident)
        for (const auto &row : nested->programs)
          if (!row.key.empty() && !row.macro && row.prepared) {
            auto &depth = introducedPrograms[row.key];
            depth = std::max(depth, row.depth);
          }
      if (!nested && !preparing.empty())
        preparing.back().effects->complete = false;
      if (nested && !preparing.empty() &&
          (preparing.back().merged.insert(nested).second || !resident))
        preparing.back().effects->merge(*nested, resident);
    }
    void noteResident(const std::string &identity, std::size_t depth,
                      const std::vector<FunctionId> &pendingCallees = {},
                      bool native = false) {
      if (!preparing.empty())
        preparing.back().effects->reside(
            identity,
            {depth, {pendingCallees.begin(), pendingCallees.end()}, native});
    }
    // What staging the producers of restored proofs would have left resident.
    // An evaluation that finds itself here runs, but publishes nothing.
    StagedEffects restored;
    static constexpr std::size_t capacity = 65536;
    std::unordered_map<std::size_t, std::vector<Result>> results;
    std::size_t size = 0;
    // Defined in semantic_constexpr.cpp.
    struct Closure;
    static constexpr std::size_t closureCapacity = 256;
    static constexpr std::size_t closureByteCapacity = 256U << 20;
    using ClosureReservation = StagedClosureJournal<Closure>::Reservation;
    StagedClosureJournal<Closure> pendingClosures{closureCapacity,
                                                  closureByteCapacity};
    struct ClosureEntry {
      std::shared_ptr<const Closure> closure;
      double priority = 0;
      unsigned uses = 1;
    };
    std::unordered_multimap<std::size_t, ClosureEntry> closures;
    // All staging workers of this request share verified macro programs.
    // A new frontend/snapshot has to authenticate and validate them again.
    struct ProducerSlot {
      std::weak_ptr<const Closure> pending;
      std::shared_ptr<const Closure> published;
    };
    std::map<std::string, ProducerSlot> producers;
    std::size_t closureBytes = 0;
    double evictionAge = 0;
    // FrontendOptions::reuseConstantEvaluations: false disables both caches,
    // so tests can prove a program means the same with and without them.
    bool enabled = true;
    std::shared_ptr<HirConstantInstances> instances;
    std::shared_ptr<ConstantUses> uses;
    // SemanticVisitor::setNativeBorrowCheck, for the workers too.
    bool nativeBorrowCheck = false;
    // The constants that the lifetime check did not accept or could not judge.
    // Whoever asked may take the failure for a "no", or drop its message with
    // the rest of an attempt. But it is no answer to any question of the
    // language. So each one is an error of the request (see
    // settleConstantRefusals).
    struct Refusal {
      Diagnostic diagnostic;
      // What another error has to say to make this one superfluous.
      std::string reason;
      // Whether the lifetime check has an error to show, or only a reason.
      bool proven = false;
      // The bodies that were missing when it was made. With one it is no
      // verdict yet: the request is repeated with them (see
      // SemanticVisitor::bodiesMissingInConstants).
      std::vector<const FunctionDecl *> missing;
      [[nodiscard]] bool same(const Refusal &other) const {
        return diagnostic == other.diagnostic && reason == other.reason &&
               proven == other.proven;
      }
      [[nodiscard]] bool reportedBy(std::span<const Diagnostic> errors) const;
    };
    std::vector<Refusal> refusals;
    // Changes with each of them, also with one whose attempt is repeated.
    std::uint64_t refusalSerial = 0;
    // The expressions that the request's analyzers are at, the innermost first.
    struct Site {
      const Expr *expression = nullptr;
      const Site *outer = nullptr;
    };
    // If semantic analysis is ever parallelised, this moves to the analyzer.
    const Site *site = nullptr;
    std::shared_ptr<MirVerificationCache> proceduralVerificationCache;
    unsigned proceduralBodyJobs = 1;
    std::shared_ptr<FailureMetadataBuilder::Session> failureSources;
    // Interned environments: whether a concrete reanalysis is open, then the
    // definitions and constructors a worker may execute and those HIR may
    // lower, each sorted.
    std::map<std::vector<std::uintptr_t>, std::size_t> environments;

    [[nodiscard]] std::size_t environment(std::vector<std::uintptr_t> identity);
    [[nodiscard]] static std::size_t hash(const Key &key);
    [[nodiscard]] static bool same(const Key &left, const Key &right);
    [[nodiscard]] const Result *find(const Key &key) const;
    void record(Result result);
    [[nodiscard]] std::shared_ptr<const Closure>
    findClosure(const Key &key, std::size_t depth, std::size_t remainingSteps,
                const std::vector<FunctionId> &completed);
    std::shared_ptr<ClosureReservation>
    reserveClosure(std::shared_ptr<const Closure> closure);
    void recordClosure(ClosureReservation &reservation);
    // Executor-local transient owners name allocations of one evaluation;
    // neither a key nor a result may carry one.
    [[nodiscard]] static bool reusable(const ConstantValue &value);
  };

  // Names the expression at work, for the place of a refusal.
  class ConstantSiteScope {
  public:
    ConstantSiteScope(const Impl &analyzer, const Expr &expression)
        : results(analyzer.nativeConstants()
                      ? analyzer.requestSession.stagedConstants.get()
                      : nullptr) {
      if (!results)
        return;
      site = {&expression, results->site};
      results->site = &site;
    }
    ~ConstantSiteScope() {
      if (results)
        results->site = site.outer;
    }
    ConstantSiteScope(const ConstantSiteScope &) = delete;
    ConstantSiteScope &operator=(const ConstantSiteScope &) = delete;

  private:
    StagedConstantResults *results;
    StagedConstantResults::Site site;
  };

  struct ConstexprInterpreter {
    std::shared_ptr<ConstexprWorkBudget> work;
    // Whoever asks is right without the value, which only makes something more
    // exact. So a constant that the lifetime check refuses is no error here.
    bool dispensable = false;
    // What the lifetime check refused in the expression that is evaluated. It
    // counts once the whole expression has no value.
    struct Refused {
      Token location;
      std::string detail;
      std::vector<Diagnostic> errors;
      Token callSite;
      std::vector<const FunctionDecl *> missing; // see Refusal
    };
    std::vector<Refused> refused;
    std::size_t callDepth = 0;
    // Default arguments open around the current expression. They are evaluated
    // in the caller, whose depth they must not change.
    std::size_t defaultDepth = 0;
    bool requireMir = false;
    bool recordValues = true;
    bool allowVoidCompletion = false;
    MirProceduralRequest *procedural = nullptr;
    bool proceduralNativeLayout = false;
    bool restoredProceduralProgram = false;
    std::optional<SealedSyntaxExpression> proceduralResult;
    std::optional<Diagnostic> proceduralDiagnostic;
    // The native host refused a unit whose own source already has a reported
    // error, which explains the refusal.
    bool refusalExplained = false;
    // Why the native engine has no result for the macro, if it has none.
    NativeMacroFailure nativeFailure = NativeMacroFailure::None;
    // Why the latest staged evaluation could not prepare its closure, when
    // staging knows. Staging still returns no result, so a context with a
    // compatibility evaluator keeps falling back to it; a context without
    // one reports this failure instead of an unexplained one.
    std::optional<ConstexprEvaluation> stagingRejection;
    // Whether the lifetime check refused the program of the latest staged
    // evaluation, and its errors.
    bool lifetimeRefused = false;
    std::vector<Diagnostic> lifetimeErrors;
    // Whether the latest staged evaluation had a program that the checks
    // accepted, even if the MIR interpreter could not finish it.
    bool stagedProgramAccepted = false;
    const Expr *immediateRoot = nullptr;
    const Expr *expressionRoot = nullptr;
    bool expressionNeedsMir = false;
    // The function or constructor the compatibility interpreter is executing,
    // named in a resource-limit diagnostic; null at expression level. Stable
    // syntax identities: names are resolved only when a limit is exhausted.
    const FunctionDecl *executingFunction = nullptr;
    const ConstructorDecl *executingConstructor = nullptr;
    std::vector<std::unordered_map<SymbolId, ConstexprLocalValue>> scopes;
    std::vector<GenericSubstitution> substitutions;
    std::vector<ConstantValue> receivers;
    // The if or switch whose header init statement just executed in its own
    // scope; that statement's next execution runs the rest of the header.
    const Stmt *initializedHeader = nullptr;
  };

  enum class ConstexprControlFlow {
    Next,
    Return,
    Break,
    Continue,
    Failure,
  };

  struct ConstexprStatementEvaluation {
    ConstexprControlFlow control = ConstexprControlFlow::Next;
    std::optional<ConstantValue> value;
    ConstexprEvaluation failure;
  };

  // Fixed compiler work bounds on recursive semantic queries. They are not
  // the configurable constant-evaluation call depth (CompileLimits) and do
  // not change with it.
  // Nested expression-requirement (constraint predicate) queries.
  static constexpr std::size_t constraintQueryDepthLimit = 64;
  // Transparent predicate calls traced to a trusted type-fact query.
  static constexpr std::size_t predicateCapabilityDepthLimit = 64;
  // Concrete class reanalyses one layout query may have open at once.
  static constexpr std::size_t layoutAssertionDepthLimit = 64;
  // Concrete class instances one layout query may validate. A compiler work
  // bound on instance discovery, not a constant-evaluation step limit.
  static constexpr std::size_t layoutAssertionInstanceLimit = 4096;
  // Nested staging: staged evaluations begun while another staged evaluation
  // of the same request is still being lowered. A fixed implementation limit
  // (guaranteed minimum 64), separate from the configurable call depth: each
  // level currently copies the semantic model into its staged worker (about
  // 6 MB, far more with the standard library), so a cyclic definition at the
  // 512-call default would hold 3-12 GB. Raise it once staging shares that
  // snapshot.
  static constexpr std::size_t stagedNestingLimit = 64;

  [[nodiscard]] std::optional<ConstexprEvaluation> executeStagedConstexprOnce(
      const std::variant<const FunctionDecl *, ResolvedConstructionInfo>
          &target,
      const std::vector<ConstantValue> &arguments,
      const GenericSubstitution &substitution,
      const std::optional<ConstantValue> &receiver, const Token &callSite,
      ConstexprInterpreter &context, const Expr *expressionRoot);
  [[nodiscard]] std::optional<ConstexprEvaluation> executeStagedConstexpr(
      const std::variant<const FunctionDecl *, ResolvedConstructionInfo>
          &target,
      const std::vector<ConstantValue> &arguments,
      const GenericSubstitution &substitution,
      const std::optional<ConstantValue> &receiver, const Token &callSite,
      ConstexprInterpreter &context, const Expr *expressionRoot = nullptr);
  // Records that the lifetime check did not accept what a constant runs.
  void noteConstantRefusal(const ConstexprInterpreter::Refused &refused);
  // The reuse key of a staged evaluation, or none when it cannot be reused.
  [[nodiscard]] std::optional<StagedConstantResults::Key> stagedConstantKey(
      const std::variant<const FunctionDecl *, ResolvedConstructionInfo>
          &target,
      const FunctionInfo *function, const std::vector<ConstantValue> &arguments,
      const GenericSubstitution &substitution,
      const std::optional<ConstantValue> &receiver,
      std::vector<FunctionId> completed,
      std::vector<ConstructorId> constructors);
  void configureEditedBodyProofs(Impl &worker) const;
  void appendStagedWarnings(const std::vector<Diagnostic> &warnings);

  [[nodiscard]] ConstexprInterpreter makeConstexprInterpreter() const;

  [[nodiscard]] SemanticType
  constexprType(SemanticType type, const ConstexprInterpreter &context) const;

  [[nodiscard]] CompileTimeValue
  constexprValue(CompileTimeValue value,
                 const ConstexprInterpreter &context) const;

  [[nodiscard]] bool isSupportedConstexprType(
      const SemanticType &type, bool allowDependent = false,
      std::vector<SemanticType> *visiting = nullptr, bool transient = false,
      bool *hasAddress = nullptr) const;

  [[nodiscard]] bool
  isSupportedConstexprSignatureType(const SemanticType &type) const;

  bool insideImmediateFunction() const;
  bool immediateConstructionDependent(
      const ResolvedConstructionInfo &construction) const;
  void reportImmediateEvaluationFailure(const Token &site,
                                        const Token &declaration,
                                        const ConstexprEvaluation &result);
  void enforceImmediateInvocation(const Expr &expression,
                                  bool contextual = false);
  void discardImmediateProgramEffects(const Expr &expression);

  bool validateConstexprFunction(const FunctionDecl &function,
                                 bool methodDeclaration,
                                 bool intrinsicDeclaration,
                                 const SemanticType &returnType,
                                 bool entryPoint);

  bool validateConstexprConstructor(const ConstructorDecl &constructor,
                                    const ConstructorInfo *info,
                                    const SemanticType &ownerType);

  [[nodiscard]] ConstexprEvaluation
  constexprSuccess(const Expr &expression, ConstantValue value,
                   ConstexprInterpreter &context);

  [[nodiscard]] static ConstexprEvaluation
  constexprFailure(const Token &location, ConstantEvaluationFailure failure,
                   std::string detail = {});

  [[nodiscard]] static ConstexprStatementEvaluation
  constexprStatementFailure(ConstexprEvaluation failure);

  [[nodiscard]] static const ConstexprLocalValue *
  findConstexprLocal(const ConstexprInterpreter &context, SymbolId symbol);

  [[nodiscard]] static ConstexprLocalValue *
  findMutableConstexprLocal(ConstexprInterpreter &context, SymbolId symbol);

  [[nodiscard]] static std::optional<TokenKind>
  constexprCompoundOperator(TokenKind operation);

  [[nodiscard]] ConstexprEvaluation
  evaluateConstexprMutation(const Expr &source, const ExprPtr &target,
                            const Token &operation, bool postfix,
                            ConstexprInterpreter &context);

  [[nodiscard]] ConstantEvaluation
  defaultConstexprValue(const SemanticType &type,
                        ConstexprInterpreter &context) const;

  void seedConstexprValueParameters(
      const std::vector<GenericParameterInfo> &parameters,
      const GenericSubstitution &substitution,
      std::unordered_map<SymbolId, ConstexprLocalValue> &scope);

  [[nodiscard]] ConstexprEvaluation evaluateConstexprDesignated(
      const Expr *source, const ResolvedConstructionInfo &resolved,
      const Token &callSite, ConstexprInterpreter &context);
  [[nodiscard]] ConstexprEvaluation evaluateConstexprConstruction(
      const Expr *source, const ResolvedConstructionInfo &resolved,
      const ExprList &explicitArguments, const Token &callSite,
      ConstexprInterpreter &context, const Expr *contextualArgument = nullptr);

  [[nodiscard]] ConstexprEvaluation
  evaluateConstexprExpression(const ExprPtr &expression,
                              ConstexprInterpreter &context);

  [[nodiscard]] ConstexprEvaluation
  evaluateConstexprExpression(const Expr &source,
                              ConstexprInterpreter &context);
  [[nodiscard]] ConstexprEvaluation
  evaluateConstexprNode(const Expr &source, ConstexprInterpreter &context);

  // Charges one compatibility-interpreter step to the request; false once
  // the request's step limit is exhausted (and records that exhaustion).
  [[nodiscard]] bool chargeConstexprStep(ConstexprInterpreter &context) const;
  // Records the per-request limit the request exhausted (the latest trip is
  // the one a failure reports); `function` defaults to the function or
  // constructor the compatibility interpreter is executing.
  void recordLimitExhaustion(ConstexprInterpreter &context,
                             std::size_t CompileLimits::*limit,
                             std::string_view function = {}) const;
  // Names a recorded exhaustion in a resource-limit failure: the limit, the
  // work done and the executing function in `detail`, and the configuration
  // hint in `limitHint`. Idempotent; other failures are unchanged.
  void describeLimitExhaustion(ConstexprEvaluation &failure,
                               const ConstexprInterpreter &context) const;

  [[nodiscard]] ConstexprEvaluation
  evaluateConstexprDefaultArgument(const Expr &argument, const Token &callSite,
                                   ConstexprInterpreter &context);

  [[nodiscard]] ConstexprEvaluation
  evaluateConstexprCall(const Expr &source, const ResolvedCallInfo &resolved,
                        const Expr *receiver,
                        const std::vector<const Expr *> &explicitArguments,
                        const Token &callSite, ConstexprInterpreter &context);

  [[nodiscard]] ConstexprStatementEvaluation
  executeConstexprStatements(const StmtList &statements,
                             ConstexprInterpreter &context);

  [[nodiscard]] ConstexprStatementEvaluation
  executeConstexprStatement(const Stmt *statement,
                            ConstexprInterpreter &context);

  [[nodiscard]] ConstexprEvaluation executeConstexprFunction(
      const FunctionDecl &function, const SemanticType &returnType,
      const std::vector<ConstantValue> &arguments,
      const GenericSubstitution &substitution,
      const std::optional<ConstantValue> &receiver, const Token &callSite,
      ConstexprInterpreter &context);

  [[nodiscard]] static SourceSpan
  staticAssertConditionSpan(const StaticAssertDecl &declaration);

  void appendStaticAssertSubstitutions(Diagnostic &diagnostic) const;

  void reportConstexprFailure(const VariableDecl &declaration,
                              const SemanticType &type,
                              const ConstexprEvaluation &evaluation);

  void reportConstexprConditionFailure(const IfStmt &statement,
                                       const ConstexprEvaluation &evaluation);

  [[nodiscard]] std::optional<ConstantValue>
  constexprBindingValue(const VariableDecl &declaration,
                        const SemanticType &type,
                        bool initializerSemanticallyValid);

  [[nodiscard]] std::optional<bool>
  constantBoolean(const ExprPtr &expression) const;

  [[nodiscard]] bool expressionNeverReturns(const Expr *expression) const;

  [[nodiscard]] FlowSummary
  summarizeFlow(const StmtList &statements,
                std::vector<const ReturnStmt *> *normalReturns = nullptr,
                bool structural = false) const;

  [[nodiscard]] FlowSummary
  summarizeFlow(const Stmt *statement,
                std::vector<const ReturnStmt *> *normalReturns = nullptr,
                bool structural = false) const;

  [[nodiscard]] bool conditionalReferenceReturn(
      const SemanticType &result, std::span<const SemanticType> parameters,
      const SemanticType &receiver = SemanticType::Unknown) const;
  // Normalize one already checked return expression before end-of-body
  // summary publication. Failure is unknown/invalid, never an empty proof.
  // The caller still enforces ordinary child-loan escape and availability.
  [[nodiscard]] std::optional<FunctionBorrowDependencySummary>
  normalizedCompleteReturnBorrow(const FunctionInfo &function,
                                 const SemanticBorrowDependencySet &complete);
  [[nodiscard]] std::optional<FunctionBorrowDependencySummary>
  normalizedCompleteBorrow(const FunctionInfo &function,
                           std::span<const Parameter> parameters,
                           ReceiverMutability receiverMutability,
                           const SemanticBorrowDependencySet &complete);
  void recordCompleteConstructorBorrow(const ConstructorDecl &constructor);
  std::optional<FunctionBorrowDependencySummary>
  completeConstructorBorrow(const ResolvedConstructionInfo &construction,
                            const SourceSpan &site);
  std::optional<FunctionBorrowDependencySummary> completeBorrowQuery(
      const InstanceAnalysisKey &key, const SemanticType &result,
      std::span<const SemanticType> parameters, const Token &name,
      const SourceSpan &site, const ConstructorDecl *constructor = nullptr);
  std::optional<FunctionBorrowDependencySummary> completeBorrowQueryOnce(
      const InstanceAnalysisKey &key, const SemanticType &result,
      std::span<const SemanticType> parameters, const Token &name,
      const SourceSpan &site, const ConstructorDecl *constructor = nullptr);
  std::optional<FunctionBorrowDependencySummary> completeFunctionReturnBorrow(
      const CallableCandidate &function,
      const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &valueArguments,
      const SourceSpan &site);
  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  instantiateCompleteCallBorrow(const Call &call,
                                const ResolvedCallInfo &resolved,
                                const FunctionBorrowDependencySummary &summary,
                                bool *noNormalResult = nullptr);
  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  instantiateCompleteBorrowArguments(
      const ResolvedCallInfo &resolved,
      const FunctionBorrowDependencySummary &summary,
      std::span<const ExprPtr *const> arguments,
      const ExprPtr *receiver = nullptr, bool *noNormalResult = nullptr);

  // MIR currently materializes both runtime `if` successors even when the
  // condition is a literal. Loan endpoint selection must therefore use the
  // same structural reachability instead of the constant-aware return-flow
  // summary used for source diagnostics.
  [[nodiscard]] FlowSummary summarizeLoanFlow(const StmtList &statements) const;

  [[nodiscard]] FlowSummary summarizeLoanFlow(const Stmt *statement) const;

  void analyzeInferredVariable(const VariableDecl &declaration);

  // The type of a capture that its own initializer makes, as `auto` infers
  // it; Unknown after a diagnostic.
  SemanticType analyzeCaptureValue(const LambdaCapture &capture);

  bool reportMissingLambdaCapture(const Token &use);

  [[nodiscard]] const SemanticTypeTraits *
  checkedPackageTraits(const SemanticType &) const;
  [[nodiscard]] SemanticTypeTraits typeTraits(const SemanticType &type) const;
  [[nodiscard]] bool containsBorrowedState(const SemanticType &type) const;
  // Whether a value of `type` can hold a reference or a view of text, judged
  // from its structure alone.
  [[nodiscard]] bool mayCarryBorrow(const SemanticType &type) const;
  [[nodiscard]] bool borrowCapacity(
      const SemanticType &current, std::vector<SemanticType> &capacityVisiting,
      std::vector<std::pair<SemanticType, bool>> &capacityResults) const;
  // A readonly iterator can yield an independent ordinary value instead of
  // lending an element. Shared by operator and structural range contracts.
  [[nodiscard]] bool readableIteratorValue(const SemanticType &type) const;
  // A readonly iterator can also yield a copyable value that carries borrowed
  // state when its written result regions name only the class's own lifetime
  // parameters or `static`: the yield borrows what the cursor stores, never
  // the cursor itself.
  [[nodiscard]] bool readableIteratorYield(const FunctionDecl &syntax,
                                           const SemanticType &type,
                                           ClassId ownerClass) const;
  // Whether every region of a by-value result is written and external to the
  // receiver: a binder of `ownerClass` or `static`. With `elidedPositions`,
  // the declaration's own scope also proves that no written type elides a
  // region; a use site, outside that scope, checks only the written regions.
  [[nodiscard]] bool
  resultBorrowsOnlyStoredRegions(const FunctionDecl &syntax, ClassId ownerClass,
                                 bool elidedPositions = true) const;
  // A selected read-only operator* whose copyable, borrow-carrying `value`
  // result its signature writes only in its cursor's stored regions.
  [[nodiscard]] bool
  cursorRegionDereference(const ResolvedOperatorInfo *dereference,
                          const SemanticType &value) const;

  struct ActiveCleanupCause {
    const Token *source = nullptr;
    std::string message;
  };

  enum class ActiveCleanupState : std::uint8_t {
    InProgress,
    Absent,
    Present,
  };

  struct ActiveCleanupEntry {
    SemanticType type = SemanticType::Unknown;
    ActiveCleanupState state = ActiveCleanupState::InProgress;
  };

  struct ActiveCleanupQuery {
    std::vector<ActiveCleanupEntry> entries;
    std::vector<SemanticType> activeTypes;
    bool excludeNativeRetirement = false;
  };

  [[nodiscard]] static std::size_t
  semanticTypeComplexity(const SemanticType &type);

  [[nodiscard]] bool
  nonDecreasingNominalRecurrence(const SemanticType &type,
                                 std::span<const SemanticType> active) const;

  [[nodiscard]] bool
  growingNominalRecurrence(const SemanticType &type,
                           std::span<const SemanticType> active) const;

  [[nodiscard]] SemanticTypeTraits
  lambdaTraitsForCaptures(std::span<const SemanticType> captureTypes) const;

  [[nodiscard]] bool requiresActiveCleanup(const SemanticType &type,
                                           ActiveCleanupQuery &query) const;
  [[nodiscard]] bool requiresSourceCleanupFor(const SemanticType &type) const;
  // A destructor that a value of a type would run and that does more than
  // release memory. `hidden` is an owner whose object's type is not known.
  struct EffectiveDestructor {
    const ClassInfo *owner = nullptr;
    std::optional<SemanticType> hidden;
  };
  [[nodiscard]] EffectiveDestructor
  effectiveDestructor(const SemanticType &type,
                      std::vector<SemanticType> &active) const;
  void warnGlobalsNeverDestroyed(const ProgramInitializationPlan &plan);

  [[nodiscard]] std::optional<ActiveCleanupCause>
  activeCleanupCause(const SemanticType &type) const;

  [[nodiscard]] ConcurrencyCapabilities typeCapabilities(
      const SemanticType &type, std::vector<SemanticType> &visiting,
      ThreadTransferBoundary boundary = ThreadTransferBoundary::Owned) const;
  // What one capability query assumes about the recursive nominal states it
  // reached a second time.
  struct CapabilityAssumption {
    SemanticType type;
    ThreadTransferBoundary boundary;
    ConcurrencyCapabilities capabilities;
  };
  static thread_local std::vector<CapabilityAssumption> *capabilityAssumptions;
  [[nodiscard]] ConcurrencyCapabilities
  assumedTypeCapabilities(const SemanticType &type,
                          std::vector<SemanticType> &visiting,
                          ThreadTransferBoundary boundary) const;

  [[nodiscard]] SemanticTypeTraits
  typeTraits(const SemanticType &type,
             std::vector<SemanticType> &visiting) const;

  [[nodiscard]] std::optional<ShareCapabilityDenial>
  // `constantText` accepts the fields sharesAsConstantText accepts.
  shareCapabilityDenial(const SemanticType &type,
                        bool constantText = false) const;

  [[nodiscard]] std::optional<TransferCapabilityDenial>
  transferCapabilityDenial(const SemanticType &type) const;

  bool reportOwnershipErasureCapabilityAmplification(
      const Token &site, std::string_view ownership,
      const SemanticType &sourcePointee, const SemanticType &targetPointee,
      const SemanticType &sourceOwner, const SemanticType &targetOwner);

  [[nodiscard]] bool sharesAsConstantText(const SemanticType &type) const;
  bool reportConcurrentGlobalPolicyFailure(const VariableDecl &declaration,
                                           const SemanticType &type,
                                           bool globalStorage);

  [[nodiscard]] ExpressionInfo
  expressionInfo(SemanticType type,
                 ValueCategory category = ValueCategory::Value,
                 AccessMode access = AccessMode::ReadOnly) const;

  [[nodiscard]] ExpressionInfo
  ownerDependentTextInfo(SemanticType type,
                         ValueCategory category = ValueCategory::Value,
                         AccessMode access = AccessMode::ReadOnly) const;

  [[nodiscard]] bool
  isOwnerDependentTextExpression(const ExprPtr &expression) const;
  // Where text an expression yields may come from: a lambda capture, and
  // the local views it reads that held no such text when it was checked.
  struct TextValueSources {
    bool captured = false;
    std::vector<SymbolId> locals;
  };
  [[nodiscard]] TextValueSources textValueSources(const Expr *expression) const;
  // Names a local that holds an owner's text, as Symbol::viewsOwnerText says.
  [[nodiscard]] bool viewsOwnerText(const Expr *expression) const;
  // A local view (a by-value text local or parameter of a body) and whether
  // it holds text a lambda capture provided.
  [[nodiscard]] std::optional<SymbolId>
  localTextView(const Symbol &symbol) const;
  [[nodiscard]] bool capturedTextSymbol(const Symbol &symbol) const;
  // Whether a text expression's value is ownerless whatever happens later in
  // the body: a literal, static or thread-local storage, or a binding that
  // holds ownerless text (`Symbol::ownerlessText`), through grouping, moves
  // and both arms of a conditional.
  [[nodiscard]] bool ownerlessTextOrigin(const Expr *expression) const;
  void noteLocalTextEscape(const ExprPtr &value, LocalTextEscapeKind kind,
                           std::string destination = {});
  void noteLocalTextFlow(const ExprPtr &value, SymbolId target);
  [[nodiscard]] bool finalizeCapturedText();
  // The dynamic views whose text an expression's value carries through copy
  // or move captures: a closure over such a view, a call of a lambda that
  // returns its captured text, and a local holding either.
  [[nodiscard]] std::vector<SymbolId>
  capturedTextViews(const Expr *expression) const;
  void recordCapturedTextCarriers(const VariableDecl &declaration);
  void removeCapturedTextCarrier(const Symbol &carrier);

  // A value of a class or payload enum whose type has no borrowed state but
  // whose direct text field holds owner-dependent text (L-OWN-02). The
  // dependency belongs to the value: its traits are the type's, made borrowed
  // and non-assignable, as ownerDependentTextInfo does for a dynamic view.
  [[nodiscard]] ExpressionInfo
  textDependentValueInfo(SemanticType type,
                         ValueCategory category = ValueCategory::Value,
                         AccessMode access = AccessMode::ReadOnly) const;

  // Whether `info` describes a value whose class type has no borrowed state
  // but whose direct text field holds dynamic text.
  [[nodiscard]] bool isTextDependentValue(const ExpressionInfo &info) const;
  // Whether `expression` is a contextual construction of `type` that
  // publishes its argument's owner: a dependent value of that type, although
  // the expression's own facts describe the argument.
  [[nodiscard]] bool contextualTextValue(const Expr &expression,
                                         const SemanticType &type) const;
  // The field paths that hold dynamic text in a dependent value that
  // `expression` names: a carrier binding, a publishing construction, a
  // grouping or move of one, or a field of one that the paths go through.
  [[nodiscard]] std::vector<std::vector<SymbolId>>
  textDependentPaths(const Expr &expression) const;
  // Of those, the direct text fields. A payload reached through a field is
  // observed only by a switch on that field.
  [[nodiscard]] std::vector<SymbolId>
  textDependentFields(const Expr &expression) const;
  void noteTextDependentValue(const Expr &expression);
  void consumeTextDependentValue(const ExprPtr &expression);
  [[nodiscard]] std::optional<SemanticTypeTraits>
  retainDependentTextInitializer(const VariableDecl &declaration,
                                 const SemanticType &type,
                                 const ExprPtr &initializer, bool globalStorage,
                                 bool instanceField);
  // The owner dependency of a switch subject when it designates exactly this
  // binding's text payload (L-OWN-02), through the subject's `prefix` of
  // fields of the dependency's carrier.
  [[nodiscard]] const BindingDependency *
  dependentTextPayloadDependency(BindingDependencyRef subject,
                                 const ResolvedPayloadPatternInfo &pattern,
                                 const PayloadBindingInfo &payload,
                                 std::span<const SymbolId> prefix = {}) const;
  void finalizeTextDependentValues();

  // Whether a construction of `type` may publish dynamic text into a direct
  // text field: a class without borrowed state, bases or a destructor, so no
  // code outside the creating body reads the field as ownerless text.
  [[nodiscard]] bool textPublicationOwner(const SemanticType &type) const;
  // Publication follows passive classes that can carry a text origin.
  // StoredValue also checks all by-value storage of a mixed reference
  // result. Polymorphic checks pointer pointees before erasing the model.
  enum class TextStorageCheck { Publication, StoredValue, Polymorphic };
  [[nodiscard]] bool mayRetainText(const SemanticType &type,
                                   TextStorageCheck check,
                                   std::size_t depth = 0) const;
  [[nodiscard]] bool nestedTextClass(const SemanticType &type) const {
    return mayRetainText(type, TextStorageCheck::Publication);
  }
  // Whether a payload or field of `type` holds text: it is text, or a
  // nested text class.
  [[nodiscard]] bool holdsText(const SemanticType &type) const;
  // A field or payload written `std::string_view<static>` (L-OWN-02).
  [[nodiscard]] bool staticTextSymbol(SymbolId symbol) const;
  // Notes `expression` when it is a contract formal's reference relay to a
  // nested text class, or a field of one, of type `type`.
  void noteContractRelayUse(const Expr &expression, const SemanticType &type);
  // The contract prefix that `object`, a noted relay use, reads under.
  [[nodiscard]] std::optional<OwnerlessTextField>
  contractRelayPrefix(const Expr *object) const;
  // The field contract naming a dependent path of `type`: its text field,
  // or its payload-enum field's payload, text or a nested text class with
  // the rest of the path under it. A path through a class field has none.
  [[nodiscard]] std::optional<OwnerlessTextField>
  contractPrefix(const SemanticType &type, std::span<const SymbolId> path,
                 OwnerlessTextField formal) const;

  // L-OWN-02 phase 1b: field-level ownerless text contracts. A function
  // states which text fields of its formals and receiver it lets outlive the
  // call (OwnerlessTextField); a dependent value may be relayed into any
  // other field.
  //
  // The function being analyzed, when it can carry such a contract: a
  // non-generic, non-virtual GTI function or method body, outside lambdas,
  // constructors and destructors.
  [[nodiscard]] const FunctionInfo *textFieldContractScope() const;
  // In an instance analysis of a generic class's method, the concrete
  // function: its MIR derives requirements from the instance's field types,
  // which the open analysis cannot see.
  [[nodiscard]] const FunctionInfo *instanceFieldContractScope() const;
  // Whether a function can carry a field-level contract, by the same rule.
  // It reads declaration facts only, because looking the function up during
  // analysis would demand its body.
  [[nodiscard]] bool textFieldContractFunction(const FunctionDecl *declaration,
                                               const FunctionDecl *body,
                                               bool dynamicDispatch,
                                               ClassId ownerClass) const;
  // Whether formal `index` is read-only: an immutable by-value parameter or
  // a read-only reference. Only such a formal takes a relayed value.
  [[nodiscard]] bool
  readOnlyTextFieldFormal(const FunctionDecl &declaration,
                          std::span<const SemanticType> types,
                          std::size_t index) const;
  // The formal or receiver that `object` names inside a contract scope,
  // when its class can hold a dependent text value.
  [[nodiscard]] std::optional<OwnerlessTextField>
  textFieldContractFormal(const Expr &object) const;
  [[nodiscard]] std::optional<OwnerlessTextField>
  textFieldContractFormal(const Expr &object,
                          const FunctionInfo &function) const;
  // The formal or receiver text field that `expression` reads directly.
  [[nodiscard]] std::optional<OwnerlessTextField>
  ownerlessTextForwardingField(const ExprPtr &expression) const;
  // The receiver text field that an implicit member read names.
  [[nodiscard]] std::optional<OwnerlessTextField>
  implicitReceiverTextField(const Variable &variable) const;
  // A text call result that carries the dependency its argument or receiver
  // holds in one direct text field: the callee returns that field.
  struct FieldSourcedTextResult {
    // The argument or receiver; null for an implicit receiver call.
    const ExprPtr *origin = nullptr;
    bool receiver = false;
    SymbolId field = 0;
    // The field's text payload, for a payload-enum field.
    SymbolId payload = 0;
  };
  // The paths of a reference relay's dependent origin under the relayed
  // field or payload, without that prefix: what the returned reference to a
  // nested text class designates.
  [[nodiscard]] std::optional<std::vector<std::vector<SymbolId>>>
  nestedTextRelay(const FieldSourcedTextResult &relay) const;
  // The field paths, relative to a reference-returning callee's borrowed
  // receiver or argument, that its returns designate: each return is a field
  // path of that origin, or a receiver accessor's result. Nullopt when a
  // return designates anything else.
  [[nodiscard]] std::optional<std::vector<std::vector<SymbolId>>>
  referenceReturnPrefixes(const FunctionInfo &callee, BorrowOriginKind origin,
                          std::size_t parameter, std::size_t depth = 0) const;
  // A call returning a reference into its receiver or argument when that
  // origin holds dynamic text from a local owner (L-OWN-02): the reference is
  // the origin's dependent field at the designated prefixes.
  struct DependentReferenceResult {
    const ExprPtr *origin = nullptr;
    // Nullopt when the callee's returns do not name field paths of the origin.
    std::optional<std::vector<std::vector<SymbolId>>> prefixes;
  };
  [[nodiscard]] std::optional<DependentReferenceResult>
  dependentReferenceResult(const Call &call,
                           const ResolvedCallInfo &resolved) const;
  // The origin's dependent paths under the result's prefixes, without them.
  [[nodiscard]] std::vector<std::vector<SymbolId>>
  dependentReferencePaths(const DependentReferenceResult &result) const;
  [[nodiscard]] std::optional<FieldSourcedTextResult>
  fieldSourcedTextResult(const Call &call,
                         const ResolvedCallInfo &resolved) const;
  // The receiver, or the argument `parameter` names, that an overloaded
  // operator's result relays from `origin`; operatorBorrowSource asks it
  // for the operator's own summary.
  [[nodiscard]] const ExprPtr *
  operatorRelayOperand(const Expr &expression,
                       const ResolvedOperatorInfo &resolved,
                       BorrowOriginKind origin, std::size_t parameter) const;
  // An overloaded operator's text result that returns one text field of its
  // receiver or an argument, as fieldSourcedTextResult finds a call's.
  [[nodiscard]] std::optional<FieldSourcedTextResult>
  operatorFieldSourcedTextResult(const Expr &expression,
                                 const ResolvedOperatorInfo &resolved) const;
  // A call whose callee returns a reference to one direct text field of its
  // receiver: reading the result reads that field of the receiver.
  [[nodiscard]] std::optional<FieldSourcedTextResult>
  textReferenceRelay(const Call &call, const ResolvedCallInfo &resolved) const;
  // The contract formal or receiver of the current scope that such a
  // result's origin names, with its field: the result reads that field.
  [[nodiscard]] std::optional<OwnerlessTextField>
  fieldSourcedTextFormal(const FieldSourcedTextResult &result) const;
  // The direct text fields of a class, as tooling symbols; `conditional`
  // adds open type-parameter fields, as directTextField does.
  [[nodiscard]] std::vector<SymbolId>
  directTextFieldSymbols(const SemanticType &type,
                         bool conditional = false) const;
  void noteTextFieldFormalUse(const Expr &expression,
                              OwnerlessTextField formal);
  // A returned reference that a call borrowed from a contract formal or the
  // receiver lets that whole formal escape: a whole use (L-OWN-02).
  // The contract formal (or read-only receiver) whose storage a call's
  // reference result borrows.
  [[nodiscard]] std::optional<OwnerlessTextField>
  callBorrowedTextFormal(const Call &call,
                         const ResolvedCallInfo &resolved) const;
  void noteReturnedFormalReference(const Expr &returned);
  // A read, in a generic class method, of a type-parameter field of the
  // read-only receiver or of a contract formal: the field may hold a relayed
  // owner's text in a text instance.
  [[nodiscard]] std::optional<OwnerlessTextField>
  conditionalTextField(const Expr &expression) const;
  // The returns of `function` that each yield the same type-parameter field
  // of the receiver, which the method relays; empty when it relays none.
  [[nodiscard]] const std::unordered_set<const Expr *> &
  conditionalRelayReturns(const FunctionInfo &function);
  // Records the requirement a conditional field read implies (L-OWN-02).
  void noteConditionalTextFieldRead(const Expr &expression);
  void consumeTextFieldFormalUse(const ExprPtr &expression);
  void recordTextFieldCall(const Call &call, const CallableCandidate &target);
  // The relays and forwards of a call's explicit receiver (or an implicit
  // receiver call) and arguments.
  void recordTextFieldUses(const ExprPtr *receiver, bool implicitReceiver,
                           std::span<const ExprPtr> arguments,
                           const CallableCandidate &target, bool keepsTask);
  bool requireOwnerlessTextField(const FunctionDecl *function,
                                 OwnerlessTextField field);
  void finalizeTextFieldContracts();
  // Whether a construction through `constructor` (null for a designated
  // list) keeps a published text field from every other reader. Its body
  // must be empty, and no other initializer or field default may read the
  // object under construction; such code would read the field as ownerless
  // text.
  [[nodiscard]] bool
  constructionKeepsPublishedText(const SemanticType &type,
                                 const ConstructorDecl *constructor) const;
  // Whether `expression` may read the object under construction: `this`, or
  // a name that is not one of `formals` and names a non-static member.
  // Expression forms this does not inspect count as reads.
  [[nodiscard]] bool
  readsConstructedObject(const Expr &expression, const ClassInfo &owner,
                         const std::vector<Parameter> *formals) const;

  // Whether `field` names a direct text field of the class `type`, or with
  // `conditional` an open type-parameter field an instance may make text.
  [[nodiscard]] bool directTextField(const SemanticType &type, SymbolId field,
                                     bool conditional = false) const;
  // Whether `payload` names a text payload of the concrete payload enum
  // `type`.
  [[nodiscard]] bool directTextPayload(const SemanticType &type,
                                       SymbolId payload) const;
  // A result that returns one text field of the receiver (L-OWN-02): the
  // text that field holds, never storage of the receiver itself, so even a
  // consuming method may return it.
  [[nodiscard]] static bool
  receiverTextFieldResult(const SemanticType &result, BorrowOriginKind origin,
                          const std::vector<BorrowedFieldOrigin> &fields) {
    return (result.kind == SemanticType::StringView ||
            result.kind == SemanticType::CString) &&
           origin == BorrowOriginKind::Receiver && fields.size() == 1 &&
           fields.front().sourceFields.size() == 1 &&
           fields.front().resultFields.empty();
  }
  // A receiver whose text fields carry field contracts (L-OWN-02): a
  // read-only one, or a consuming one, which owns the caller's value and can
  // only write ownerless text into a text field.
  [[nodiscard]] static constexpr bool
  contractReceiver(ReceiverMutability mutability) {
    return mutability == ReceiverMutability::ReadOnly ||
           mutability == ReceiverMutability::Consuming;
  }
  // Whether `function`'s formal `index` has a type parameter, or a reference
  // to one, as its declared type.
  [[nodiscard]] static bool typeParameterFormal(const FunctionInfo &function,
                                                std::size_t index);
  // Whether `entry`'s field, or its payload through that field, is text in
  // the class `type`. Its formal is not consulted.
  [[nodiscard]] bool contractTextPath(const SemanticType &type,
                                      const OwnerlessTextField &entry) const;
  // The text payloads of the class `type`'s payload-enum fields, as
  // requirement entries for `formal`.
  [[nodiscard]] std::vector<OwnerlessTextField>
  textPayloadFields(const SemanticType &type, OwnerlessTextField formal) const;
  // In a field-contract scope, the requirement that a switch binding a text
  // payload of a contract formal's or the read-only receiver's payload-enum
  // field `subject` places on that payload; a type-parameter payload of a
  // generic class binds only its text instances.
  [[nodiscard]] std::optional<OwnerlessTextField>
  contractPayloadBinding(const ExprPtr &subject,
                         const ResolvedPayloadPatternInfo &pattern,
                         const PayloadBindingInfo &payload) const;
  // In the field-contract scope `scope`, the contract formal's or receiver's
  // fields that `expression` names, with each field's type there: one for
  // `formal.field`, each field an accessor call's returns designate.
  [[nodiscard]] std::vector<std::pair<OwnerlessTextField, SemanticType>>
  contractEnumFields(const Expr *expression, const FunctionInfo &scope) const;
  // The one field `expression` names.
  [[nodiscard]] std::optional<std::pair<OwnerlessTextField, SemanticType>>
  contractEnumField(const Expr *expression, const FunctionInfo &scope) const;
  // A contract formal's or the receiver's payload-enum field read as a value,
  // rather than observed in place as a switch subject, may let any of its
  // text payloads outlive the call: each is required ownerless (L-OWN-02).
  void notePayloadFieldRead(const Expr &expression);

  // The sole named owner of a dynamic text argument, designating `field`.
  // Empty when the argument is ownerless or its owner is not a named place.
  [[nodiscard]] std::vector<SemanticLoanDependency>
  textFieldOwnerDependency(const ExprPtr &argument, SymbolId field);
  // Re-roots an argument's sole owner dependency at a published text path.
  void publishTextDependency(SemanticLoanDependency &dependency,
                             std::vector<SymbolId> path) const;

  // The owner dependencies that `argument` contributes when a constructor
  // stores it directly in the text field `initializer` names, or in that
  // field's text `payload`, re-rooted at that path. Empty when the argument
  // is ownerless or has no nameable owner.
  [[nodiscard]] std::vector<SemanticLoanDependency>
  textFieldInitializerDependencies(const SemanticType &owner,
                                   const ConstructorInitializer &initializer,
                                   const ExprPtr &argument,
                                   SymbolId payload = 0);

  // Whether rejected text is a lambda's text over its captures, whose owner
  // has no name, and the hint and return diagnostic that say so.
  [[nodiscard]] bool capturedTextValue(const Expr &expression) const;
  [[nodiscard]] static std::string capturedTextHint(bool cString);
  void reportCapturedTextReturn(const Expr &value);

  [[nodiscard]] std::optional<std::size_t>
  ownerlessTextForwardingParameter(const ExprPtr &expression) const;
  [[nodiscard]] bool hasMirRetainingReceiver(const SemanticPlace &place) const;
  [[nodiscard]] bool requireOwnerlessTextParameter(const ExprPtr &expression);
  // Whether `result`, this function's returned value of type `type`, relays
  // the formal `argument` names at its text field `field` (L-OWN-02),
  // recording it in publishedTextFields instead of an ownerless requirement.
  // `constructor` is the selected constructor of a returned construction.
  [[nodiscard]] bool relayReturnedTextFormal(const Expr &result,
                                             const SemanticType &type,
                                             const ConstructorDecl *constructor,
                                             const ExprPtr &argument,
                                             SymbolId field);
  // A callee that returns an argument in a text field of its fresh result
  // makes `call` publish that argument's owner there, as a constructor does.
  void publishTextCallResult(const Call &call, ResolvedCallInfo &resolved,
                             const FunctionInfo &callee);
  // A returned dependent value whose sole owner is the referent of a
  // read-only reference formal makes the function relay that referent's
  // text at the value's path (FunctionInfo::dependentTextReturn).
  void noteDependentTextReturn(const ExprPtr &value);
  // A call of such a function: its result views the borrowed argument's
  // text at that path.
  void publishTextReturnResult(const Call &call, ResolvedCallInfo &resolved,
                               const FunctionInfo &callee);
  void recordOwnerlessTextCall(const Call &call,
                               const CallableCandidate &target);
  // An overloaded operator's receiver and operands relay or forward like a
  // call's (L-OWN-02).
  void recordTextFieldOperator(const ExprPtr &receiver,
                               std::span<const ExprPtr> arguments,
                               const CallableCandidate &target);
  // The receiver field or payload that a dereference operator's returned
  // reference designates, as a call's reference relay does.
  [[nodiscard]] std::optional<FieldSourcedTextResult>
  operatorTextReferenceRelay(const Unary &unary) const;
  void finalizeOwnerlessTextContracts();

  // A by-value text formal that a constructor initializer stores in its
  // field, directly or as one text payload of the field's payload-enum
  // construction.
  struct ConstructorTextInput {
    std::size_t parameter = 0;
    const ConstructorInitializer *initializer = nullptr;
    // The payload the formal fills, or 0 when the field itself is text.
    SymbolId payload = 0;
    // The payload construction's argument naming the formal.
    const Expr *payloadArgument = nullptr;
    // For a class formal, the text field of it that the initializer stores,
    // read directly or through an accessor relaying it, or a field of a
    // publishable class type holding text paths.
    SymbolId sourceField = 0;
    // A class formal the initializer stores whole, in a field or payload of
    // its own type: every text path of the argument nests under it.
    bool wholeValue = false;
  };
  [[nodiscard]] std::vector<ConstructorTextInput>
  ownerlessTextConstructorInputs(
      const SemanticType &type, const ConstructorDecl *constructor,
      std::span<const SemanticType> parameterTypes) const;
  // At a construction, a dependent `argument` designating the class formal
  // `input`'s source field publishes its owner at the field path that the
  // constructor stores it in; any other argument keeps the existing rules.
  void relayConstructorTextField(const SemanticType &constructedType,
                                 const ConstructorDecl &constructor,
                                 const ConstructorTextInput &input,
                                 const ExprPtr &argument,
                                 std::vector<BorrowedFieldOrigin> &textOrigins,
                                 bool contextual);

  [[nodiscard]] BindingInfo
  bindingInfo(SemanticType type,
              AccessMode access = AccessMode::ReadOnly) const;

  [[nodiscard]] bool isMoveOnlyOwnerType(const SemanticType &type) const;

  // Declaration identity of one environment/record projection. Captures and
  // ordinary fields participate in the same dependency paths; neither needs
  // a separate lifetime checker or a fabricated source field declaration.
  struct StoredField {
    StoredField(const VariableDecl *field) : declaration(field) {}
    StoredField(const LambdaCapture *field) : capture(field) {}
    StoredField(const Parameter *field) : payload(field) {}

    [[nodiscard]] const Token &name() const {
      return declaration != nullptr ? declaration->name()
             : capture != nullptr   ? capture->name
                                    : payload->name;
    }
    bool operator==(const StoredField &) const = default;

    const VariableDecl *declaration = nullptr;
    const LambdaCapture *capture = nullptr;
    // The parameter declaration belongs to one exact enum alternative. Its
    // stable symbol is also the alternative-qualified dependency identity;
    // it is not an ordinary class member or an unconditional field.
    const Parameter *payload = nullptr;
  };

  struct StoredReferenceCondition {
    // Path from the carrier to the enum subobject whose alternative guards
    // this dependency. Nested alternatives form a conjunction, not a flat tag.
    std::vector<StoredField> subobject;
    SemanticType enumeration = SemanticType::Unknown;
    std::size_t variant = 0;
  };

  struct StoredReferencePath {
    std::vector<StoredField> fields;
    SemanticType reference = SemanticType::Unknown;
    std::vector<StoredReferenceCondition> conditions;
  };

  struct StoredReferenceBinding {
    StoredReferencePath destination;
    std::size_t parameter = 0;
    // A nominal parameter contributes the same path below the initialized
    // field. A direct reference parameter contributes its referent itself.
    std::vector<StoredField> sourceFields;
  };

  [[nodiscard]] std::vector<StoredReferenceBinding>
  storedCarrierConstructorBindings(
      const SemanticType &type, const ConstructorDecl *constructor,
      std::span<const SemanticType> parameterTypes) const;

  [[nodiscard]] std::vector<SymbolId>
  storedFieldSymbols(SemanticType type, std::span<const StoredField> fields);

  [[nodiscard]] std::optional<std::vector<BorrowDependencyCondition>>
  storedConditionSymbols(const SemanticType &type,
                         std::span<const StoredReferenceCondition> conditions);

  // A present inventory enumerates every independently checked dependency in
  // declaration order. Present-empty is dependency-free; absent is unsupported
  // or unresolved and must never be used to establish empty-set evidence.
  [[nodiscard]] std::optional<std::vector<StoredReferencePath>>
  storedReferenceInventory(const SemanticType &type) const;

  [[nodiscard]] std::optional<std::vector<BorrowAlternativePath>>
  storedBorrowAlternativeInventory(const SemanticType &type);

  // Answers `query` for `type` from the sealed catalog's `fact`, asking once.
  template <typename Fact, typename Query>
  [[nodiscard]] auto typeFact(const SemanticType &type, Fact fact,
                              Query query) const;

  enum class StoredReferenceQuery { SymbolicPaths, CompleteInventory };
  [[nodiscard]] std::optional<std::vector<StoredReferencePath>>
  collectStoredReferencePaths(const SemanticType &type,
                              StoredReferenceQuery query) const;

  // Compatibility query for paths that require a nonempty inventory. New
  // complete-set producers must use storedReferenceInventory instead.
  [[nodiscard]] std::vector<StoredReferencePath>
  storedReferencePaths(const SemanticType &type) const;

  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  completeBorrowDependencySet(const ExprPtr &expression) const;
  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  completeBorrowDependencySet(const Expr *expression) const;

  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  retainedValueBorrowDependencySet(const SemanticType &type,
                                   const ExprPtr &expression);

  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  payloadBorrowDependencySet(const Call &call,
                             const EnumeratorRecord &enumerator);
  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  selectedPayloadReferenceDependencies(
      const ResolvedPayloadPatternInfo &pattern,
      const PayloadBindingInfo &binding,
      const SemanticBorrowDependencySet &source);
  [[nodiscard]] std::optional<SemanticBorrowDependencySet>
  joinedBorrowDependencySets(
      const std::optional<SemanticBorrowDependencySet> &left,
      const std::optional<SemanticBorrowDependencySet> &right) const;
  void invalidateBorrowDependencySet(const SemanticPlace &place);

  // A concrete carrier may wrap its one direct reference in ordinary nominal
  // fields. The complete declaration path is the dependency identity; an
  // aggregate with two paths is not a one-owner carrier.
  [[nodiscard]] std::optional<StoredReferencePath>
  storedReferencePath(const SemanticType &type) const;

  [[nodiscard]] std::optional<std::size_t> storedCarrierConstructorParameter(
      const SemanticType &type, const ConstructorInfo &constructor,
      std::span<const SemanticType> parameterTypes) const;

  [[nodiscard]] std::vector<std::size_t> storedCarrierConstructorParameters(
      const SemanticType &type, const ConstructorInfo &constructor,
      std::span<const SemanticType> parameterTypes) const;

  [[nodiscard]] bool
  isDirectStoredReferenceType(const SemanticType &type) const;

  [[nodiscard]] std::optional<SemanticType>
  storedReferenceReferent(const SemanticType &type) const;

  [[nodiscard]] bool isBorrowReturningType(const SemanticType &type) const;
  // RFC 0003 M6: a value may hold a borrow that no stored-reference field
  // path describes, such as an element in storage a type argument names.
  [[nodiscard]] bool holdsOpaqueBorrows(const SemanticType &type) const;
  // With `access`, only an opaque borrow of that permission counts.
  [[nodiscard]] bool
  holdsOpaqueBorrows(const SemanticType &type,
                     std::vector<SemanticType> &visiting,
                     std::optional<AccessMode> access = std::nullopt) const;
  [[nodiscard]] bool
  computeHoldsOpaqueBorrows(const SemanticType &type,
                            std::vector<SemanticType> &visiting,
                            std::optional<AccessMode> access) const;
  // Whether an elided opaque result of a method of `owner` borrows the
  // receiver, rather than relaying what the receiver holds.
  [[nodiscard]] bool elidedOpaqueBorrowsReceiver(ClassId owner) const;
  // A by-value result whose borrows the result contract must name: one with
  // stored-reference paths, or one that holds opaque borrows.
  [[nodiscard]] bool isBorrowCarryingResult(const SemanticType &type) const;
  // A borrowing result's primary permission: a carrier's borrowAccess, or
  // the strongest permission of the borrows an opaque result holds.
  [[nodiscard]] AccessMode resultBorrowAccess(const SemanticType &type) const;
  [[nodiscard]] bool isConditionalBorrowResult(const SemanticType &type) const;

  [[nodiscard]] FunctionReturnBorrowSummary functionReturnBorrowSummary(
      const SemanticType &returnType,
      const std::vector<SemanticType> &parameterTypes, ClassId ownerClass,
      bool staticMember, IntrinsicKind intrinsic,
      std::optional<std::size_t> exactReturnParameter = std::nullopt,
      bool allowReadOnlyReferenceReborrow = false,
      const FunctionDecl *declaration = nullptr) const;

  void applyFunctionReturnBorrowSummary(CallableCandidate &function) const;

  // An explicit result-region contract on a generic-result declaration binds
  // the instances whose substituted result is a checked reference: the named
  // parameter, or the one eligible element of the named final pack, owns it.
  void resolveGenericReturnBorrowContract(const FunctionInfo &declaration,
                                          FunctionInfo &instance);
  struct GenericReturnBorrowContract {
    BorrowOriginKind origin = BorrowOriginKind::None;
    std::size_t parameter = 0;
    // Every supplying parameter of an explicit multi-supplier lifetime
    // contract (RFC 0004); empty for a single origin.
    std::vector<std::size_t> parameters;
    AccessMode access = AccessMode::ReadOnly;
    bool ambiguous = false;
    bool missing = false;
  };
  // RFC 0004: the result contract a declaration writes in lifetime syntax.
  struct ExplicitLifetimeResult {
    enum class Kind { None, This, Static, Region };
    Kind kind = Kind::None;
    std::string region;
    // The region is a binder of the enclosing class: a stored region.
    bool classBinder = false;
    // A class binder that some field (or a base) of the class may store.
    // When none does, only the parameters written in it supply the result.
    bool classStoresRegion = false;
    // Expanded parameter positions whose written regions supply the result.
    // For a by-value result naming several regions, the union of theirs.
    std::vector<std::size_t> parameters;
    // Each region a by-value result names, as `Pair<a, b>` names `a` and
    // `b`, with the expanded positions that supply that region alone. Holds
    // only `region` when the result names one region, and also when a class
    // binder, `this`, `static` or `_` appears among several (the first
    // region then decides the whole contract).
    std::vector<std::pair<std::string, std::vector<std::size_t>>>
        regionParameters;
  };
  [[nodiscard]] ExplicitLifetimeResult
  explicitLifetimeResult(const FunctionDecl &syntax,
                         std::span<const SemanticType> parameterTypes,
                         ClassId ownerClass) const;
  // What supplies each region a by-value result writes, in the order the
  // result writes them: `static` or `this`, or else the expanded parameter
  // positions carrying that region. `Pair<a, b> make(int&<a> x, int&<b> y)`
  // gives {0}, {1} and `Pair<b, a>` over the same parameters {1}, {0}.
  // Empty when the result is a reference, or names `_` or a class binder,
  // whose suppliers are not written as parameter positions.
  struct ResultRegionSupplier {
    std::string fixed; // `static` or `this`; empty for parameters
    std::vector<std::size_t> parameters;
  };
  [[nodiscard]] std::optional<std::vector<ResultRegionSupplier>>
  resultRegionLayout(const FunctionDecl &syntax,
                     std::span<const SemanticType> parameterTypes,
                     ClassId ownerClass) const;
  // The region, in the written result's own names, that a stored reference
  // path of a by-value result belongs to: read through each carrier field's
  // lifetime arguments from the class the result names. Empty when the walk
  // cannot name it (an elided slot, a type parameter or a capture).
  [[nodiscard]] std::optional<std::string>
  storedPathResultRegion(const TypeRef &written, const SemanticType &result,
                         std::span<const StoredField> fields,
                         bool referent = false) const;
  // A result written with a region.
  [[nodiscard]] static bool
  hasExplicitBorrowContract(const FunctionDecl &syntax);
  // Whether a region the function binds names its still-symbolic pack as a
  // supplier of the result, as in `R&<a> invoke<lifetime a>(Args<a>... args)`.
  [[nodiscard]] bool
  packSuppliesResultRegion(const FunctionInfo &function) const;
  // Whether a callable pattern method's result, as this instance types it,
  // borrows from its invocation lanes (see callablePatternResultPack).
  [[nodiscard]] bool
  patternResultContract(const FunctionDecl &syntax,
                        const SemanticType &returnType) const;
  // A method of a class matched by a callable pattern `R(Args...)` whose
  // result is that pattern's result and whose final pack is its `Args`:
  // the invocation lanes supply the result. Returns the pack's position.
  [[nodiscard]] std::optional<std::size_t>
  callablePatternResultPack(const FunctionDecl &syntax) const;
  [[nodiscard]] std::optional<std::size_t>
  callablePatternResultPack(const FunctionDecl &syntax,
                            ClassId ownerClass) const;
  // The same rule for any callable written in the class: a lambda whose
  // result and final pack repeat the pattern's (`-> R&<r>`, `Args...`).
  [[nodiscard]] std::optional<std::size_t>
  callablePatternResultPack(const TypeRef &result,
                            std::span<const Parameter> parameters,
                            ClassId ownerClass) const;
  // RFC 0004 declaration rules: every region a signature names is bound
  // (GTI-S2128), and a result region a function binds has a supplying
  // parameter (GTI-S2127).
  void validateSignatureRegions(const FunctionDecl &syntax,
                                const FunctionInfo &function);
  // A method result in one class region cannot return a receiver field
  // written in another (GTI-S2127).
  void validateReturnedFieldRegion(const FunctionDecl &syntax, ClassId owner,
                                   const ExprPtr &value);
  // The `outlives` relations a declaration states, directly or through named
  // concepts (alternatives excluded: none is guaranteed).
  [[nodiscard]] std::vector<std::pair<std::string, std::string>>
  declaredOutlives(const FunctionDecl &syntax) const;
  [[nodiscard]] std::vector<std::pair<std::string, std::string>>
  declaredOutlives(const std::optional<RequiresClause> &clause) const;
  // Which inputs a signature's written lifetimes let it store in another.
  [[nodiscard]] std::vector<DeclaredStore>
  declaredStores(const FunctionDecl &syntax, ClassId ownerClass) const;
  // As above for a constructor, whose object under construction is its
  // mutable receiver.
  [[nodiscard]] std::vector<DeclaredStore>
  declaredStores(const ConstructorDecl &syntax, ClassId ownerClass) const;
  [[nodiscard]] std::vector<DeclaredStore>
  declaredStores(std::span<const Parameter> parameters,
                 std::span<const GenericParameter> genericParameters,
                 const std::optional<RequiresClause> &requiresClause,
                 ClassId ownerClass, bool receiver, bool mutableReceiver) const;
  // Reference parameters whose referent a written result region never names
  // (FunctionInfo::storedOnlyResultParameters).
  [[nodiscard]] std::vector<std::size_t>
  storedOnlyResultParameters(const FunctionDecl &syntax) const;
  [[nodiscard]] std::vector<BorrowedFieldOrigin>
  referenceResultSuppliers(const FunctionDecl &syntax,
                           const FunctionInfo &function);
  // The relations named lifetime concepts in a clause state.
  [[nodiscard]] std::vector<std::pair<std::string, std::string>>
  namedOutlives(const RequiresClause &clause) const;
  // A clause's `outlives` relations in disjunctive normal form: one
  // conjunction per alternative (exactly one when the clause has no `||`).
  [[nodiscard]] std::vector<std::vector<std::pair<std::string, std::string>>>
  declaredOutlivesAlternatives(
      const std::optional<RequiresClause> &clause) const;
  // RFC 0004: a conformance operation's parameter regions are the concept
  // operation's after the head substitutes the concept's parameters, and
  // its lifetime requirements are implied by the concept operation's and
  // the block's (Rust's impl-versus-trait rule). Returns the failure.
  [[nodiscard]] std::optional<std::string> conformanceOperationLifetimeFailure(
      const ConformanceDecl &block, const ConceptDecl &conceptDecl,
      const FunctionDecl &declared, const FunctionDecl &written) const;
  // An associated type is well formed under the block head's implied bounds
  // and declared relations: it cannot require a block type parameter to
  // outlive a region the head does not establish (GTI-S2127).
  void validateConformanceAssociatedRegions(const ConformanceTypeCheck &check);
  // In a class with explicit lifetime binders, a field written in region R
  // is bound only from a constructor parameter written in R (GTI-S2127).
  void validateConstructorFieldRegions(const ConstructorDecl &constructor,
                                       const ClassDecl &owner);
  // A returned call whose result region several caller regions supply lives
  // as long as the shortest; each must outlive the declared result region.
  const Symbol *regionExpressionSymbol(const Variable &variable);
  // A region a borrowed value must outlive other than the declared reference
  // result's: a region argument of a returned carrier, or of a field the
  // receiver stores the value in.
  // `bound`: a region a local, an assigned place or an explicit region
  // argument writes, outliving the body. `calleeRegion`: the region of the
  // flowing call's result that meets `region`, when not its first.
  struct RegionDemand {
    std::string region;
    bool stored = false;
    bool bound = false;
    std::optional<Token> calleeRegion;
  };
  // A lambda whose written result names a region of the function it is
  // written in: its own parameters supply the result, while the enclosing
  // function's region parameters and requires clause name and relate the
  // regions.
  struct LambdaRegionScope {
    const Lambda &lambda;
    const FunctionDecl &enclosing;
    [[nodiscard]] const std::vector<Parameter> &parameters() const {
      return lambda.parameters();
    }
    [[nodiscard]] const TypeRef &returnType() const {
      return lambda.returnType();
    }
    [[nodiscard]] std::vector<GenericParameter> lifetimeParameters() const {
      return enclosing.lifetimeParameters();
    }
    [[nodiscard]] const std::optional<RequiresClause> &requiresClause() const {
      return enclosing.requiresClause();
    }
  };
  // The lambda whose body is being analyzed, when its written result names
  // a region of the enclosing function.
  [[nodiscard]] std::optional<LambdaRegionScope> lambdaRegionScope() const;
  // `Declaration` is the FunctionDecl or ConstructorDecl whose parameters
  // and requires clause name the regions, or a LambdaRegionScope
  // (explicitly instantiated for each).
  template <class Declaration>
  bool validateReturnedCallRegion(const Declaration &syntax,
                                  const ExprPtr &value,
                                  std::vector<const Expr *> visited = {},
                                  const RegionDemand *demand = nullptr) {
    return validateRegionFlow(syntax, value.get(), std::move(visited), demand);
  }
  template <class Declaration>
  bool validateRegionFlow(const Declaration &syntax, const Expr *value,
                          std::vector<const Expr *> visited = {},
                          const RegionDemand *demand = nullptr);
  // A carrier returned, stored in a field of the receiver, bound to a
  // written local, assigned, or passed where a written type binds it: each
  // reference the constructor (or the returning call) takes in one of the
  // class's regions must outlive the region the written type gives it
  // (GTI-S2127), as a returned reference must outlive the result's region.
  template <class Declaration>
  void validateConstructedRegions(const Declaration &syntax,
                                  const ExprPtr &value, const TypeRef &written,
                                  bool stored,
                                  std::vector<const Expr *> visited = {}) {
    validateConstructedFlow(syntax, value.get(), written, stored,
                            std::move(visited), false);
  }
  template <class Declaration>
  void validateConstructedFlow(const Declaration &syntax, const Expr *value,
                               const TypeRef &written, bool stored,
                               std::vector<const Expr *> visited, bool bound);
  // The expressions whose value a place receives from `expression`: through
  // parentheses, an explicit move, a comma's right operand and both arms of
  // a conditional.
  std::vector<const Expr *> regionFlowSources(const Expr *expression) const;
  // The regions a body names: its own and, in a method, its class's.
  template <class Declaration>
  std::vector<std::string> bodyRegionNames(const Declaration &syntax) const;
  // Coercions to a written region outside returns and receiver stores: a
  // local's written type, an assignment's target type, a call's explicit
  // region arguments and the element type a receiver's written type binds.
  void validateBoundRegions(const VariableDecl &declaration);
  void validateAssignedRegions(const Assign &assign, const Symbol *target);
  void validateCallRegionCoercions(const Call &call);
  // Calls whose explicit region arguments validateCallRegionCoercions has
  // already checked, so a return or store of them does not report again.
  std::unordered_set<const Expr *> explicitRegionCalls;
  // The values assigned so far to each local carrier, which a return of the
  // local also returns.
  std::unordered_map<const VariableDecl *, std::vector<const Expr *>>
      localCarrierAssignments;
  // Constructors GTI-S2045 rejects for not binding a borrowed field from an
  // exact parameter; their field initializers are not checked again.
  std::unordered_set<const ConstructorDecl *> unboundBorrowConstructors;
  // The lambda a call invokes: written in place, or through a local in scope.
  const Lambda *calledLambda(const Call &call);
  // A result in a region the class stores is supplied by the references the
  // receiver stores in that region, never by storage the receiver owns or a
  // reference stored in another region (GTI-S2127).
  void validateReturnedReceiverRegion(const FunctionDecl &syntax, ClassId owner,
                                      const ExprPtr &value);
  // `requires outlives<T, r>` on a callee: the type bound to T must outlive
  // r in the caller, by a declared or implied bound (GTI-S2127).
  void validateCallTypeOutlives(const Call &call, const FunctionDecl &callee);
  [[nodiscard]] std::string callerRegionOf(const FunctionDecl &caller,
                                           const ExprPtr &argument);
  [[nodiscard]] std::string callerRegionOf(std::span<const Parameter> caller,
                                           const ExprPtr &argument);
  // A call proves each relation its callee requires in the caller's regions
  // (GTI-S2127).
  void validateCallLifetimeRequirements(const FunctionDecl &callee,
                                        std::span<const ExprPtr> arguments,
                                        const Token &site);
  void validateCallLifetimeRequirements(
      std::vector<std::pair<std::string, std::string>> required,
      std::span<const Parameter> parameters,
      const std::vector<const ExprPtr *> &arguments, const Token &site,
      const std::vector<std::pair<std::string, std::string>> *substitution =
          nullptr);
  // RFC 0004: a written use of a patterned primary must supply the regions
  // its pattern fixes, and a written construction substitutes its class
  // lifetime arguments into the constructor's parameter regions.
  void validateWrittenPatternRegions(const TypeRef &use, const Token &site);
  void validateWrittenConstructionRegions(const VariableDecl &declaration);
  // RFC 0004 written regions of a value: what the written types it is read
  // or built from say each reference it carries may live for. A value lives
  // no longer than every region listed at a position; an empty list knows
  // nothing about that position.
  struct WrittenRegionTree {
    bool known = false;
    std::string name; // last segment of the written type's name
    std::vector<std::string> reference;
    std::vector<std::vector<std::string>> lifetimes;
    std::vector<WrittenRegionTree> types;
  };
  using WrittenRegionBindings =
      std::vector<std::pair<std::string, std::vector<std::string>>>;
  using WrittenTypeBindings =
      std::vector<std::pair<std::string, WrittenRegionTree>>;
  // The body whose written regions are in scope: its parameters, its
  // binders and the class's, and the relations it may assume (declared in
  // each `||` alternative, plus those its signature's types imply).
  struct WrittenRegionContext {
    std::vector<const Parameter *> parameters;
    WrittenRegionBindings scope;
    std::vector<std::vector<std::pair<std::string, std::string>>> alternatives;
  };
  [[nodiscard]] std::optional<WrittenRegionContext> writtenRegionContext();
  [[nodiscard]] WrittenRegionTree
  writtenTypeRegions(const TypeRef &type,
                     const WrittenRegionBindings &lifetimes,
                     const WrittenTypeBindings &types) const;
  [[nodiscard]] WrittenRegionTree
  writtenValueRegions(const WrittenRegionContext &context, const Expr *value,
                      std::size_t depth = 0);
  [[nodiscard]] WrittenRegionTree
  writtenFieldRegions(const WrittenRegionContext &context, const Expr &object,
                      const Token &field, std::size_t depth);
  // Binds a member's class binders and type parameters from its receiver's
  // written regions; false when the receiver's class is not `owner`.
  bool bindReceiverRegions(const WrittenRegionContext &context,
                           const Expr &receiver, ClassId owner,
                           WrittenRegionBindings &lifetimes,
                           WrittenTypeBindings &types, std::size_t depth);
  // Binds callee binders from written lifetime arguments; `infer` also
  // binds the others from the arguments' written regions.
  void bindCallRegions(const WrittenRegionContext &context,
                       const std::vector<GenericParameter> &binders,
                       std::span<const Parameter> parameters,
                       const std::vector<TypeRef> &written,
                       std::span<const ExprPtr> arguments, bool infer,
                       WrittenRegionBindings &lifetimes, std::size_t depth);
  [[nodiscard]] bool writtenRegionOutlives(const WrittenRegionContext &context,
                                           const std::string &longer,
                                           const std::string &shorter) const;
  // The first region of `value` that does not outlive the region `target`
  // requires at the same position: {value region, target region}.
  [[nodiscard]] std::optional<std::pair<std::string, std::string>>
  writtenRegionMismatch(const WrittenRegionContext &context,
                        const WrittenRegionTree &value,
                        const WrittenRegionTree &target) const;
  // A written region a value holds must outlive the written region of the
  // place it flows into: a constructor, method or function parameter, a
  // field it is assigned to, a declared local or the result (GTI-S2127).
  // Passive comparison data only; a mismatch/unknown never becomes permission.
  void observeProjectedStore(const Expr &expression);
  void validateWrittenRegionFlow(const Expr &expression);
  void validateWrittenDeclarationRegions(const VariableDecl &declaration);
  void validateWrittenReturnRegions(const ExprPtr &value);
  // Whether the construction recorded for this expression selects a
  // constructor that keeps an argument's referent in the new object through
  // a declared store, as `Idx(int&<a> x) { this.items.push_back(...); }`.
  [[nodiscard]] bool constructionKeepsArgumentReferent(const Expr &call) const;
  // Reports allocating or raw-constructing such an object (GTI-S2045).
  void reportAllocatedConstructorStore(const Token &at);
  // A receiver written with class lifetime arguments substitutes them into
  // the selected method's parameter regions.
  void validateReceiverCallRegions(const Expr &receiver,
                                   const FunctionDecl &callee,
                                   std::span<const ExprPtr> arguments,
                                   const Token &site);
  // The single parameter an explicit result contract names, either spelling.
  [[nodiscard]] std::optional<std::size_t>
  declaredContractParameter(const FunctionDecl &syntax,
                            const SemanticType &returnType,
                            std::span<const SemanticType> parameterTypes) const;
  // RFC 0004 elision of a free function result written as a bare type
  // parameter: per declared parameter, whether its written type mentions it.
  [[nodiscard]] static std::optional<std::vector<bool>>
  typeParameterResultSuppliers(const FunctionInfo &function);
  // Narrows an unannotated base result origin to those suppliers, and one
  // whose declared type holds borrows only through type parameters to the
  // inputs `declared` writes in them.
  void narrowToTypeParameterSuppliers(FunctionInfo &function,
                                      const FunctionInfo &declared) const;
  // RFC 0004: whether an unannotated free or static function's carrier result
  // that no input can supply is implicitly `static`.
  [[nodiscard]] bool
  implicitStaticCarrierResult(const SemanticType &returnType,
                              const std::vector<SemanticType> &parameterTypes,
                              ClassId ownerClass, bool staticMember,
                              IntrinsicKind intrinsic) const;
  // RFC 0004 elision: the complete contract a signature alone implies.
  [[nodiscard]] std::optional<FunctionBorrowDependencySummary>
  signatureCompleteReturnBorrow(
      const FunctionInfo &function, ReceiverMutability receiverMutability,
      const SemanticType &concreteReceiver = SemanticType::Unknown);
  // The parser's lifetime name resolution for the units this analysis owns:
  // unknown region names are reported, and with tooling occurrences each
  // binder becomes a lifetime symbol its uses reference.
  void recordLifetimeNames(const Program &program);
  // Constructor parameters whose written types name a region the class binds.
  // Empty when the class declares no regions: the inferred model applies.
  [[nodiscard]] std::vector<std::size_t>
  constructorLifetimeSuppliers(const ClassDecl &owner,
                               const ConstructorDecl &constructor) const;
  // The contract an explicit result region selects for one substitution of a
  // generic-result declaration: None when the substituted result is not a
  // checked reference or conditional reference-bearing result, otherwise the
  // named parameter or the one eligible element of the named final pack, by
  // expanded parameter position.
  [[nodiscard]] GenericReturnBorrowContract
  genericReturnBorrowContract(const FunctionDecl &syntax,
                              const SemanticType &returnType,
                              std::span<const SemanticType> parameterTypes,
                              ClassId ownerClass, bool staticMember) const;
  void reportMissingLambdaReturnBorrowSummary(
      const Lambda &lambda, const FunctionReturnBorrowSummary &summary);
  // Whether the selected callable of this call (a lambda value or function
  // item) publishes a result-origin contract its reference result relays.
  [[nodiscard]] bool callableResultOriginContract(const Call &call) const;
  void reportMissingFunctionReturnBorrowSummary(const FunctionDecl &function,
                                                const FunctionInfo &info);

  [[nodiscard]] AccessMode borrowAccess(const SemanticType &type) const;

  [[nodiscard]] bool nestsBorrowedState(const SemanticType &type) const;

  [[nodiscard]] bool
  composedCarrierPaths(std::span<const StoredReferencePath> paths) const;
  [[nodiscard]] bool isBorrowedCarrierReference(const SemanticType &type) const;

  [[nodiscard]] static bool isDirectOwnerType(const SemanticType &type);

  [[nodiscard]] bool runtimeObjectLayoutType(const SemanticType &type) const;

  [[nodiscard]] IntrinsicKind
  trustedIntrinsicKind(SourceUnitId sourceUnit,
                       const std::vector<std::string> &scope,
                       std::string_view name) const;

  [[nodiscard]] SynchronizationOperation
  trustedSynchronizationOperation(SourceUnitId sourceUnit,
                                  const std::vector<std::string> &scope,
                                  std::string_view name) const;

  [[nodiscard]] std::optional<CallableCandidate>
  intrinsicCandidate(const ExprPtr &callee) const;

  [[nodiscard]] IntrinsicKind resolvedIntrinsicKind(const Call &call) const;

  [[nodiscard]] static const Variable *movedVariable(const ExprPtr &expression);

  // GTI-S2003 for a return whose value would be copied although its type is
  // move-only: a named local or parameter is told to move explicitly.
  void reportMoveOnlyReturnCopy(const ExprPtr &value,
                                const SemanticType &valueType);

  enum class ImplicitReturnMoveStatus {
    NotEligible,
    Moved,
    Invalid,
  };

  [[nodiscard]] ImplicitReturnMoveStatus
  analyzeImplicitReturnMove(const ExprPtr &expression,
                            const SemanticType &returnType,
                            const SemanticType &valueType);

  [[nodiscard]] const ExprPtr *
  operatorBorrowSource(const ExprPtr &expression,
                       const ResolvedOperatorInfo &resolved) const;
  [[nodiscard]] const ExprPtr *
  operatorBorrowSource(const Expr *expression,
                       const ResolvedOperatorInfo &resolved) const;

  [[nodiscard]] const ExprPtr *
  storedBorrowSource(const ExprPtr &expression) const;
  [[nodiscard]] const ExprPtr *storedBorrowSource(const Expr *expression) const;
  [[nodiscard]] const ExprPtr *
  awaitedBorrowSource(const Expr *expression) const;

  [[nodiscard]] const Symbol *
  resolvedBorrowVariable(const Variable &variable) const;

  [[nodiscard]] std::vector<SemanticLoanDependency>
  storedBorrowDependencies(const ExprPtr &expression);
  [[nodiscard]] std::vector<SemanticLoanDependency>
  storedBorrowDependencies(const Expr *expression);
  [[nodiscard]] std::vector<SemanticLoanDependency>
  storedBorrowDependencies(const AnalyzedCallArgument &argument);

  [[nodiscard]] const Variable *
  borrowedOwnerVariable(const ExprPtr &expression) const;
  [[nodiscard]] const Variable *
  borrowedOwnerVariable(const Expr *expression) const;

  [[nodiscard]] const Variable *
  borrowedOwnerVariable(const ExprPtr &expression,
                        std::unordered_set<const Expr *> &visiting) const;
  [[nodiscard]] const Variable *
  borrowedOwnerVariable(const Expr *expression,
                        std::unordered_set<const Expr *> &visiting) const;

  [[nodiscard]] const Variable *
  directStorageVariable(const ExprPtr &expression) const;

  [[nodiscard]] std::optional<RetainedDependencySource>
  retainedDependencySource(const ExprPtr &expression) const;
  [[nodiscard]] std::optional<RetainedDependencySource>
  retainedDependencySource(const Expr *expression) const;

  [[nodiscard]] std::optional<SemanticLoanDependency>
  projectedStoredDependency(const BindingDependency &loan,
                            std::span<const PlaceProjection> projections) const;

  [[nodiscard]] SemanticLoanPlace loanPlace(SemanticPlace place);

  [[nodiscard]] SemanticLoanPlace
  loanPlace(const BorrowOriginPlace &place) const;

  [[nodiscard]] SemanticLoanPlace loanPlace(const ExprPtr &expression);
  [[nodiscard]] SemanticLoanPlace loanPlace(const Expr *expression);

  // A selected stored reference has one runtime address but may retain
  // several possible external owners after a control-flow join. Snapshot
  // those origins at access evaluation; never choose its first dependency.
  [[nodiscard]] std::optional<std::vector<SemanticLoanDependency>>
  selectedReferenceDependencies(const SemanticPlace &place) const;
  // Prove an external referent through exact checked entry paths and parent
  // edges; a non-storage-protecting dependency is not itself lifetime proof.
  [[nodiscard]] bool
  hasCheckedExternalBorrowOrigin(const SemanticLoanDependency &dependency);

  [[nodiscard]] std::vector<SemanticLoanPlace>
  loanPlaces(const SemanticPlace &place);

  [[nodiscard]] std::vector<SemanticLoanPlace>
  loanPlaces(const ExprPtr &expression, bool transient = false);

  [[nodiscard]] bool isUnionMember(SymbolId field) const {
    return unionMemberSymbols.contains(field);
  }
  [[nodiscard]] UnionMemberQuery unionMemberQuery() const {
    return [this](SymbolId field) { return isUnionMember(field); };
  }
  [[nodiscard]] bool loanPlacesOverlap(const SemanticLoanPlace &left,
                                       const SemanticLoanPlace &right) const;

  [[nodiscard]] BindingDependencyRef
  accessDependency(const SemanticPlace &place) const;

  [[nodiscard]] BindingDependencyRef
  accessDependency(const ExprPtr &expression) const;

  void
  validateMutableCallArgumentLoans(std::span<const SemanticType> parameterTypes,
                                   std::span<const ExprPtr> arguments,
                                   const Token &location);

  struct TransientBorrowProduction {
    SemanticLoanPlace place;
    AccessMode access = AccessMode::ReadOnly;
    bool globalStorage = false;
    bool retainsValueCarrier = false;
    // With retainsValueCarrier: whether the cleanup of a temporary carrier
    // retaining this loan may still use the borrowed storage when the full
    // expression ends. Unproven is true.
    bool cleanupMayUseLoan = true;
  };

  [[nodiscard]] std::optional<TransientBorrowProduction>
  transientBorrowProduction(const ExprPtr &expression);
  [[nodiscard]] std::optional<TransientBorrowProduction>
  transientBorrowProduction(const Expr *expression);

  [[nodiscard]] SemanticLoanPlace transientLoanPlace(const ExprPtr &expression);

  [[nodiscard]] SemanticLoanPlace retainedLoanPlace(const ExprPtr &expression);
  [[nodiscard]] SemanticLoanPlace retainedLoanPlace(const Expr *expression);
  [[nodiscard]] const ExprPtr *
  storedArgumentShell(const Expr *expression) const;
  [[nodiscard]] bool receiverStorageBorrow(const ExprPtr &expression) const;
  [[nodiscard]] bool receiverStorageBorrow(const Expr *expression) const;

  static const ExprPtr *operatorReceiverExpression(const ExprPtr &expression);

  static void appendUniquePlace(std::vector<SemanticLoanPlace> &places,
                                SemanticLoanPlace place);

  void appendLoanPlaces(std::vector<SemanticLoanPlace> &places,
                        const SemanticPlace &place);

  void appendLoanPlaces(std::vector<SemanticLoanPlace> &places,
                        const ExprPtr &expression, bool transient = false);

  void appendTransientMutationPlaces(const ExprPtr &expression,
                                     std::vector<SemanticLoanPlace> &places);

  void appendTransientReadPlaces(
      const ExprPtr &expression, std::vector<SemanticLoanPlace> &places,
      std::vector<TransientBorrowProduction> &productions);

  [[nodiscard]] bool reportCommaTransientConflict(const ExprPtr &expression,
                                                  const Token &location);

  void validateSequencedTransientLoans(const ExprPtr &left,
                                       const ExprPtr &right,
                                       const Token &location);

  // Whether cleanup of the temporary that `expression` produces may use a
  // borrow the temporary carries. An unknown or still-generic type may.
  [[nodiscard]] bool temporaryCleanupMayUseLoan(const Expr *expression) const;
  // Whether `expression` completes to a built-in scalar value, which holds
  // no reference, view or other borrow.
  [[nodiscard]] bool
  completesToBorrowFreeScalar(const ExprPtr &expression) const;
  // Whether the temporary `expression` produces may keep a borrow that its
  // own cleanup uses: its cleanup runs code and its type could hold a
  // borrow. A temporary whose borrow no production records still counts, so
  // an unresolved or still-generic type does.
  [[nodiscard]] bool
  temporaryMayRetainBorrowForCleanup(const Expr *expression) const;
  // Set while appendTransientReadPlaces collects an operand whose
  // temporaries are probed with temporaryMayRetainBorrowForCleanup.
  bool *transientCleanupProbe = nullptr;

  [[nodiscard]] bool validateForeignStorageBorrow(const ExprPtr &expression);
  // A checked reference to a raw pointer borrows a GTI pointer slot. An
  // element of a fixed pointer array or a field of a native record or union
  // holds a native pointer object the reference cannot represent.
  [[nodiscard]] bool
  validateNativePointerSlotBorrow(const ExprPtr &expression,
                                  const SemanticType &reference);

  void validateCallPlaceExclusivityImpl(
      std::span<const SemanticType> parameterTypes,
      std::span<const ExprPtr *> arguments, const Token &location,
      std::optional<SemanticLoanPlace> receiver = std::nullopt,
      AccessMode receiverAccess = AccessMode::ReadOnly,
      bool transientReceiver = false,
      std::span<const SemanticLoanPlace> receiverOrigins = {});

  void validateCallPlaceExclusivity(
      std::span<const SemanticType> parameterTypes,
      std::span<const ExprPtr> arguments, const Token &location,
      std::optional<SemanticLoanPlace> receiver = std::nullopt,
      AccessMode receiverAccess = AccessMode::ReadOnly,
      bool transientReceiver = false,
      std::span<const SemanticLoanPlace> receiverOrigins = {});

  void beginLoanFlowLoop(const Stmt &statement);

  void endLoanFlowLoop();

  // `carrier` now holds the summary another binding of this body formed (a
  // copy, a move, or a view of the same dependent text).
  void shareBindingDependency(BindingDependencyRef loan, Symbol &carrier);

  // A retained borrow of foreign storage has no GTI owner lifetime. Reports
  // GTI-S2054 at the borrow's origin and returns false; needs no loan record.
  [[nodiscard]] bool validateRetainedBorrowOwner(const SemanticLoanPlace &place,
                                                 const Expr *origin);

  // A selected payload reference can be reborrowed only at its own referent:
  // a projected or consuming alias has no exact checked address and
  // dependency transfer yet. Reports GTI-S2054 and returns false; marks an
  // accepted same-referent reborrow selected. Reads binding facts only.
  [[nodiscard]] bool validateSelectedReferenceReborrow(Symbol &carrier,
                                                       const Expr *expression);

  // Whether this body formed the summary (it may share it between its
  // bindings); an enclosing body's summary stays with that body's bindings.
  [[nodiscard]] bool formedInThisBody(const BindingDependency *summary) const {
    return summary != nullptr && summary->body == loanFlow.body;
  }

  // Replaces the summary `carrier` just formed by a refined value, before
  // anything else has read it.
  template <typename Refine>
  void refineBindingDependency(Symbol &carrier, BindingDependencyRef &formed,
                               Refine &&refine) {
    if (!formed)
      return;
    BindingDependency value = *formed;
    refine(value);
    formed = std::make_shared<const BindingDependency>(std::move(value));
    carrier.retainedDependency = formed;
  }

  BindingDependencyRef formBindingDependency(
      Symbol &carrier, SymbolId carrierSymbol, BindingDependencyKind kind,
      const Expr *origin, SemanticLoanPlace place, SymbolId owner,
      bool receiverOrigin, AccessMode access, bool protectsStorage,
      BindingDependencyRef parent = {}, bool entry = false,
      std::vector<SymbolId> designatedFields = {},
      std::vector<BorrowDependencyCondition> conditions = {});

  void recordParameterEntryDependency(const Parameter &parameter);
  BindingDependencyRef
  recordStoredEntryDependency(Symbol &carrier, SymbolId carrierSymbol,
                              const SemanticType &type, bool receiver,
                              const Stmt *declaration = nullptr,
                              bool environmentOwned = false);

  void recordRetainedBorrow(const VariableDecl &binding,
                            const ExprPtr &expression);
  void recordRetainedBorrow(const VariableDecl &binding,
                            const Expr *expression);

  // When a later use keeps the fallthrough path live, an earlier nested
  // conditional may still end the loan on a sibling path that terminates.
  // Collect only those terminating-path endpoints; reachable fallthrough paths
  // deliberately retain the loan for their continuation.

  // An arm endpoint must run on every fallthrough path that reaches the
  // enclosing join. A nested if can therefore either end the loan at its own
  // merge, or recursively end it on both of its arms when a conflict occurs
  // before that merge. Loops and switch edges remain conservative.

  void finalizeLoanFlow();

  void dropBindingDependency(Symbol &carrier);

  [[nodiscard]] bool isThreadHandleType(const SemanticType &type) const;

  [[nodiscard]] std::optional<SemanticType>
  threadHandleResultType(const SemanticType &type) const;

  [[nodiscard]] bool isTransferableThreadResult(const SemanticType &type) const;

  [[nodiscard]] std::optional<ResolvedThreadTaskEntry>
  exactThreadTaskEntry(const SemanticType &type,
                       const SemanticType &resultType);

  [[nodiscard]] bool isExactThreadTaskType(const SemanticType &type,
                                           const SemanticType &resultType);

  void analyzeThreadIntrinsicCall(const Call &expr,
                                  const CallableCandidate &declaration);

  void analyzeThreadScopeCall(const Call &expr);

  void analyzeAtomicIntrinsicCall(const Call &expr,
                                  const CallableCandidate &declaration);

  void analyzeMutexIntrinsicCall(const Call &expr,
                                 const CallableCandidate &declaration);

  void analyzeSourceLocationIntrinsicCall(const Call &expr,
                                          const CallableCandidate &declaration);

  void analyzeIntrinsicCall(const Call &expr,
                            const CallableCandidate &declaration);
  void noteCaptureConsumption(const Symbol &symbol);
  void analyzeMoveCall(const Call &expr,
                       const CallableCandidate *declaration = nullptr,
                       bool immediateReceiver = false);
  std::unordered_set<const Call *> designatedMoves;

  void
  analyzeIntegerArithmeticIntrinsicCall(const Call &expr,
                                        const CallableCandidate &declaration);

  void analyzeUniqueOwnerIntrinsicCall(const Call &expr,
                                       IntrinsicKind intrinsic);
  void analyzeRestoringIntrinsicCall(const Call &expr, IntrinsicKind intrinsic);
  void analyzeSharedOwnerIntrinsicCall(const Call &expr,
                                       const CallableCandidate &declaration);

  void analyzePolymorphicStorageIntrinsicCall(const Call &expr,
                                              IntrinsicKind intrinsic);
  void analyzeReferenceErasureCall(const Call &expr, IntrinsicKind intrinsic);
  void analyzeFunctionPointerCall(const Call &expr, IntrinsicKind intrinsic);
  [[nodiscard]] bool
  inlinePolymorphicPayload(const SemanticType &model,
                           const SemanticType &interface) const;
  void analyzeOptionalStorageIntrinsicCall(const Call &expr,
                                           IntrinsicKind intrinsic);

  // The identity-bound public logical-size check (P-STORAGE-01): two
  // uint64_t scalars — the index and the logical size — with a void
  // result; the only effect is the defined index_out_of_bounds failure.
  void analyzeStorageBoundsCheckCall(const Call &expr);

  [[nodiscard]] static bool isStorageElementType(const SemanticType &type);
  [[nodiscard]] bool isAllocatedScalarType(const SemanticType &type) const;

  void requireMutableStorage(const ExprPtr &argument,
                             std::string_view operation);

  void validateStorageValueConstruction(
      const Call &expr, const SemanticType &elementType,
      const std::vector<AnalyzedCallArgument> &arguments);

  [[nodiscard]] static std::string
  uniqueOwnerIntrinsicName(IntrinsicKind intrinsic);

  [[nodiscard]] std::optional<ResolvedTypeAlias>
  typeAliasForCallee(const ExprPtr &callee) const;

  [[nodiscard]] static const Call *directCall(const ExprPtr &expression);
  [[nodiscard]] static const Call *directCall(const Expr *expression);

  [[nodiscard]] const ExprPtr *
  explicitMoveSource(const ExprPtr &expression) const;
  [[nodiscard]] const ExprPtr *explicitMoveSource(const Expr *expression) const;

  [[nodiscard]] bool isExplicitMoveReceiver(const ExprPtr &expression) const;

  [[nodiscard]] const Variable *
  directCallableParameterVariable(const ExprPtr &expression) const;

  [[nodiscard]] const FunctionInfo *currentFunctionInfo() const;

  // The owner contract a `return` in the current body must satisfy: a
  // function's declared or inferred summary, or the innermost lambda's
  // inferred one. A lambda body never consults its enclosing function.
  struct ReturnBorrowContract {
    BorrowOriginKind origin = BorrowOriginKind::None;
    std::size_t parameter = 0;
    AccessMode access = AccessMode::ReadOnly;
    std::optional<BorrowOriginPlace> place;
    const std::vector<Parameter> *parameters = nullptr;
    const std::vector<SemanticType> *parameterTypes = nullptr;
    bool lambda = false;
    // A lambda over open parameter types decides its origin once concrete.
    bool deferred = false;
    // The origin is an expanded parameter index; a final pack covers every
    // index past the parameters written before it.
    [[nodiscard]] const Parameter *originParameter() const {
      if (parameters == nullptr || origin != BorrowOriginKind::Argument)
        return nullptr;
      std::size_t expanded = 0;
      for (const Parameter &candidate : *parameters) {
        if (candidate.pack)
          return &candidate;
        if (expanded == parameter)
          return &candidate;
        ++expanded;
      }
      return nullptr;
    }
    [[nodiscard]] const SemanticType *originParameterType() const {
      return parameterTypes != nullptr &&
                     origin == BorrowOriginKind::Argument &&
                     parameter < parameterTypes->size()
                 ? &(*parameterTypes)[parameter]
                 : nullptr;
    }
  };
  [[nodiscard]] std::optional<ReturnBorrowContract>
  currentReturnBorrowContract() const;
  struct LambdaReturnContext {
    const Lambda *declaration = nullptr;
    BorrowOriginKind origin = BorrowOriginKind::None;
    std::size_t parameter = 0;
    AccessMode access = AccessMode::ReadOnly;
    std::vector<SemanticType> parameterTypes;
    bool deferred = false;
    // Some return yields text a capture provided (`capturedTextResult`).
    bool capturedText = false;
    // The body moves out of an owned capture, so it can run only once.
    bool consumesCapture = false;
  };
  // Set while a lambda body is analyzed, even when the lambda returns an
  // owned value, so returns inside it never read the enclosing function.
  std::optional<LambdaReturnContext> currentLambdaReturn;

  [[nodiscard]] const CallableParameterContract *
  callableParameterContract(const ExprPtr &callee) const;

  [[nodiscard]] const CallableParameterContract *
  callableParameterContract(FunctionId functionId,
                            std::size_t parameterIndex) const;

  [[nodiscard]] std::optional<CallableSignatureRequirement>
  callableSignatureRequirement(const Call &call) const;

  void
  analyzeDeferredCallableCall(const Call &call, const SemanticType &calleeType,
                              const std::vector<SemanticType> &argumentTypes);

  [[nodiscard]] bool validateCallableReturn(const Call &call,
                                            const SemanticType &returnType);

  // A selected callable whose result is a checked reference to exactly the
  // required copyable value type satisfies a by-value invocation context:
  // the caller reads through the reference immediately (RFC 0004).
  [[nodiscard]] bool
  callableReferenceResultReadsValue(const SemanticType &required,
                                    const SemanticType &selected);

  [[nodiscard]] bool
  validateCallableCapability(const Call &call,
                             CallableInvocationCapability provided);

  void analyzeLambdaCall(const Call &call, const SemanticType &calleeType,
                         const std::vector<SemanticType> &argumentTypes);

  void
  analyzeNativeIndirectCall(const Call &call, const SemanticType &calleeType,
                            const std::vector<SemanticType> &argumentTypes);
  void analyzeFunctionItemCall(const Call &call, const SemanticType &calleeType,
                               const std::vector<SemanticType> &argumentTypes);
  // A pack expansion forwarded to an overload set with no variadic member.
  // A symbolic pack has no arity, so concrete reanalysis owns the selection.
  void
  analyzeFixedPackForwardingCall(const Call &call, const Symbol &overloadSet,
                                 const std::vector<SemanticType> &argumentTypes,
                                 bool explicitArguments);

  [[nodiscard]] static const GenericParameterInfo *
  findGenericParameter(const std::vector<GenericParameterInfo> &parameters,
                       GenericParameterId id);

  [[nodiscard]] static const GenericParameterInfo *
  packGenericParameter(const CallableCandidate &function);

  [[nodiscard]] static std::size_t
  fixedParameterCount(const CallableCandidate &function);

  [[nodiscard]] static bool
  hasPackExpansion(const std::vector<SemanticType> &arguments);

  [[nodiscard]] bool
  appendConcreteCallArgument(const SemanticType &type,
                             const ExprPtr &expression,
                             std::vector<AnalyzedCallArgument> &result,
                             std::vector<std::size_t> packPath = {}) const;

  [[nodiscard]] std::optional<std::vector<AnalyzedCallArgument>>
  concreteCallArguments(const std::vector<SemanticType> &types,
                        const ExprList &expressions) const;

  [[nodiscard]] static bool
  acceptsArgumentShape(const CallableCandidate &function,
                       const std::vector<SemanticType> &arguments);

  [[nodiscard]] bool
  satisfiesAtomicConstraint(const SemanticType &argument,
                            GenericConstraintKind constraint) const;

  [[nodiscard]] std::optional<GenericConstraintKind>
  firstUnsatisfiedConstraint(const SemanticType &argument,
                             GenericConstraintSet constraints) const;

  [[nodiscard]] bool
  satisfiesConstraint(const SemanticType &argument,
                      GenericConstraintSet constraints) const;

  [[nodiscard]] std::optional<ConstraintFailure>
  firstConstraintFailure(const std::vector<GenericParameterInfo> &parameters,
                         const std::vector<SemanticType> &arguments) const;

  [[nodiscard]] std::vector<ExpandedStructuralRequirement>
  expandStructuralRequirements(
      std::span<const AppliedConceptRequirement> requirements) const;

  [[nodiscard]] bool readMemberRequirementSatisfied(
      const SemanticType &receiver, std::string_view member,
      const SemanticType &result,
      SemanticMemberRequirementFailure *failure = nullptr,
      std::span<const SemanticType> parameters = {},
      bool mutableReceiver = false, bool requiresUnsafe = false,
      bool trustedMemberAccess = false) const;
  [[nodiscard]] std::optional<ExpandedStructuralRequirement>
  expressionRequirementFact(const MemberRequirement &query,
                            std::span<const SemanticType> arguments) const;
  [[nodiscard]] bool expressionRequirementSatisfied(
      const MemberRequirement &query, std::span<const SemanticType> arguments,
      std::string *reason = nullptr,
      const std::vector<std::string> *lookupScope = nullptr,
      SemanticConstraintGuidance *guidance = nullptr,
      FunctionId *selectedFreeCall = nullptr) const;
  [[nodiscard]] bool expressionRequirementSatisfiedOnce(
      const MemberRequirement &query, std::span<const SemanticType> arguments,
      std::string *reason, const std::vector<std::string> *lookupScope,
      SemanticConstraintGuidance *guidance, FunctionId *selectedFreeCall) const;
  [[nodiscard]] bool
  applyRequiredFreeCall(const Call &call,
                        std::span<const SemanticType> argumentTypes,
                        Symbol &callee);
  // A query's reported outcome (reason and guidance) belongs to its last
  // attempt: a repeated attempt starts from the caller's values.
  template <typename Once>
  [[nodiscard]] bool
  constraintQueryAttempts(std::string *reason,
                          SemanticConstraintGuidance *guidance,
                          Once once) const {
    const std::optional<std::string> reasonBefore =
        reason ? std::optional(*reason) : std::nullopt;
    const std::optional<SemanticConstraintGuidance> guidanceBefore =
        guidance ? std::optional(*guidance) : std::nullopt;
    bool repeated = false;
    // Repeating an attempt analyses the bodies it needed, which is request
    // state, not state of this const query.
    return const_cast<Impl *>(this)->withBodyDemands([&] {
      if (repeated) {
        if (reason)
          *reason = *reasonBefore;
        if (guidance)
          *guidance = *guidanceBefore;
      }
      repeated = true;
      return once();
    });
  }
  // `{ e } -> C<x>` for a non-reference C: compares the
  // dependencies a binding of e's value would retain against the origin x.
  // `worker` is the query's isolated analyzer that has already analyzed e.
  [[nodiscard]] static bool borrowedCarrierResultSatisfied(
      Impl &worker, const MemberRequirement &query, const SemanticType &actual,
      const SemanticType &required, const SemanticType &origin,
      SymbolId originIdentity, std::string *reason);
  static void
  collectRequirementTypeArguments(const Expr *expression,
                                  std::vector<const TypeRef *> &types);
  static void
  collectIterationRequirementTypeArguments(const MemberRequirement &query,
                                           std::vector<const TypeRef *> &types);
  void prepareRequirementLookup(const std::vector<std::string> *lookupScope,
                                SourceUnitId unit);
  // An isolated analyzer for one unevaluated query. When the query ends, its
  // copy of the creator's sealed catalog returns to the creator's idle pool,
  // so the next query takes it instead of copying the catalog again.
  class UnevaluatedWorker {
  public:
    UnevaluatedWorker(std::unique_ptr<Impl> impl,
                      std::vector<SemanticCatalog> *idleCatalogs)
        : impl(std::move(impl)), idleCatalogs(idleCatalogs) {}
    UnevaluatedWorker(const UnevaluatedWorker &) = delete;
    UnevaluatedWorker &operator=(const UnevaluatedWorker &) = delete;
    ~UnevaluatedWorker();
    Impl *operator->() const { return impl.get(); }
    Impl &operator*() const { return *impl; }

  private:
    std::unique_ptr<Impl> impl;
    std::vector<SemanticCatalog> *idleCatalogs = nullptr;
  };
  [[nodiscard]] UnevaluatedWorker unevaluatedExpressionWorker(
      const SemanticModel *publishedBase = nullptr) const;
  [[nodiscard]] bool constraintPredicateSatisfied(
      const ConceptApplication &application,
      const std::vector<SemanticType> &arguments, std::string *reason,
      const std::vector<std::string> *lookupScope = nullptr,
      SemanticConstraintGuidance *guidance = nullptr) const;
  [[nodiscard]] bool
  constraintPredicateSatisfiedOnce(const ConceptApplication &application,
                                   const std::vector<SemanticType> &arguments,
                                   std::string *reason,
                                   const std::vector<std::string> *lookupScope,
                                   SemanticConstraintGuidance *guidance) const;
  [[nodiscard]] std::optional<PredicateCapability>
  predicateCapabilityFor(const ConceptApplication &application,
                         const std::vector<SemanticType> &arguments,
                         const std::vector<std::string> *lookupScope = nullptr,
                         bool forImplication = false) const;
  mutable std::size_t expressionRequirementDepth = 0;
  mutable std::shared_ptr<std::size_t> requirementQueryWork;
  [[nodiscard]] bool
  chargeRequirementQueryTypes(std::span<const SemanticType> arguments) const;
  struct ActiveRequirementQuery {
    const void *syntax = nullptr;
    std::vector<SemanticType> arguments;
    TypeSubstitution types;
    ValueSubstitution values;

    friend bool operator==(const ActiveRequirementQuery &,
                           const ActiveRequirementQuery &) = default;
  };
  [[nodiscard]] ActiveRequirementQuery
  requirementQueryIdentity(const void *syntax,
                           std::span<const SemanticType> arguments) const;
  mutable std::vector<ActiveRequirementQuery> activeRequirementQueries;
  // Positive results for closed primitive-only expressions depend on neither
  // declaration lookup nor caller flow. Request-local and bounded; nominal,
  // symbolic, macro, borrowed-result and call queries never enter this cache.
  mutable std::unordered_map<const MemberRequirement *,
                             std::vector<std::vector<SemanticType>>>
      primitiveRequirementProofs;
  mutable std::size_t primitiveRequirementProofCount = 0;
  void recordMemberRequirementReceiver(const MemberRequirement &query,
                                       const SemanticType &type);
  struct ActiveMemberRequirement {
    SemanticType receiver;
    std::string member;
    SemanticType result;
    std::vector<SemanticType> parameters;
    bool mutableReceiver = false;
    bool requiresUnsafe = false;
  };
  mutable std::vector<ActiveMemberRequirement> activeMemberRequirements;
  [[nodiscard]] std::optional<SemanticType>
  symbolicMemberReturnType(const SemanticType &receiver,
                           std::string_view member,
                           bool includeConsuming = false) const;
  [[nodiscard]] TypeSubstitution
  conceptSubstitution(const RegisteredConcept &conceptInfo,
                      std::span<const SemanticType> arguments) const;

  [[nodiscard]] std::vector<ExpandedStructuralRequirement>
  activeStructuralRequirements() const;

  [[nodiscard]] GenericConstraintSet
  activeAtomicConstraints(const SemanticType &type) const;

  [[nodiscard]] bool
  structuralRequirementAvailable(StructuralConstraintKind kind,
                                 std::span<const SemanticType> arguments) const;

  [[nodiscard]] std::optional<ConstraintFailure> firstRequirementFailure(
      std::span<const AppliedConceptRequirement> requirements) const;

  [[nodiscard]] bool activeRequirementsImply(
      std::span<const AppliedConceptRequirement> requirements,
      const ConstraintExpression &expression, std::size_t root) const;
  // Whether `wanted` has the trusted fact `fact` (negated: lacks it) while
  // `parameter` is assumed to have `assumed` (negated: to lack it). The
  // ordinary structural evaluator answers under that temporary hypothesis;
  // a fact it cannot derive from fields yields no proof.
  [[nodiscard]] bool liftedParameterFact(const SemanticType &parameter,
                                         GenericConstraintKind assumed,
                                         const SemanticType &wanted,
                                         GenericConstraintKind fact,
                                         bool negated) const;
  // Case-analysis hypotheses of the active implication proof: a type
  // parameter assumed to have trusted facts, or to carry borrowed state.
  struct AssumedParameterFact {
    GenericParameterId parameter = 0;
    GenericConstraintSet constraints = 0;
    bool borrowedState = false;
  };
  mutable std::vector<AssumedParameterFact> assumedParameterFacts;

  [[nodiscard]] std::optional<ConstraintFailure> firstConceptApplicationFailure(
      const AppliedConceptRequirement &requirement) const;
  [[nodiscard]] std::optional<ConstraintFailure> evaluateConceptApplication(
      const AppliedConceptRequirement &requirement) const;
  // Whether `requirement` may use the adopted preamble's shared concept
  // proofs: closed arguments built only from the preamble's declarations,
  // and either a named preamble concept or a requirement written in a
  // preamble declaration and queried with that declaration's lookup scope.
  [[nodiscard]] bool preambleConceptProofApplies(
      const AppliedConceptRequirement &requirement) const;
  // A closed type built only from the adopted preamble's classes and enums.
  [[nodiscard]] bool preambleClosedType(const SemanticType &type) const;
  // Whether a concrete effect query may use the adopted preamble's shared
  // effect results: a preamble target over preamble types.
  [[nodiscard]] bool
  preambleEffectQuery(const ProgramConcreteEffectQuery &query) const;
  // A stable preamble owner an exported effect edge may name directly.
  [[nodiscard]] bool preambleEffectOwner(ProgramEffectOwner owner) const;

  [[nodiscard]] static bool
  hasConstraintFailure(const ConstraintFailure &failure);

  void reportConstraintFailure(const Token &site,
                               const ConstraintFailure &failure);

  void
  attachConstraintCallContext(ConstraintFailure &failure,
                              const CallableCandidate &candidate,
                              const std::vector<SemanticType> &argumentTypes,
                              const ExprList &expressions) const;

  void warnCheckedOverloadOverlap(const CallableCandidate &left,
                                  const CallableCandidate &right);
  [[nodiscard]] bool
  implicitArgumentNonDeduced(const SemanticType &parameter,
                             const SemanticType &argument) const;
  [[nodiscard]] bool implicitArgumentPotential(const ExprPtr &argument,
                                               const SemanticType &source,
                                               const SemanticType &target);
  void
  finishContextualConstruction(const ExprPtr &expr,
                               const ResolvedConstructionInfo &construction);
  bool applyImplicitArgument(const ExprPtr &argument,
                             const SemanticType &source,
                             const SemanticType &target,
                             const Token &parameter);

  bool applyVariadicFunctionTypeArguments(
      CallableCandidate &function,
      const std::vector<SemanticType> &explicitTypeArguments,
      const std::vector<CompileTimeValue> &explicitValueArguments,
      const std::vector<SemanticType> &argumentTypes, const ExprList &arguments,
      const Token &paren, bool checkedArguments = false);

  bool inferTypeArguments(const SemanticType &pattern,
                          const SemanticType &argument,
                          const std::vector<GenericParameterInfo> &parameters,
                          GenericSubstitution &substitution,
                          const Token &argumentToken,
                          const ExprPtr *expression = nullptr,
                          const GenericSubstitution *prescribed = nullptr);

  bool applyFunctionTypeArguments(
      CallableCandidate &function,
      const std::vector<SemanticType> &explicitTypeArguments,
      const std::vector<CompileTimeValue> &explicitValueArguments,
      const std::vector<SemanticType> &argumentTypes, const ExprList &arguments,
      const std::vector<bool> &deferredArguments, const Token &paren,
      bool checkedArguments = false);

  // `prescribed` holds the arguments the call writes explicitly. They are not
  // deduced: an argument of another type is a conversion for the later
  // argument match to accept or reject, not a deduction conflict. A written
  // trailing pack must still equal the pack an argument spells.
  [[nodiscard]] bool tryInferTypeArguments(
      const SemanticType &pattern, const SemanticType &argument,
      const std::vector<GenericParameterInfo> &parameters,
      GenericSubstitution &substitution, const ExprPtr *expression = nullptr,
      GenericParameterId *conflictingParameter = nullptr,
      bool *conflictingValueParameter = nullptr,
      const GenericSubstitution *prescribed = nullptr) const;

  [[nodiscard]] bool tryInstantiateFunction(
      const CallableCandidate &candidate,
      const std::vector<SemanticType> &explicitTypeArguments,
      const std::vector<CompileTimeValue> &explicitValueArguments,
      const std::vector<SemanticType> &argumentTypes,
      const ExprList &expressions, CallableCandidate &resolved,
      std::vector<SemanticType> &resolvedTypeArguments,
      std::vector<CompileTimeValue> &resolvedValueArguments,
      ConstraintFailure *constraintFailure = nullptr,
      bool checkedArguments = false);

  [[nodiscard]] static bool containsLambdaType(const SemanticType &type);

  [[nodiscard]] static bool containsClosureObjectType(const SemanticType &type);

  [[nodiscard]] bool containsExactType(const SemanticType &type,
                                       const SemanticType &candidate) const;

  // Whether `subject` is an unsupported reflection operand: a
  // concrete type with no callable signature, such as a class whose
  // operator() it does not select. Its written use reports GTI-S2023.
  [[nodiscard]] static bool
  callableSubjectUnsupported(const SemanticType &subject);

  // Whether `type` contains a callable projection over such a subject.
  [[nodiscard]] bool
  containsUnsupportedCallableProjection(const SemanticType &type) const;

  // Whether a candidate's signature contains such a projection.
  [[nodiscard]] bool
  signatureReflectsUnsupportedCallable(const CallableCandidate &function) const;

  // Reports GTI-S2023 at `site` when instantiating `declared` as
  // `instantiated` made its signature reflect an unsupported callable, so
  // the call names no result type. A written projection is reported where
  // it is written instead.
  [[nodiscard]] bool
  reportUnsupportedCallableProjection(const CallableCandidate &declared,
                                      const CallableCandidate &instantiated,
                                      const Token &site);

  [[nodiscard]] bool containsDisallowedCallableCaptureState(
      const SemanticType &type, std::vector<SemanticType> &visiting,
      bool reviewedRawState = false, bool checkedBorrows = false) const;

  [[nodiscard]] bool
  containsDisallowedCallableCaptureState(const SemanticType &type,
                                         bool checkedBorrows = false) const;

  [[nodiscard]] std::optional<std::size_t>
  movedFunctionParameter(const ExprPtr &expression,
                         const FunctionInfo &function) const;

  [[nodiscard]] std::optional<std::size_t>
  exactMovedReturnParameter(const FunctionInfo &function) const;

  [[nodiscard]] static const ExprList *
  constructionArguments(const ExprPtr &expression);

  [[nodiscard]] std::optional<CallableOwnedTransport>
  exactOwnedFieldTransport(const FunctionInfo &function,
                           std::size_t parameterIndex,
                           const ExprPtr &expression) const;

  void discoverOwnedCallableContracts();
  void discoverOwnedCallableValueParameters();

  [[nodiscard]] bool
  ownedTransportMatchesConcrete(const FunctionInfo &function,
                                const CallableParameterContract &contract,
                                const ResolvedCallInfo &call);

  void validateOwnedCallableArguments();

  void validateProvisionalCallableArguments();

  void validateConfinedCallableContracts();

  [[nodiscard]] bool callableContractRequiresOnce(
      FunctionId function, std::size_t parameterIndex,
      std::vector<std::pair<FunctionId, std::size_t>> &visiting) const;

  [[nodiscard]] bool
  callableContractRequiresOnce(FunctionId function,
                               std::size_t parameterIndex) const;

  void validateOnceCallableForwardings();

  void validateConfinedCallableUses();

  bool validateConfinedCallableArguments(
      const CallableCandidate &candidate, const CallableCandidate &,
      const std::vector<SemanticType> &argumentTypes,
      const ExprList &arguments);

  [[nodiscard]] static std::vector<CallableArgumentBoundary>
  lambdaArgumentBoundaries(const std::vector<SemanticType> &argumentTypes);

  [[nodiscard]] static std::string
  functionSignatureSpelling(const CallableCandidate &function);

  [[nodiscard]] bool targetSupportsConcurrency() const {
    return target.executionProfile == ExecutionProfile::Concurrent &&
           target.runtimeCapabilities.threads;
  }

  [[nodiscard]] bool
  typeRequiresConcurrentProfile(const SemanticType &type,
                                std::unordered_set<ClassId> &visiting) const;

  [[nodiscard]] bool
  typeRequiresConcurrentProfile(const SemanticType &type) const;

  [[nodiscard]] bool
  validateConcurrentSurfaceAvailability(const Token &location,
                                        std::string_view surface);

  void finalizeCThreadRequirements();

  void recordRawBorrowCall(const Call &call, const ResolvedCallInfo &resolved);
  void finalizeRawBorrowContracts();
  bool analyzeRawReferenceReturn(const ExprPtr &expression);

  struct RawBorrowCallArgument {
    PlaceKey place;
    std::vector<SemanticLoanDependency> dependencies;
    std::optional<std::size_t> ownerParameter;
    std::vector<RawPointerOrigin> origins;
    std::vector<std::size_t> pointerParameters;
    bool pointerReceiver = false;
    std::vector<Diagnostic> lifetimeDiagnostics;
    std::shared_ptr<RawPointerLoopUse> loopUse;
  };

  struct RawBorrowCallUse {
    const FunctionDecl *caller = nullptr;
    const FunctionDecl *callee = nullptr;
    IntrinsicKind intrinsic = IntrinsicKind::None;
    Token location;
    std::vector<RawBorrowCallArgument> arguments;
    std::optional<RawBorrowCallArgument> receiver;
  };

  RawBorrowCallArgument rawBorrowArgument(const ExprPtr &argument,
                                          const Token &location);
  void completeRawBorrowArgument(RawBorrowCallArgument &snapshot,
                                 const Token &location);

  void recordMutableBindingUse(SymbolId symbol);

  void recordMutableBindingUse(const ExprPtr &expression);

  // Records what a mutable access to `place` needs: the binding it is written
  // through, and every owner in `origins` that it can reach.
  void recordMutableAccess(const SemanticPlace &place,
                           std::span<const SemanticLoanPlace> origins);

  // A `mut` reference parameter or payload takes `argument`.
  void recordMutableArgument(const ExprPtr &argument);

  void finalizeAdvisoryDiagnostics();

  struct CThreadCallUse {
    const FunctionDecl *caller = nullptr;
    const FunctionDecl *callee = nullptr;
    Token location;
    bool trusted = false;
  };

  [[nodiscard]] static std::string
  constructorSignatureSpelling(const ConstructorInfo &constructor);

  [[nodiscard]] bool
  validateSelectedFunction(const CallableCandidate &function,
                           const ExprPtr &callee, const Token &paren,
                           std::span<const ExprPtr> arguments,
                           CallReceiverMode receiverMode);

  // Whether a consuming method's (instantiated) result is a reference or
  // carries tracked borrowed state, which its consumed receiver cannot keep
  // alive. GTI-S2022 names that result type.
  [[nodiscard]] bool
  consumingResultCarriesBorrow(const CallableCandidate &function) const;
  void reportConsumingBorrowedResult(const CallableCandidate &function,
                                     const Token &paren);

  [[nodiscard]] std::vector<CallableCandidate>
  structuralOperatorCandidates(const SemanticType &receiver,
                               OverloadedOperator kind) const;

  [[nodiscard]] bool
  structuralConstraintSatisfied(StructuralConstraintKind kind,
                                std::span<const SemanticType> arguments) const;

  // A constrained generic range is analysed before its concrete begin/end
  // carrier types exist. Generated range-for endpoints receive private
  // symbolic iterator/sentinel types; concrete instance reanalysis replaces
  // them with the selected source declarations before HIR lowering.
  [[nodiscard]] std::optional<SemanticType>
  symbolicRangeMemberReturnType(const SemanticType &rangeType,
                                std::string_view member) const;

  // The result a structural invocation requirement states. A reference result
  // also states the invocation argument its region names.
  struct SymbolicCallableResult {
    SemanticType type = SemanticType::Unknown;
    std::optional<std::size_t> borrowArgument;
    bool operator==(const SymbolicCallableResult &) const = default;
  };
  [[nodiscard]] std::vector<SymbolicCallableResult>
  symbolicCallableResults(const Call &call, const SemanticType &receiver,
                          std::span<const SemanticType> arguments) const;
  [[nodiscard]] std::vector<CallableCandidate> symbolicOperatorRequirements(
      OverloadedOperator kind, const SemanticType &receiverType,
      std::span<const SemanticType> argumentTypes) const;

  [[nodiscard]] bool hasSymbolicOperatorRequirement(
      OverloadedOperator kind, const SemanticType &receiverType,
      std::span<const SemanticType> argumentTypes = {}) const;

  [[nodiscard]] std::optional<CallableCandidate> resolveSymbolicOperator(
      const Expr &site, OverloadedOperator kind, const ExprPtr &receiver,
      const SemanticType &receiverType, const Token &token,
      std::span<const SemanticType> argumentTypes,
      std::span<const ExprPtr> arguments, bool contextual,
      std::optional<CallableBoundary> boundary,
      const std::optional<OperatorReceiverState> &receiverState,
      bool projection);

  [[nodiscard]] bool
  hasAssignmentOperator(const SemanticType &receiverType,
                        const SemanticType &argumentType) const;

  // What an assignment finds in its target. A moved-from target, or one with
  // a moved-from part, holds no object that an operator= could be called on.
  enum class AssignmentTarget { Object, Empty, Uncertain };
  [[nodiscard]] AssignmentTarget
  assignmentTarget(const SemanticPlace &target) const;

  // Whether `target = value` calls an operator= that the target's class
  // declares. A value of the class itself initializes an empty target.
  [[nodiscard]] bool assignsWithOperator(const SemanticType &targetType,
                                         const SemanticType &valueType,
                                         const SemanticPlace &target) const;

  // Reports a target that holds no object for its operator=, or may not.
  [[nodiscard]] bool requireAssignmentTarget(const Token &oper,
                                             const SemanticPlace &target);

  // Resolves a checked `target = value` as a call of the target's operator=.
  void callAssignmentOperator(const Expr &expr, const Token &oper,
                              const ExprPtr &receiver,
                              const SemanticType &targetType,
                              const SemanticType &valueType,
                              const ExprPtr &value,
                              const SemanticPlace &target);

  [[nodiscard]] bool
  exactOperatorArgumentMatches(const SemanticType &parameterType,
                               const SemanticType &argumentType,
                               const ExprPtr &argument) const;

  [[nodiscard]] std::optional<CallableCandidate> resolveOperator(
      const Expr &site, OverloadedOperator kind, const ExprPtr &receiver,
      const SemanticType &receiverType, const Token &token,
      std::span<const SemanticType> argumentTypes = {},
      std::span<const ExprPtr> arguments = {}, bool contextual = false,
      std::optional<CallableBoundary> boundary = std::nullopt,
      std::optional<OperatorReceiverState> receiverState = std::nullopt,
      bool projection = false, bool preferReadOnlyReceiver = false,
      ContextualCallArguments *contextualArguments = nullptr,
      std::optional<SemanticType> conversionTarget = std::nullopt,
      bool implicitOnly = false);

  // The operator a conversion to `target` names: operator bool for bool and
  // the general conversion operator for every other target.
  [[nodiscard]] static OverloadedOperator
  conversionOperatorKind(const SemanticType &target) {
    return target == SemanticType::Bool ? OverloadedOperator::ContextualBool
                                        : OverloadedOperator::Conversion;
  }

  // A reference, a text view, or a value carrying a borrow: converting to it
  // needs stored-borrow provenance a conversion site does not yet record.
  [[nodiscard]] bool conversionTargetCarriesBorrow(const SemanticType &target) {
    return target.kind == SemanticType::Reference ||
           target.kind == SemanticType::StringView ||
           target.kind == SemanticType::CString ||
           containsBorrowedState(target);
  }

  // The conversion operators of the class `source` to exactly `target`.
  [[nodiscard]] std::vector<CallableCandidate>
  conversionOperatorCandidates(const SemanticType &source,
                               const SemanticType &target, bool implicitOnly);

  // The constructors of the class `target` that take `argument` as their one
  // explicit argument by type; null stands for a union's first member.
  [[nodiscard]] std::vector<const ConstructorInfo *>
  conversionConstructorCandidates(const Expr &site, const ExprPtr &argument,
                                  const SemanticType &argumentType,
                                  const SemanticType &target,
                                  const Token &token, bool implicitOnly);

  void reportMissingConversionOperator(const Token &token,
                                       const SemanticType &source,
                                       const SemanticType &target);

  void reportAmbiguousConversion(
      const Token &token, const SemanticType &source,
      const SemanticType &target, std::span<const CallableCandidate> operators,
      std::span<const ConstructorInfo *const> constructors, bool declaration);

  // Selects and records `source`'s conversion operator to `target`: on `site`
  // for an explicit conversion, and as `source`'s contextual conversion for a
  // declaration, which considers only implicit operators.
  std::optional<CallableCandidate> selectConversionOperator(
      const Expr &site, const ExprPtr &source, const SemanticType &sourceType,
      const SemanticType &target, const Token &token, bool declaration);

  // `Target(source)` or `int(source)` when `source`'s class declares a
  // conversion operator to the target. Returns false, having done nothing,
  // when it declares none.
  bool analyzeExplicitConversion(const Expr &site, const ExprPtr &source,
                                 const SemanticType &sourceType,
                                 const SemanticType &target,
                                 const Token &token);

  SemanticType arrowTargetType(const Expr &site, const ExprPtr &receiver,
                               const SemanticType &receiverType,
                               const Token &token, bool projection = false,
                               bool preferReadOnlyStep = false);

  void recordCallableForwardings(const Call &call,
                                 const CallableCandidate &target);

  // Editor signature help reads the parser-recorded '(' ',' ')' offsets from
  // the occurrence instead of re-parsing call punctuation. Synthesized calls
  // have no source geometry.
  [[nodiscard]] static std::optional<SemanticCallGeometry>
  callArgumentGeometry(const Call &call);

  void recordProceduralUse(const Token &site);
  void recordSelectedCallOccurrence(const Call &call,
                                    ResolvedCallInfo resolved);

  void recordSelectedConstructionOccurrence(const Expr &construction);

  void bindIntrinsicCallDeclaration(const Call &call,
                                    const CallableCandidate &function);

  [[nodiscard]] bool
  containsCAbiRawPointer(const SemanticType &type,
                         std::unordered_set<ClassId> &visiting) const;

  [[nodiscard]] bool containsCAbiRawPointer(const SemanticType &type) const;

  void recordSelectedCallSafety(const Call &call,
                                const CallableCandidate &function);

  void
  recordResolvedCall(const Call &call, const CallableCandidate &function,
                     std::vector<SemanticType> typeArguments,
                     std::vector<CompileTimeValue> valueArguments,
                     std::vector<std::size_t> ephemeralBorrowArguments,
                     std::vector<CallableArgumentBoundary> callableArguments,
                     CallReceiverMode receiverMode,
                     const ExprPtr *argumentReceiver = nullptr,
                     std::optional<std::size_t> suppliedArguments = {});

  void requireFunctionDefinition(const CallableCandidate &function,
                                 const Token &location);

  [[nodiscard]] static SemanticType
  callExpressionType(const SemanticType &returnType);

  void reportOverloadResolutionFailure(
      const Call &call, const Symbol &overloadSet,
      const std::vector<SemanticType> &argumentTypes,
      const std::vector<const CallableCandidate *> &exactMatches,
      std::span<const ConstraintFailure> constraintFailures = {});

  [[nodiscard]] static int callConversionRank(const SemanticType &parameter,
                                              const SemanticType &argument);

  [[nodiscard]] static bool
  callConversionIsBetter(std::span<const SemanticType> leftParameters,
                         std::span<const SemanticType> rightParameters,
                         std::span<const SemanticType> arguments);

  template <typename Candidate, typename ParameterSelector>
  static void
  retainBestCallConversionMatches(std::vector<Candidate> &candidates,
                                  std::span<const SemanticType> arguments,
                                  ParameterSelector parameters) {
    if (candidates.size() < 2) {
      return;
    }
    std::vector<bool> dominated(candidates.size(), false);
    for (std::size_t candidate = 0; candidate < candidates.size();
         ++candidate) {
      for (std::size_t other = 0; other < candidates.size(); ++other) {
        if (candidate != other &&
            callConversionIsBetter(parameters(candidates[other]),
                                   parameters(candidates[candidate]),
                                   arguments)) {
          dominated[candidate] = true;
          break;
        }
      }
    }
    std::vector<Candidate> retained;
    retained.reserve(candidates.size());
    for (std::size_t index = 0; index < candidates.size(); ++index) {
      if (!dominated[index]) {
        retained.emplace_back(std::move(candidates[index]));
      }
    }
    candidates = std::move(retained);
  }

  [[nodiscard]] static bool isDesignatedArgument(const ExprPtr &expression) {
    const auto *init = exprAs<DirectInitializer>(expression.get());
    return init && !init->designators().empty();
  }
  [[nodiscard]] bool isContextualArrayArgument(const ExprPtr &expression) const;

  [[nodiscard]] static bool
  nativeFunctionCandidateIsEligible(const CallableCandidate &candidate);

  [[nodiscard]] static bool
  functionItemCandidateIsEligible(const CallableCandidate &candidate);

  [[nodiscard]] bool
  nativeFunctionCandidateMatches(const CallableCandidate &candidate,
                                 const SemanticType &expectedType) const;

  [[nodiscard]] std::vector<const CallableCandidate *>
  matchingNativeFunctionCandidates(const Symbol &symbol,
                                   const SemanticType &expectedType) const;

  [[nodiscard]] SemanticType
  analyzeNativeFunctionItem(const Expr &expression, const Symbol &symbol,
                            const SemanticType &expectedType,
                            const Token &location);

  [[nodiscard]] SemanticType
  analyzeFunctionItem(const Expr &expression, const Symbol &symbol,
                      const SemanticType &expectedType, const Token &location);

  [[nodiscard]] bool contextualizeFunctionItemArguments(
      const CallableCandidate &target,
      const std::vector<SemanticType> &explicitTypeArguments,
      const std::vector<CompileTimeValue> &explicitValueArguments,
      const ExprList &arguments, ContextualCallArguments &analysis,
      bool diagnose);

  [[nodiscard]] bool
  isContextualNativeFunctionArgument(const ExprPtr &expression) const;

  [[nodiscard]] bool
  isContextualCallableResultArgument(const ExprPtr &expression) const;

  // `uses` holds the optional Bind step of each argument's result use.
  [[nodiscard]] ContextualCallArguments analyzeContextualCallArguments(
      const ExprList &arguments,
      std::span<const std::optional<ResultUseStep>> uses = {});

  [[nodiscard]] bool contextualCallArgumentPotentiallyMatches(
      const SemanticType &parameter, const SemanticType &argument,
      const ExprPtr &expression, bool deferred) const;

  // A constructor call's value parameters infer unambiguous function items as
  // direct braces do: analyze the deferred value tail exactly once, in source
  // order. Returns whether an array brace or callable-result tail still waits
  // for the selected constructor's contextual parameter types.
  bool resumeDeferredConstructorArguments(const Call &expr,
                                          ContextualCallArguments &analysis);

  bool finishContextualCallArguments(
      const std::vector<SemanticType> &parameterTypes,
      const ExprList &arguments, ContextualCallArguments &analysis,
      const Token &location, std::string_view callable);

  [[nodiscard]] bool
  callArgumentRejectedByOwnership(const SemanticType &parameter,
                                  const SemanticType &argument,
                                  const ExprPtr &expression) const;

  [[nodiscard]] bool
  callArgumentMatches(const SemanticType &parameter,
                      const SemanticType &argument, const ExprPtr &expression,
                      bool allowValueAssignment = false) const;
  [[nodiscard]] bool
  callArgumentMatches(const SemanticType &parameter,
                      const SemanticType &argument, const Expr *expression,
                      const std::optional<CallableArgumentPlace> &place,
                      bool allowValueAssignment) const;

  enum class CallArgumentMatchKind {
    Mismatch,
    Exact,
    EphemeralReadBorrow,
    // A written integer literal whose mathematical value fits an integer
    // parameter of another type. The literal has no type of its own until
    // selection; it adopts the parameter type of the unique candidate chosen
    // in the fallback tier. A named value never qualifies.
    ContextualIntegerLiteral,
  };

  [[nodiscard]] bool
  contextualIntegerLiteralArgumentFits(const SemanticType &parameter,
                                       const SemanticType &argument,
                                       const ExprPtr &expression);

  SemanticType
  adoptContextualIntegerLiteralArgument(const ExprPtr &expression,
                                        const SemanticType &parameter);

  void adoptContextualIntegerLiteralArguments(
      std::span<const SemanticType> parameterTypes, const ExprList &arguments,
      std::vector<SemanticType> &argumentTypes,
      std::span<const std::size_t> indices);

  void adoptFittingContextualIntegerLiteralArguments(
      std::span<const SemanticType> parameterTypes, const ExprList &arguments,
      std::vector<SemanticType> &argumentTypes,
      const std::vector<bool> *deferred = nullptr);

  void appendContextualIntegerLiteralAmbiguityHint(
      std::span<const std::size_t> indices);

  [[nodiscard]] bool ephemeralBorrowResultSupported(
      const CallableCandidate &function,
      std::optional<std::size_t> temporaryParameter = std::nullopt) const;

  [[nodiscard]] bool ephemeralBorrowTargetSupported(
      const CallableCandidate &function,
      std::optional<std::size_t> temporaryParameter = std::nullopt) const;

  [[nodiscard]] bool ephemeralTemporaryArgumentMatches(
      const CallableCandidate &function, const SemanticType &parameter,
      const SemanticType &argument, const ExprPtr &expression,
      std::size_t parameterIndex);

  [[nodiscard]] bool
  temporaryReadBorrowArgumentMatches(const SemanticType &parameter,
                                     const SemanticType &argument,
                                     const ExprPtr &expression);

  [[nodiscard]] CallArgumentMatchKind
  functionCallArgumentMatch(const CallableCandidate &function,
                            std::size_t index, const SemanticType &argument,
                            const ExprPtr &expression, bool deferred);

  void reportCallArgumentMismatch(std::size_t index,
                                  const SemanticType &parameter,
                                  const SemanticType &argument,
                                  const ExprPtr &expression,
                                  std::string_view callable,
                                  const CallableCandidate *function = nullptr);

  ResolvedClassArguments
  resolveClassArguments(ClassId classId, const std::vector<TypeRef> &arguments,
                        const Token &site,
                        std::string diagnosticCode = "GTI-S2026");
  ResolvedClassArguments
  resolveNominalArguments(const std::vector<GenericParameterInfo> &parameters,
                          const Token &name,
                          const std::vector<TypeRef> &arguments,
                          const Token &site, std::string diagnosticCode);

  void
  analyzeConstructorCall(const Expr &construction, ClassId classId,
                         const std::vector<SemanticType> &typeArguments,
                         const std::vector<CompileTimeValue> &valueArguments,
                         const std::vector<SemanticType> &argumentTypes,
                         const ExprList &arguments, const Token &paren);

  [[nodiscard]] bool
  forwardedPackArgumentMatches(const SemanticType &parameter,
                               const SemanticType &argument) const;

  // A contextual construction consumes `construction` as its sole argument;
  // the selection is recorded beside the expression's own records.
  void analyzeConstructorCallArguments(
      const Expr &construction, ClassId classId,
      const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &valueArguments,
      std::vector<AnalyzedCallArgument> arguments, const Token &paren,
      bool requireExactNullParameter = false,
      bool contextualConstruction = false,
      std::vector<const ConstructorInfo *> *candidateProbe = nullptr,
      bool checkedArgument = false, bool ownerTrackedStorage = false);

  void selectConstructorCallArguments(
      const Expr *construction, const ReturnStmt *emptyReturn, ClassId classId,
      const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &valueArguments,
      std::vector<AnalyzedCallArgument> arguments, const Token &paren,
      bool requireExactNullParameter, bool contextualConstruction,
      std::vector<const ConstructorInfo *> *candidateProbe,
      bool checkedArgument = false, bool ownerTrackedStorage = false);

  void analyzeArrayMemberCall(const Call &call, const Get &member,
                              const std::vector<SemanticType> &argumentTypes,
                              const Token &paren);

  [[nodiscard]] const CallableCandidate *arraySpanFactory() const;

  bool analyzeStringViewAddition(const Binary &expression,
                                 const SemanticType &rightType);
  bool analyzeStringViewComparison(const Binary &expression,
                                   const SemanticType &rightType);
  [[nodiscard]] const CallableCandidate *
  payloadEnumComparison(TokenKind operation) const;
  bool analyzePayloadEnumComparison(const Binary &expression,
                                    const SemanticType &leftType,
                                    const SemanticType &rightType);
  // The first payload field, if any, whose type has no usable `==`.
  struct IncomparablePayload {
    SemanticType enumeration;
    std::string variant;
    std::string field;
    SemanticType type;
  };
  [[nodiscard]] std::optional<IncomparablePayload>
  incomparablePayload(const SemanticType &type, const Token &site) const;
  [[nodiscard]] bool readOnlyValuesCompare(const SemanticType &type,
                                           const Token &site) const;
  // The enums whose fields are being proved comparable, in this analysis and
  // in the queries that started it. A field can own its enclosing enum.
  mutable std::vector<SemanticType> activePayloadComparisons;
  // Walks of holdsOpaqueBorrows cut short at a type already being walked. A
  // negative answer reached without one is complete and may be remembered.
  mutable std::size_t opaqueBorrowCycleCuts = 0;
  // Walks that gave up on a type whose nested types never repeat.
  mutable std::size_t opaqueBorrowLimitHits = 0;
  // Open types that the current walk proved to hold no opaque borrow of an
  // access.
  mutable std::vector<std::pair<SemanticType, std::optional<AccessMode>>>
      opaqueBorrowFreeTypes;
  void recordLiteralTextConcatenation(const Binary &expression);

  void
  analyzeStringViewMemberCall(const Call &call, const Get &member,
                              const std::vector<SemanticType> &argumentTypes,
                              const Token &paren);

  SemanticType analyzeStringViewIndexAfterOperands(
      const ExprPtr &object, const ExprPtr &index,
      const SemanticType &indexType, const Token &);

  SemanticType analyzeArrayIndexAfterOperands(const SemanticType &objectType,
                                              const ExprPtr &index,
                                              const SemanticType &indexType,
                                              const Token &bracket);

  [[nodiscard]] bool isDefaultInitializable(const SemanticType &type,
                                            bool requirePublic = false) const;

  // The exact concrete class element at the bottom of a fixed-array chain. A
  // plain class type is its own leaf. A chain broken by a length parameter, a
  // zero extent, or a non-class leaf yields Unknown.
  [[nodiscard]] static SemanticType
  fixedArrayClassLeafType(const SemanticType &type);

  [[nodiscard]] std::optional<ResolvedConstructionInfo>
  resolveDefaultConstruction(const SemanticType &type,
                             bool baseSubobject = false) const;

  // A declared default constructor's requirements for one concrete
  // application of its class.
  [[nodiscard]] std::vector<AppliedConceptRequirement>
  defaultConstructorRequirements(const ConstructorInfo &constructor,
                                 const GenericSubstitution &substitution) const;

  // Construction never selects a declared default constructor whose
  // requirements fail for an application's arguments, so that application
  // has no default constructor.
  [[nodiscard]] bool
  declaredDefaultConstructorApplies(const SemanticType &type) const;

  [[nodiscard]] static std::size_t genericTypeParameterCount(
      const std::vector<GenericParameterInfo> &parameters);

  [[nodiscard]] static std::size_t genericValueParameterCount(
      const std::vector<GenericParameterInfo> &parameters);

  [[nodiscard]] const ConstantValue *constantFor(const Symbol &symbol) const;

  // The value of a named integer constant, also where a signature is resolved
  // and the binding has not been evaluated yet.
  [[nodiscard]] std::optional<std::uint64_t>
  namedUnsignedConstant(const Token &name,
                        const std::vector<std::string> *fromScope) const;

  [[nodiscard]] std::optional<CompileTimeValue> genericValueArgument(
      const TypeRef &argument,
      const std::vector<std::string> *fromScope = nullptr) const;

  [[nodiscard]] bool
  reportGenericValueArgumentFailure(const TypeRef &argument,
                                    std::string_view context);

  [[nodiscard]] ArrayExtentEvaluation evaluateResolvedArrayExtent(
      const ArrayExtentExpr &expression,
      const std::vector<std::string> *fromScope = nullptr) const;

  [[nodiscard]] std::optional<CompileTimeValue> resolvedArrayExtent(
      const ArrayExtentExprPtr &extent,
      const std::vector<std::string> *fromScope = nullptr) const;

  void validateArrayExtent(const ArrayExtentExprPtr &extent);

  void validateType(const TypeRef &type, bool allowNativeFunctionType = false);
  // Reports a signature type whose named constant had no value, or another
  // one, when the signature was resolved.
  void validateSignatureConstants(const TypeRef &type,
                                  const SemanticType &resolved,
                                  const SemanticType &recorded);
  void validateTypeWithSyntax(const TypeRef &type,
                              bool allowNativeFunctionType = false);

  [[nodiscard]] CompilerCapabilityTypeKind
  compilerCapabilityType(const TypeRef &type,
                         const std::vector<std::string> &fromScope) const;

  [[nodiscard]] CompilerCapabilityTypeKind
  compilerCapabilityType(const TypeRef &type) const;

  [[nodiscard]] bool isGtiInternalUniqueOwner(const TypeRef &type) const;

  [[nodiscard]] bool isGtiInternalTextView(const TypeRef &type) const;

  [[nodiscard]] bool containsReference(const TypeRef &type) const;

  [[nodiscard]] static bool containsRawPointer(const TypeRef &type);

  [[nodiscard]] bool isActiveTypePack(const TypeRef &type) const;
  [[nodiscard]] std::optional<GenericParameterId>
  activeTypePackIdentity(const TypeRef &type) const;

  void validateReferencePlacement(const TypeRef &type, bool allowTopLevel,
                                  std::string_view context,
                                  bool allowRvalueReference = false,
                                  bool typeMetadata = false,
                                  bool contractedReferenceResult = false);

  void validateReferenceReferent(const SemanticType &type, const Token &site);

  [[nodiscard]] bool containsOwningPayloadEnum(const SemanticType &type) const;

  void validateOwningPayloadEnumByValueBoundary(const SemanticType &type,
                                                const Token &location,
                                                std::string_view boundary,
                                                bool directTransport = false);

  [[nodiscard]] bool
  isPublicBaseConversion(const SemanticType &derived, const SemanticType &base,
                         std::unordered_set<ClassId> &visited) const;

  [[nodiscard]] bool isPublicBaseConversion(const SemanticType &derived,
                                            const SemanticType &base) const;

  void validateReferenceBinding(const SemanticType &reference,
                                const SemanticType &initializerType,
                                const ExprPtr &initializer);

  void validateStoredBorrowInitialization(const SemanticType &type,
                                          const ExprPtr &initializer);

  void validateStoredBorrowReturn(const SemanticType &returnType,
                                  const SemanticType &valueType,
                                  const ExprPtr &value);

  void validateOwnerDependentTextReturn(const SemanticType &valueType,
                                        const ExprPtr &value);

  void validateReferenceReturn(const SemanticType &reference,
                               const SemanticType &valueType,
                               const ExprPtr &value, bool regionValid);

  void validateCurrentReturnBorrowSource(const ExprPtr &value,
                                         std::string_view description,
                                         std::string code);

  // Provenance queries borrow syntax. The model also owns immutable expression
  // aliases, so these walkers must not require unique AST ownership or clone a
  // generated expression and lose its checked identity.
  [[nodiscard]] StoredCarrierReturnProvenance storedCarrierReturnProvenance(
      const ExprPtr &expression, const Parameter &parameter,
      std::unordered_set<const Expr *> &visiting) const;
  [[nodiscard]] StoredCarrierReturnProvenance storedCarrierReturnProvenance(
      const Expr *expression, const Parameter &parameter,
      std::unordered_set<const Expr *> &visiting) const;

  [[nodiscard]] bool isParameterDerivedBorrow(const ExprPtr &expression,
                                              const Parameter &parameter) const;

  // A read of one stored reference field (through ordinary or inherited
  // fields) of a local borrowed carrier names that field's own dependency in
  // the carrier's retained group, not the whole group.
  [[nodiscard]] std::optional<SemanticLoanDependency>
  storedFieldReadDependency(const Expr *expression) const;

  [[nodiscard]] bool
  isParameterDerivedBorrow(const ExprPtr &expression,
                           const Parameter &parameter,
                           std::unordered_set<const Expr *> &visiting) const;
  [[nodiscard]] bool
  isParameterDerivedBorrow(const Expr *expression, const Parameter &parameter,
                           std::unordered_set<const Expr *> &visiting) const;

  [[nodiscard]] bool isReceiverDerivedBorrow(const ExprPtr &expression) const;
  [[nodiscard]] bool isReceiverDerivedBorrow(const Expr *expression) const;

  [[nodiscard]] bool
  isReceiverDerivedBorrow(const ExprPtr &expression,
                          std::unordered_set<const Expr *> &visiting) const;
  [[nodiscard]] bool
  isReceiverDerivedBorrow(const Expr *expression,
                          std::unordered_set<const Expr *> &visiting) const;

  [[nodiscard]] bool hasStableBorrowStorage(const ExprPtr &expression) const;
  [[nodiscard]] bool hasStableBorrowStorage(const Expr *expression) const;

  [[nodiscard]] bool
  hasStableBorrowStorage(const ExprPtr &expression,
                         std::unordered_set<const Expr *> &visiting) const;
  [[nodiscard]] bool
  hasStableBorrowStorage(const Expr *expression,
                         std::unordered_set<const Expr *> &visiting) const;

  std::vector<GenericParameterInfo> makeGenericParameters(
      const std::vector<GenericParameter> &parameters,
      const Token &declarationName, const std::vector<std::string> &fromScope,
      bool resolveDefaults = true, bool deferInlineConcepts = false);
  // Resolves an inline constraint's concept and returns the atomic facts it
  // gives its parameter, reporting a relational or protocol concept.
  GenericConstraintSet inlineConceptConstraints(ConceptId id,
                                                const Token &site);
  void resolveDeferredInlineConceptConstraints();
  void resolveGenericParameterDefaults(
      const std::vector<GenericParameter> &parameters,
      std::vector<GenericParameterInfo> &result,
      const std::vector<std::string> &fromScope);

  [[nodiscard]] std::shared_ptr<const GenericValueExpression>
  normalizeGenericValueDefault(const ArrayExtentExpr &expression,
                               const std::vector<std::string> &fromScope);

  struct GenericDefaultConstant {
    std::uint64_t value = 0;
    bool uint64 = false;
    SourceUnitId sourceUnit = 0;
    bool internalLinkage = false;
    std::string qualifiedName;
    Token declaration;
    const VariableDecl *variable = nullptr;
  };

  struct GenericDefaultConstantUse {
    Token token;
    GenericDefaultConstant constant;
  };

  [[nodiscard]] std::optional<GenericDefaultConstant>
  genericDefaultConstant(const Token &name,
                         const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<std::uint64_t>
  evaluateGenericDefaultConstantInitializer(
      const Expr &expression, const std::vector<std::string> &fromScope) const;

  void recordGenericDefaultConstant(const VariableDecl &declaration,
                                    const std::vector<std::string> &fromScope);

  void recordGenericDefaultConstantUses();

  struct GenericValueEvaluation {
    std::optional<CompileTimeValue> value;
    ConstantEvaluationFailure failure = ConstantEvaluationFailure::None;
    const Token *token = nullptr;
  };

  [[nodiscard]] GenericValueEvaluation
  evaluateGenericValueExpression(const GenericValueExpression &expression,
                                 const GenericSubstitution &substitution) const;

  [[nodiscard]] bool
  applyGenericDefaults(const std::vector<GenericParameterInfo> &parameters,
                       GenericSubstitution &substitution, const Token &site,
                       bool diagnoseFailure);

  [[nodiscard]] std::optional<ConstraintFailure>
  firstNestedTypeConstraintFailure(const SemanticType &type) const;

  [[nodiscard]] const std::vector<GenericParameterInfo> &
  genericParametersFor(const FunctionDecl &function) const;
  [[nodiscard]] const std::vector<GenericParameterInfo> &
  definitionOwnerParametersFor(const FunctionDecl &function) const;

  void
  beginTypeParameterScope(const std::vector<GenericParameterInfo> &parameters);

  void endTypeParameterScope();

  bool beginRequirementScope(const FunctionInfo *function);

  bool beginRequirementScope(const ConstructorInfo *constructor);

  void endRequirementScope();

  [[nodiscard]] std::optional<SemanticType>
  resolveTypeParameter(const NamePath &name) const;

  [[nodiscard]] std::optional<CompileTimeValue>
  resolveValueParameter(const Token &name) const;

  [[nodiscard]] SemanticType
  substituteType(const SemanticType &type,
                 const GenericSubstitution &substitution) const;

  void substituteTypeInPlace(SemanticType &type,
                             const GenericSubstitution &substitution) const;

  [[nodiscard]] SemanticType
  substituteType(const SemanticType &type,
                 const TypeSubstitution &substitution) const;

  [[nodiscard]] GenericSubstitution
  classSubstitution(const SemanticType &objectType) const;
  [[nodiscard]] GenericSubstitution
  enumSubstitution(const SemanticType &type) const;
  [[nodiscard]] std::optional<ResolvedClassArguments>
  nominalArguments(const std::vector<GenericParameterInfo> &parameters,
                   const std::vector<TypeRef> &arguments,
                   const std::vector<std::string> &fromScope) const;

  [[nodiscard]] SemanticType openClassType(ClassId id) const;

  [[nodiscard]] static bool containsOpenTypeParameter(const SemanticType &type);

  [[nodiscard]] static bool
  containsGenericParameter(const SemanticType &type,
                           GenericParameterId parameter, bool value);

  std::vector<AppliedConceptRequirement>
  resolveRequirements(const RequiresClause *clause,
                      const std::vector<std::string> &scope,
                      bool validateSyntax = true);

  void analyzeConcreteClassStaticAssertions(const StmtList &members);

  [[nodiscard]] bool
  declaresConcreteClassStaticAssertions(const StmtList &members) const;

  // Whether the concrete class instance whose context is prepared fails one
  // of its own static assertions. They state what every analysis of the
  // instance assumes: its field analysis reports the failure, and analyses
  // of its methods, constructors and destructor report only their own
  // static assertions. Evaluated at most once per instance and request
  // outside that field analysis.
  [[nodiscard]] bool
  concreteClassAssertionsFail(ClassId classId,
                              const std::vector<SemanticType> &typeArguments,
                              const std::vector<CompileTimeValue> &values);

  // `needsBefore` is bodyNeedSerial() before the assertions were analysed:
  // an outcome that depended on an unavailable body is not recorded.
  void recordConcreteClassAssertionOutcome(
      ClassId classId, const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &values, bool failed,
      std::uint64_t needsBefore);

  // Whether an earlier analysis in this request learned that the instance's
  // assertions fail (true) or hold (false).
  [[nodiscard]] std::optional<bool> knownConcreteClassAssertionOutcome(
      ClassId classId, const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &values) const;

  // Brackets a concrete instance analysis. A failed static assertion states
  // why the instance is invalid: when one of its own fails, or its owner
  // class instance's does (`ownerRejected`), the analysis reports only its
  // static assertions, not the consequences of the broken precondition.
  void beginAssertionTracking();
  void endAssertionTracking(bool ownerRejected);

  void prepareInstanceAnalysis();

  // A lexical record or an exact instance-only invocation contract. Only
  // lexical records can grant access to syntax for further specialization.
  [[nodiscard]] const LambdaInfo *
  lambdaCallRecord(const SemanticType &type) const;

  // The facts of one lambda type, which may come from another instance, or
  // another generic body, than the one that recorded the lambda's ID.
  // Whether a written type names a lifetime anywhere in it.
  [[nodiscard]] static bool writesLifetimes(const TypeRef &type);
  [[nodiscard]] std::optional<LambdaInfo>
  lambdaInfoFor(const SemanticType &type) const;

  // The parameter a lambda's reference result borrows, under the signature
  // of one of its types.
  struct LambdaReturnBorrow {
    FunctionReturnBorrowSummary summary;
    BorrowOriginKind origin = BorrowOriginKind::None;
    std::size_t parameter = 0;
    AccessMode access = AccessMode::ReadOnly;
  };
  [[nodiscard]] LambdaReturnBorrow
  lambdaReturnBorrow(const Lambda &lambda, const SemanticType &returnType,
                     const std::vector<SemanticType> &parameterTypes,
                     ClassId ownerClass) const;

  bool prepareClassInstanceContext(
      ClassId classId, const std::vector<SemanticType> &typeArguments,
      const std::vector<CompileTimeValue> &valueArguments);

  bool prepareInstanceContext(
      const FunctionInfo &function,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments,
      const std::vector<SemanticType> &functionTypeArguments,
      const std::vector<CompileTimeValue> &functionValueArguments);

  void finishClassInstanceContext();

  void finishInstanceContext(const FunctionInfo &function);

  [[nodiscard]] Symbol substituteSymbol(const Symbol &symbol,
                                        const SemanticType &objectType) const;

  Symbol functionSymbol(const FunctionDecl &function,
                        const std::vector<std::string> &scope,
                        bool method = false);

  void validateFunctionPacks(
      const FunctionDecl &function,
      const std::vector<GenericParameterInfo> &genericParameters);

  void validateParameterPacks(
      std::span<const Parameter> parameters,
      const std::vector<GenericParameterInfo> &genericParameters,
      const TypeRef *returnType = nullptr, bool explicitResultContract = false);

  void validateOperatorDeclaration(const FunctionDecl &function,
                                   bool methodDeclaration);

  void validateRuntimeBinding(const FunctionDecl &function);

  [[nodiscard]] static bool isCAbiScalar(const SemanticType &type);

  [[nodiscard]] bool isCAbiRecordType(const SemanticType &type) const;

  [[nodiscard]] bool isCOpaqueHandleType(const SemanticType &type) const;

  [[nodiscard]] bool isCAbiRawPointer(const SemanticType &type) const;

  [[nodiscard]] bool
  nativeFunctionBoundaryTypeAllowed(const SemanticType &type,
                                    bool returnPosition) const;

  [[nodiscard]] bool isCAbiNativeFunction(const SemanticType &type) const;

  void validateNativeCArrayAttribute(const FunctionDecl &function,
                                     const SemanticType &returnType);

  void validateNativeLinkNameAttribute(const FunctionDecl &function);

  void validateExternCFunction(const FunctionDecl &function,
                               bool methodDeclaration,
                               const SemanticType &returnType);

  void collectRootNativeStorageSymbols(const StmtList &statements);
  void validateExternCVariable(const VariableDecl &variable,
                               const SemanticType &type, SymbolId symbol);

  struct GlobalBorrowStorageInfo {
    const VariableDecl *declaration = nullptr;
    SourceUnitId sourceUnit = 0;
    SemanticType type = SemanticType::Unknown;
    SymbolId symbol = 0;
    bool internalLinkage = false;
  };

  void registerGlobalBorrowStorage(const StmtList &statements,
                                   std::vector<std::string> scope);

  [[nodiscard]] const GlobalBorrowStorageInfo *
  findGlobalBorrowStorage(std::string_view qualified) const;

  [[nodiscard]] const GlobalBorrowStorageInfo *
  resolveGlobalBorrowStorage(const ExprPtr &expression) const;

  [[nodiscard]] std::optional<BorrowOriginPlace>
  predeclaredGlobalBorrowPlace(const ExprPtr &expression) const;

  [[nodiscard]] SourceUnitId sourceUnitFor(const Token &token) const;

  [[nodiscard]] bool declarationVisible(SourceUnitId declaration,
                                        const Token &name) const;
  void validateModuleExports(const StmtList &statements,
                             bool inherited = false);

  [[nodiscard]] bool isCompilerTrustedUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isCompilerTrustedRequester(const Token &use) const;

  [[nodiscard]] static bool
  isCompilerPrivateQualifiedName(std::string_view name);

  [[nodiscard]] static bool
  isCompilerPrivateScope(const std::vector<std::string> &scope);

  [[nodiscard]] bool
  compilerPrivateDeclaration(SourceUnitId sourceUnit,
                             const std::vector<std::string> &scope) const;

  [[nodiscard]] bool compilerPrivatePathDenied(const NamePath &path) const;

  bool reportCompilerPrivatePath(const NamePath &path);

  void reportCompilerPrivateAccess(const Token &location, std::string name);

  void reportCompilerPrivateDeclaration(const Token &name);

  // SourceGraph::isDeclarationVisible, which every declaration asks of every
  // unit, searching for the units a unit sees only once.
  [[nodiscard]] bool declarationVisibleTo(SourceUnitId requester,
                                          SourceUnitId declaration,
                                          std::size_t nameOffset) const;

  template <typename Callback>
  void forEachSourceConsumer(SourceUnitId declaration, bool compilerPrivate,
                             std::size_t nameOffset, Callback callback) {
    if (sourceGraph == nullptr || declaration == 0) {
      return;
    }
    if (compilerPrivate && !isCompilerTrustedUnit(declaration)) {
      return;
    }
    for (const SourceUnit &unit : sourceGraph->sourceUnits()) {
      if (declarationVisibleTo(unit.id, declaration, nameOffset) &&
          (!compilerPrivate || isCompilerTrustedUnit(unit.id))) {
        callback(unit.id);
      }
    }
  }

  void publishNamespace(const std::string &name, SourceUnitId declaration,
                        const Token &token);

  void publishNamespaceAlias(const std::string &name,
                             const NamespaceAliasInfo &alias,
                             const Token &token);

  void publishTypeAlias(const std::string &name, TypeAliasId id,
                        SourceUnitId declaration, bool compilerPrivate = false);

  void publishConcept(const std::string &name, ConceptId id,
                      SourceUnitId declaration, const Token &token);

  void publishClass(const std::string &name, ClassId id,
                    SourceUnitId declaration, const Token &token);

  void publishEnum(const std::string &name, EnumId id, SourceUnitId declaration,
                   const Token &token);

  [[nodiscard]] DeclarationIndex<Symbol> &activeNamespaceSymbols();

  [[nodiscard]] const DeclarationIndex<Symbol> &activeNamespaceSymbols() const;

  [[nodiscard]] auto &activeInternalNamespaceSymbols() {
    return catalog.sealed ? valueFlow.internalNamespaceSymbols
                          : catalog.internalNamespaceSymbols;
  }

  [[nodiscard]] auto &activeVisibleNamespaceSymbols() {
    return catalog.sealed ? valueFlow.visibleNamespaceSymbols
                          : catalog.visibleNamespaceSymbols;
  }

  [[nodiscard]] const auto &activeVisibleNamespaceSymbols() const {
    return catalog.sealed ? valueFlow.visibleNamespaceSymbols
                          : catalog.visibleNamespaceSymbols;
  }

  void publishNamespaceSymbol(const std::string &name, const Symbol &symbol);

  [[nodiscard]] DeclarationOwner declarationOwner(SourceUnitId unit) const;
  [[nodiscard]] DeclarationOwner declarationOwner() const {
    return declarationOwner(currentSourceUnit);
  }
  bool reportAmbiguousName(const Token &use, const std::string &name);

  [[nodiscard]] bool namespaceIsVisible(const std::string &name) const;

  [[nodiscard]] const NamespaceAliasInfo *
  findNamespaceAlias(const std::string &name) const;

  [[nodiscard]] const DeclarationIndex<Symbol> &currentNamespaceSymbols() const;

  [[nodiscard]] DeclarationIndex<Symbol> *currentNamespaceSymbolsMutable();

  [[nodiscard]] const DeclarationIndex<ClassId> &currentClassIds() const;

  [[nodiscard]] const DeclarationIndex<EnumId> &currentEnumIds() const;

  [[nodiscard]] const DeclarationIndex<TypeAliasId> &
  currentTypeAliasIds() const;

  [[nodiscard]] const DeclarationIndex<ConceptId> &currentConceptIds() const;

  void registerNamespaces(const StmtList &statements,
                          std::vector<std::string> scope);

  void registerNamespaceAliases(const StmtList &statements,
                                std::vector<std::string> scope);

  void registerTypeAliases(const StmtList &statements,
                           std::vector<std::string> scope);

  void registerClassTypeAliases(const StmtList &members,
                                const std::vector<std::string> &scope,
                                const ClassDecl &owner, AccessModifier &access);

  void registerTypeAlias(const TypeAliasDecl &alias,
                         const std::vector<std::string> &lookupScope,
                         const std::vector<std::string> &namespaceScope,
                         const ClassDecl *owner, AccessModifier access);

  void resolveTypeAliases();

  void refreshTypeAliasProjections();

  bool validateTypeAliasReference(const TypeRef &target,
                                  const SemanticType &resolved,
                                  const TypeAliasDecl *alias = nullptr);

  void registerConcepts(const StmtList &statements,
                        std::vector<std::string> scope);

  void resolveConcepts();

  struct ConstraintPredicateDeclaration {
    const FunctionDecl *syntax = nullptr;
    SourceUnitId sourceUnit = 0;
    std::vector<std::string> namespaceScope;
  };

  // This early declaration index supplies only proof discovery before the
  // ordinary callable catalog exists. It never selects executable calls.
  void
  registerConstraintPredicateDeclarations(const StmtList &statements,
                                          std::vector<std::string> scope = {});
  [[nodiscard]] const ConstraintPredicateDeclaration *
  constraintCallDeclaration(const Call &expression) const;
  void recordConstraintPredicateUses(
      const std::vector<ConceptApplication> &requirements);
  [[nodiscard]] std::optional<PredicateCapability>
  constraintPredicateCapability(const Call &call,
                                const std::vector<SemanticType> &typeArguments,
                                bool forImplication = false);

  [[nodiscard]] GenericConstraintSet resolveConcept(ConceptId id,
                                                    const Token *use);

  // The first lifetime name that `application` writes and that no lifetime
  // parameter of the concept takes; `_` names none.
  [[nodiscard]] static const Token *
  surplusConceptLifetime(const ConceptApplication &application,
                         const RegisteredConcept &conceptInfo);
  [[nodiscard]] static std::string
  surplusConceptLifetimeMessage(const Token &lifetime,
                                const RegisteredConcept &conceptInfo);

  void resolveTypeAliasDependencies(const TypeRef &type,
                                    const std::vector<std::string> &scope);

  [[nodiscard]] SemanticType resolveTypeAlias(TypeAliasId id, const Token *use);

  [[nodiscard]] static SemanticType
  enumUnderlyingType(const std::optional<TypeRef> &type);

  [[nodiscard]] static bool validEnumUnderlyingSyntax(const TypeRef &type);

  [[nodiscard]] static std::optional<EnumConstant>
  nextEnumConstant(EnumConstant value);

  void registerEnums(const StmtList &statements,
                     std::vector<std::string> scope);

  [[nodiscard]] bool payloadTypeAllowed(const SemanticType &type,
                                        EnumId owner) const;

  void resolveEnumPayloads();
  void registerEnumGenericParameters();
  void resolveEnumGenericDefaults(EnumId id);
  void validateConcreteEnumPayloads(const SemanticType &type,
                                    const Token &site);

  [[nodiscard]] CapabilityPolicyRegistration registerClassAttributes(
      const ClassDecl &declaration,
      const std::vector<GenericParameterInfo> &parameters = {},
      const std::vector<std::string> &scope = {});

  [[nodiscard]] std::optional<CapabilityCondition>
  resolveCapabilityCondition(const RequiresClause &clause,
                             const std::vector<std::string> &scope);

  void registerClasses(const StmtList &statements,
                       std::vector<std::string> scope,
                       ClassId enclosingClass = 0,
                       AccessModifier *enclosingAccess = nullptr);
  [[nodiscard]] bool isWithinClass(ClassId owner) const;
  // Visibility only: callers still enforce receiver mutability, loans and
  // lifetime. An Unknown receiver denotes a static member, type, or base
  // initializer.
  [[nodiscard]] bool
  canAccessMember(AccessModifier access, ClassId owner,
                  const SemanticType &receiver = SemanticType::Unknown,
                  const SemanticType &lookupType = SemanticType::Unknown) const;
  [[nodiscard]] SemanticType memberDeclaringType(const SemanticType &type,
                                                 ClassId owner) const;
  [[nodiscard]] bool validateNestedClassAccess(ClassId id, const Token &use);
  [[nodiscard]] bool validateClassPathAliases(const NamePath &path,
                                              const Token &use);
  void resolveClassGenericDefaults(ClassId id);
  // Checks the constraints that class and enum default resolution deferred,
  // at the declaration's lexical position.
  void validateNominalGenericDefaults(
      const std::vector<GenericParameter> &parameters,
      const std::vector<GenericParameterInfo> &resolved);

  [[nodiscard]] std::vector<GenericParameterInfo>
  makeClassPatternParameters(const ClassDecl &declaration,
                             const std::vector<std::string> &scope);
  void resolveClassArgumentPatterns(ClassId id);
  [[nodiscard]] bool
  classArgumentPatternsMatch(const ClassInfo &owner,
                             const std::vector<SemanticType> &arguments) const;

  [[nodiscard]] SemanticType
  canonicalExactSpecializationType(SemanticType type) const;

  [[nodiscard]] SemanticType
  selectExactClassSpecialization(SemanticType type) const;
  void selectExactClassSpecializationInPlace(SemanticType &type) const;

  [[nodiscard]] ClassId
  selectClassDefinition(ClassId id,
                        const std::vector<SemanticType> &arguments) const;

  [[nodiscard]] static bool
  isConcreteExactSpecializationType(const SemanticType &type);

  [[nodiscard]] bool
  ownsNominalSpecializationArgument(SourceUnitId sourceUnit,
                                    const SemanticType &argument) const;

  void reportExactSpecializationError(const ClassDecl &declaration,
                                      std::string message,
                                      const ClassInfo *primary = nullptr);

  // Protocol concepts and conformance blocks.
  void resolveProtocolConcept(RegisteredConcept &conceptInfo, bool &valid);
  void registerConformances(const StmtList &statements,
                            std::vector<std::string> scope);
  void bindConformanceOperations();
  void
  noteRawResultDependency(const std::shared_ptr<RawResultQuery> &dependency);
  [[nodiscard]] std::shared_ptr<RawResultQuery>
  reuseRawResult(const RawResultQuery &demand, bool topLevel);
  [[nodiscard]] std::vector<RawStorageInputKey> rawStorageInputKeys();
  [[nodiscard]] std::vector<std::size_t> rawDeclarationView() const;
  // The cached facts for an index while query workers share its storage, or
  // null.
  [[nodiscard]] RawResultQueryState::SharedBindingFacts *
  sharedBindingFacts(const DeclarationIndex<Symbol> &bindings) const;
  // The globals and static fields of a shared index, in index order.
  [[nodiscard]] const std::vector<const void *> &
  sharedProgramStorage(const DeclarationIndex<Symbol> &bindings,
                       RawResultQueryState::SharedBindingFacts &facts);
  void noteRawDemand(const RawResultQuery &demand, bool withReach);
  // Counts, on this thread, every decision that read which constexpr and
  // procedural definitions are available. That set grows as the request
  // proceeds, so a raw-result query that read it is not reusable.
  static std::size_t &constexprAvailabilityObservations();
  static void noteConstexprAvailabilityObserved() {
    ++constexprAvailabilityObservations();
  }
  void validateConformanceTypes(const ConformanceDecl &declaration);
  std::optional<std::vector<Diagnostic>> lookupDiagnosticAt(const Token &,
                                                            SourceUnitId);
  [[nodiscard]] std::optional<ConformanceMatch>
  matchConformance(ConceptId id,
                   const std::vector<SemanticType> &arguments) const;
  [[nodiscard]] std::optional<std::vector<SemanticType>>
  classTemplateArguments(const SemanticType &type, ClassId owner) const;
  [[nodiscard]] static bool openConformancePattern(const SemanticType &pattern);
  [[nodiscard]] static bool
  builtinConformanceConstructor(const SemanticType &type);
  [[nodiscard]] static bool
  sameConformanceConstructor(const SemanticType &left,
                             const SemanticType &right);
  [[nodiscard]] std::optional<std::vector<SemanticType>>
  patternInstanceArguments(const SemanticType &pattern,
                           const SemanticType &type) const;
  [[nodiscard]] bool
  conformancePatternsOverlap(const RegisteredConformance &existing,
                             const std::vector<SemanticType> &patterns) const;
  [[nodiscard]] std::optional<ConceptId>
  protocolConceptOwner(const TypeRef &owner,
                       const std::vector<std::string> &fromScope) const;
  [[nodiscard]] SemanticType associatedTypeProjection(
      ConceptId id, std::uint32_t member, std::vector<SemanticType> arguments,
      std::vector<SemanticType> familyArguments = {}) const;
  [[nodiscard]] std::vector<GenericParameterInfo>
  makeAssociatedTypeParameters(const std::vector<GenericParameter> &parameters,
                               const Token &name,
                               const std::vector<std::string> &fromScope,
                               const std::vector<std::string> &enclosingNames);
  void bindAssociatedTypeNames(ConceptId id,
                               const std::vector<SemanticType> &arguments);
  [[nodiscard]] SymbolId associatedTypeSymbol(ConceptId id,
                                              std::uint32_t member) const;
  bool validateAssociatedTypeArguments(const TypeRef &type, ConceptId id,
                                       std::uint32_t member);
  [[nodiscard]] SemanticType
  reduceAssociatedTypeProjection(SemanticType projection) const;
  [[nodiscard]] SemanticType
  protocolOperationType(ConceptId id, const SemanticType &type,
                        const std::vector<SemanticType> &arguments) const;
  [[nodiscard]] const RegisteredConformance *
  enclosingConformance(const std::vector<std::string> &fromScope) const;
  [[nodiscard]] SemanticType
  blockScopeType(const RegisteredConformance &conformance,
                 const SemanticType &type) const;
  [[nodiscard]] std::optional<SemanticType> blockAssociatedType(
      std::string_view name, const std::vector<std::string> &fromScope,
      const std::vector<SemanticType> &familyArguments = {}) const;
  [[nodiscard]] std::optional<SemanticType> ownBlockProjection(
      ConceptId id, std::uint32_t member,
      const std::vector<SemanticType> &arguments,
      const std::vector<std::string> &fromScope,
      const std::vector<SemanticType> &familyArguments = {}) const;
  [[nodiscard]] std::optional<ConstraintFailure> protocolConformanceFailure(
      const AppliedConceptRequirement &requirement) const;
  mutable std::vector<std::pair<ConceptId, std::vector<SemanticType>>>
      activeConformanceRequirements;
  mutable std::size_t conformanceRequirementWork = 0;
  [[nodiscard]] std::optional<std::size_t>
  protocolBorrowContractFailure(const RegisteredConformance &conformance,
                                const std::vector<SemanticType> &binding) const;
  void validateAssociatedTypePath(const TypeRef &type, ConceptId id);
  [[nodiscard]] std::optional<ProtocolOperationTarget>
  protocolOperationTarget(const QualifiedName &callee) const;
  [[nodiscard]] bool analyzeProtocolOperationCall(const Call &expr,
                                                  const QualifiedName &callee,
                                                  ConceptId id);
  // Draft RFC 0015 (semantic_async.cpp).
  [[nodiscard]] ClassId asyncTaskClass() const;
  [[nodiscard]] SemanticType asyncTaskType(SemanticType result) const;
  [[nodiscard]] bool isAsyncTaskType(const SemanticType &type) const;
  // A must-finish value held directly: a task, or a task group (a class whose
  // own field is the group token).
  [[nodiscard]] bool isAsyncTaskGroupType(const SemanticType &type) const;
  [[nodiscard]] bool isMustFinishType(const SemanticType &type) const;
  // The unborrowed-argument rule of [[unborrowed(parameter)]] (async slice 3,
  // std-only until RFC 0004): the argument's complete borrow dependency set
  // is known and empty.
  [[nodiscard]] bool argumentCarriesNoBorrow(const Expr *argument) const;
  void checkUnborrowedArguments(const Call &call, const FunctionInfo &target,
                                std::span<const ExprPtr> arguments);
  [[nodiscard]] std::optional<ConceptId> awaitableConcept() const;
  [[nodiscard]] SemanticType analyzeAwait(const Unary &expr,
                                          const SemanticType &operandType);
  [[nodiscard]] CallerLocationOrigin suspensionLocation(const Token &site);
  [[nodiscard]] std::vector<ResolvedTryablePropagationInfo::ExitWait>
  propagationExitWaits(const Token &site);
  // Whether the current unit imports the standard scheduler, `std.async`.
  [[nodiscard]] bool asyncLibraryVisible() const;
  void checkAsyncDeclaration(const FunctionDecl &stmt,
                             const FunctionInfo *functionInfo);
  // Whether the innermost callable being analyzed is an async body.
  [[nodiscard]] bool insideAsyncBody() const;
  // Async lambdas (RFC 0015 question 12).
  void checkAsyncLambda(const Lambda &lambda, const SemanticType &result);
  void refuseAsyncResult(const Token &site, std::string message);
  [[nodiscard]] bool holdsTask(const SemanticType &type,
                               std::size_t depth = 0) const;
  [[nodiscard]] bool lendsResult(const SemanticType &task) const;
  [[nodiscard]] bool holdsOpaqueResultBorrows(const SemanticType &result) const;
  [[nodiscard]] ResolvedCallInfo taskTakeCall(const SemanticType &task) const;
  [[nodiscard]] bool awaitedTaskLends(const ExprPtr &operand,
                                      const SemanticType &task);
  [[nodiscard]] bool suppliesTask(const SemanticType &type) const;
  void narrowTaskSuppliers(const Call &call, ResolvedCallInfo &resolved) const;
  void checkTaskLambdaArguments(const Call &call);
  [[nodiscard]] bool lambdaHoldsText(const SemanticType &capture) const;
  [[nodiscard]] bool storesCapturedText(const SemanticType &type,
                                        std::size_t depth = 0) const;
  [[nodiscard]] bool mayHideBorrowedArgument(const SemanticType &type,
                                             std::size_t depth = 0) const;
  [[nodiscard]] bool storesTextLambda(const SemanticType &type,
                                      std::size_t depth = 0) const;
  // The parameters whose arguments a task of this signature borrows.
  [[nodiscard]] std::vector<std::size_t>
  asyncBorrowingParameters(std::span<const SemanticType> parameterTypes) const;
  [[nodiscard]] std::optional<std::span<const Parameter>>
  consumedAsyncLambda(const ExprPtr &callee) const;
  [[nodiscard]] bool analyzeOwnedAsyncCall(const Call &expr);
  // A synchronous function whose signature returns a task: its contract is
  // an async call's, over the inputs its body may tie the task to.
  [[nodiscard]] bool relaysTask(const FunctionInfo &function) const;
  [[nodiscard]] static bool dispatchesTask(const FunctionInfo &function);
  // A member whose result is its class's type parameter, selected by dispatch,
  // and a task in this instance.
  [[nodiscard]] bool dispatchedTaskResult(const FunctionDecl &syntax,
                                          const SemanticType &returnType) const;
  [[nodiscard]] const FunctionInfo *taskRelay(const FunctionDecl &syntax) const;
  [[nodiscard]] FunctionInfo::TaskInputs
  returnedTaskInputs(const FunctionInfo &function) const;
  void recordTaskInputs(const FunctionDecl &syntax);
  // Reports a moved object as the receiver of a call whose task borrows it.
  void checkTaskReceiver(const ExprPtr &receiver);
  // The closure of an async lambda's call must outlive the task.
  [[nodiscard]] bool validateAsyncLambdaCallee(const Call &call);
  void recordAsyncLambdaCall(const Call &call, const SemanticType &closureType,
                             AccessMode access,
                             ResolvedLambdaCallInfo &resolved) const;
  void noteImmediateTaskArguments(const Call &call);
  // The call whose loans the analysis reads: a resolved call, or an async
  // lambda's call in the same shape.
  [[nodiscard]] const ResolvedCallInfo *borrowingCall(const Call &call) const;
  // Calls whose task the same full expression consumes: the operand of an
  // `await` and the argument of `std::async::run`.
  std::unordered_set<const Call *> immediateTaskCalls;
  void analyzeAsyncIntrinsicCall(const Call &expr,
                                 const CallableCandidate &declaration);
  // Prefix `?` through the prelude's `std::tryable` protocol concept.
  [[nodiscard]] std::optional<ConceptId> tryableConcept() const;
  [[nodiscard]] std::optional<ResolvedCallInfo>
  protocolOperationCall(const RegisteredConformance &conformance,
                        const std::vector<SemanticType> &binding,
                        std::size_t operation) const;
  [[nodiscard]] bool selectResidualReturn(
      const Unary &expr, const SemanticType &returnType,
      const SemanticType &residualType,
      std::optional<ResolvedConstructionInfo> &construction,
      std::optional<ResolvedCallInfo> &conversion,
      std::optional<SemanticBorrowDependencySet> &conversionBorrow);
  [[nodiscard]] SemanticType
  analyzeTryablePropagation(const Unary &expr, const SemanticType &operandType);
  void reportConformanceError(const Token &site, std::string message,
                              const Token *related = nullptr,
                              std::string relatedMessage = {});
  void registerClassSpecializations(const StmtList &statements,
                                    std::vector<std::string> scope);

  void resolveClassInheritance();

  void detectInheritanceCycle(ClassId id, std::vector<std::uint8_t> &state);

  void collectUniqueAncestors(const ClassInfo &current, ClassId root,
                              std::unordered_set<ClassId> &ancestors);

  void registerFunctionGenericParameters(const StmtList &statements,
                                         std::vector<std::string> scope,
                                         bool classMember);

  [[nodiscard]] static std::optional<std::size_t>
  nativeCArrayCountParameter(const FunctionDecl &function);

  bool bindNamespaceFunctionDefinition(const FunctionDecl &definition,
                                       const Symbol &symbol,
                                       const std::vector<std::string> &scope);
  void registerNamespaceSymbols(const StmtList &statements,
                                std::vector<std::string> scope,
                                bool typesOnly = false);

  void collectClassMembers(const StmtList &statements,
                           std::vector<std::string> scope);

  [[nodiscard]] bool
  byValueTypeReachesClass(const SemanticType &type, const SemanticType &target,
                          std::vector<SemanticType> &visiting,
                          std::vector<SemanticType> &visitingEnums,
                          bool &exhausted) const;

  void validateOrdinaryClassLayouts();
  void validateOrdinaryClassLayout(const SemanticType &type);

  void refreshFunctionPolymorphism(const CallableCandidate &candidate);

  static void refreshOverloadPrivacy(Symbol &symbol);

  void mergeInheritedMember(ClassInfo &owner, const std::string &name,
                            MemberInfo incoming);

  void mergeDeclaredMember(ClassInfo &owner, const std::string &name,
                           MemberInfo local);

  void buildInheritedMembers(ClassId id, std::vector<std::uint8_t> &state);

  void resolveInheritedMembers();

  [[nodiscard]] static const ClassBaseTypeInfo *
  concreteBase(const ClassInfo &owner);

  [[nodiscard]] static const ConstructorInfo *
  defaultConstructor(const ClassInfo &owner);

  [[nodiscard]] static std::size_t
  defaultConstructorCandidateCount(const ClassInfo &owner);

  [[nodiscard]] static bool
  requestsStructuralDefaultConstruction(const ConstructorInfo &constructor);

  [[nodiscard]] static bool hasSourceDestructorBody(const ClassInfo &owner);

  [[nodiscard]] bool
  classCanUseStructuralDefaultConstruction(const ClassInfo &owner) const;

  [[nodiscard]] bool classCanUseStructuralDefaultConstruction(
      const SemanticType &type, std::vector<SemanticType> &visiting) const;
  [[nodiscard]] bool
  classCanUseStructuralDefaultConstruction(const SemanticType &type) const;
  [[nodiscard]] bool
  classCanGenerateDefaultConstructor(const SemanticType &type) const;

  [[nodiscard]] bool
  classCanGenerateDefaultConstructor(const ClassInfo &owner) const;

  [[nodiscard]] bool
  baseHasAccessibleDefaultConstructor(const ClassBaseTypeInfo &base,
                                      ClassId derived) const;

  void
  analyzeBaseConstructorInitializer(const ConstructorInitializer &initializer,
                                    const SemanticType &baseType);

  void reportCAbiRecord(const Token &location, std::string message);

  [[nodiscard]] static bool isC17Keyword(std::string_view spelling);

  [[nodiscard]] static bool
  isNativeBridgeSupportTypeName(std::string_view spelling);

  [[nodiscard]] static bool
  isNativeBridgeObjectMacroName(std::string_view spelling);

  [[nodiscard]] static bool
  isNativeBridgeFunctionMacroName(std::string_view spelling);

  [[nodiscard]] static std::optional<std::string>
  reservedNativeIdentifierConflict(std::string_view spelling,
                                   bool occupiesCFileScope);

  [[nodiscard]] static std::optional<std::string> nativeCIdentifierConflict(
      std::string_view spelling, bool exposedWithExactCSpelling,
      bool occupiesCOrdinaryNamespace, bool followedByLeftParen);

  [[nodiscard]] static bool
  isPortableNativeCIdentifier(std::string_view spelling);

  bool validateNativeCIdentifierSpelling(std::string_view spelling,
                                         const Token &location,
                                         std::string_view diagnosticCode,
                                         std::string_view entity,
                                         bool exposedWithExactCSpelling,
                                         bool occupiesCOrdinaryNamespace,
                                         bool followedByLeftParen = false);

  bool validateNativeCIdentifier(const Token &identifier,
                                 std::string_view diagnosticCode,
                                 std::string_view entity,
                                 bool exposedWithExactCSpelling,
                                 bool occupiesCOrdinaryNamespace,
                                 bool followedByLeftParen = false);

  bool validateNativeFacingNamespaces(const StmtList &declarations,
                                      std::size_t depth = 0);

  void reportCOpaqueHandle(const Token &location, std::string message);

  bool rejectCOpaquePointeeOperation(const SemanticType &pointer,
                                     const Token &location,
                                     std::string_view operation);

  void validateCOpaqueHandles();

  void validateCAbiAccessSpecifiers(const StmtList &members,
                                    const ClassInfo &owner, bool &valid);

  [[nodiscard]] bool cAbiPointerPointeeAllowed(const SemanticType &type) const;

  [[nodiscard]] bool cAbiFieldTypeAllowed(const SemanticType &type) const;

  [[nodiscard]] bool validateCAbiRecordShape(ClassInfo &owner);

  [[nodiscard]] static bool alignCAbiOffset(std::uint64_t value,
                                            std::uint32_t alignment,
                                            std::uint64_t &result);

  [[nodiscard]] std::optional<CAbiRecordLayout>
  computeCAbiRecordLayout(ClassId id, std::vector<std::uint8_t> &state,
                          const std::vector<bool> &shapeValid);

  void reportUnion(const Token &location, std::string message);

  [[nodiscard]] bool unionFieldTypeAllowed(const SemanticType &type) const;

  [[nodiscard]] bool validateUnionShape(ClassInfo &owner);

  [[nodiscard]] std::optional<UnionLayout>
  computeUnionLayout(ClassId id, std::vector<std::uint8_t> &state,
                     const std::vector<bool> &shapeValid);

  void validateUnions();

  void validateNativeRecords();

  void validateStoredReferenceContracts();

  using BorrowSummaryCandidateIndex =
      std::unordered_map<FunctionId, std::vector<CallableCandidate *>>;

  void
  indexFunctionCandidateBorrowSummaries(Symbol &symbol,
                                        BorrowSummaryCandidateIndex &index);

  [[nodiscard]] BorrowSummaryCandidateIndex
  functionCandidateBorrowSummaryIndex();

  void publishFunctionBorrowSummary(
      const FunctionInfo &function,
      const BorrowSummaryCandidateIndex &candidateIndex);

  void collectBorrowReturnExpressions(
      const Stmt *statement, std::vector<const ExprPtr *> &returns,
      std::vector<const VariableDecl *> *locals = nullptr) const;

  [[nodiscard]] std::optional<std::vector<RestoredBorrowField>>
  restoredReferenceFields(const SemanticType &referent);

  void recordRestoredReferenceResult(const FunctionInfo &function);

  struct PredeclaredTextBorrowSource {
    bool known = false;
    bool ownerDependent = false;
    BorrowOriginKind origin = BorrowOriginKind::None;
    std::size_t parameter = 0;
    // A direct text field of the origin (L-OWN-02): the result carries the
    // dependency the caller's value holds in that field, not the origin's.
    SymbolId field = 0;
  };

  [[nodiscard]] PredeclaredTextBorrowSource predeclaredTextBorrowSource(
      const ExprPtr &expression, const FunctionInfo &function,
      const SemanticType &ownerType = SemanticType::Unknown);

  // The direct text field of a read-only formal or the receiver that
  // `expression` reads, when `function` can carry field-level text contracts.
  // With `field`, `expression` names the formal or receiver and the field is
  // given: a helper returns that field of it.
  // A generic class method's receiver is `ownerType` when that names an
  // instance of its class, and otherwise the open class, whose type-parameter
  // fields count with `conditional`.
  [[nodiscard]] std::optional<PredeclaredTextBorrowSource>
  predeclaredTextFieldSource(
      const ExprPtr &expression, const FunctionInfo &function,
      SymbolId field = 0, const SemanticType &ownerType = SemanticType::Unknown,
      bool conditional = false);

  // The declared type of a pure place path over a formal, the receiver, their
  // fields and array elements, and whether its last step selects stored
  // state (a field or an element). With `lexicalLocals`, a lexical binding
  // of the predeclared relay walk shadows formals and fields and roots the
  // path at its own declared type.
  struct PredeclaredPlace {
    SemanticType type = SemanticType::Unknown;
    bool stored = false;
  };
  [[nodiscard]] std::optional<PredeclaredPlace>
  predeclaredPlace(const Expr *expression, const FunctionInfo &function,
                   SemanticType ownerType, bool lexicalLocals = false);

  [[nodiscard]] bool storedTextViewRead(const ExprPtr &expression,
                                        const FunctionInfo &function,
                                        SemanticType ownerType);

  // What a function's returns read, accumulated over the passes of a
  // recursive summary: whether some return's provenance is unknown, the
  // direct origins of its dependent returns, and the contract-formal text
  // fields they read (L-OWN-02). The facts only grow.
  struct TextRelaySources {
    bool unknown = false;
    std::set<std::pair<BorrowOriginKind, std::size_t>> direct;
    std::set<std::tuple<BorrowOriginKind, std::size_t, SymbolId>> fields;

    void add(const PredeclaredTextBorrowSource &source);
    // A summary no further return can change: unknown or two origins.
    [[nodiscard]] bool settled() const { return unknown || direct.size() > 1; }
    friend bool operator==(const TextRelaySources &,
                           const TextRelaySources &) = default;
  };
  [[nodiscard]] static std::optional<FunctionReturnBorrowSummary>
  textRelaySummary(const TextRelaySources &sources);

  // Lexical bindings while predeclaring one text relay: an immutable alias
  // retains its initializer's prospective owner, and every binding keeps its
  // declared type (Unknown when that cannot be named without body analysis).
  // These are prospective contracts; resolved body analysis still proves
  // exact owners.
  struct TextBorrowAlias {
    PredeclaredTextBorrowSource source;
    SemanticType type = SemanticType::Unknown;
  };
  const FunctionDecl *textBorrowAliasFunction = nullptr;
  std::unordered_map<std::string, TextBorrowAlias> textBorrowAliases;

  // The text summaries of the outermost dynamicTextReturnBorrowSummary query,
  // per declaration. A summary whose evaluation read one lower on the stack
  // is provisional until the evaluation that read nothing lower completes.
  struct TextBorrowSummaryEntry {
    const FunctionDecl *declaration = nullptr;
    TextRelaySources sources;
    // The 1-based position on the evaluation stack while its returns are
    // being evaluated, and zero otherwise.
    std::size_t depth = 0;
    // The lowest stack position a provisional summary depends on.
    std::size_t lowestRead = 0;
    bool provisional = false;
    bool complete = false;
  };
  std::deque<TextBorrowSummaryEntry> textBorrowSummaries;
  // Provisional summaries, in the order they were computed.
  std::vector<std::size_t> provisionalTextBorrowSummaries;
  std::size_t textBorrowSummaryDepth = 0;
  // Reference relay summaries being composed, outermost first.
  std::vector<const FunctionDecl *> textReferenceSummaryStack;
  // The contextual construction whose own argument storedBorrowDependencies
  // is reading, rather than its converted value.
  const Expr *contextualTextArgument = nullptr;
  // The switch subject being analyzed, without groupings: a payload-enum
  // field read there is observed in place (notePayloadFieldRead).
  const Expr *observedSwitchSubject = nullptr;
  // A reference local bound to a dependent place: its uses are that place's,
  // so a switch may observe it but it cannot carry the text out (L-OWN-02).
  std::unordered_map<const VariableDecl *, const Expr *>
      dependentReferenceAliases;
  // The lowest stack position the current evaluation has read.
  std::size_t textBorrowReadDepth = std::numeric_limits<std::size_t>::max();
  // Whether a provisional summary grew in the current evaluation.
  bool provisionalTextBorrowGrew = false;

  // Reports an override that writes `this` on its text result although the
  // text of its root, which writes no lifetime, does not borrow the receiver.
  void validateWrittenTextOverride(const FunctionDecl &stmt,
                                   const FunctionInfo &function);

  // Whether `function`'s summary is still being computed: a call to it is
  // recursive and reads its current approximation.
  [[nodiscard]] bool textBorrowSummaryInProgress(const FunctionInfo &function);

  [[nodiscard]] std::optional<FunctionReturnBorrowSummary>
  dynamicTextReturnBorrowSummary(
      const FunctionInfo &function,
      const SemanticType &ownerType = SemanticType::Unknown);
  // `derived` itself or the base it inherits, through classes and
  // interfaces, that instantiates class `base`.
  [[nodiscard]] std::optional<SemanticType>
  inheritedClassInstance(const SemanticType &derived, ClassId base) const;
  // Reports a concrete class whose chain of bases, with the exact
  // specializations that its arguments select, has one class twice, or whose
  // virtual methods would come from another class than its generic form's.
  [[nodiscard]] bool validateSelectedBases(const SemanticType &type,
                                           const Token &location);
  // Reports a member that a concrete class lacks, because its arguments
  // select an exact specialization of the base that declares it.
  [[nodiscard]] bool validateSelectedMember(const SemanticType &objectType,
                                            const MemberInfo &member,
                                            const Token &name);

  // The receiver's direct text field, or text payload of a payload-enum
  // field, that every returned reference to text designates, in a
  // field-contract method.
  [[nodiscard]] std::optional<OwnerlessTextField> textReferenceReturnSummary(
      const FunctionInfo &function,
      const SemanticType &ownerType = SemanticType::Unknown);
  // The receiver payload that `arm` of `selection` relays by reference: the
  // whole arm returns a read-only reference binding of one text payload of
  // the receiver field `this.field` that the switch observes.
  // The relay of the receiver accessor that `returned` calls on `this`: a
  // zero-argument call selecting one read-only method, whose relay a
  // method returning that call composes.
  [[nodiscard]] std::optional<OwnerlessTextField>
  composedTextReference(const ExprPtr &returned, const FunctionInfo &function,
                        const SemanticType &ownerType);
  [[nodiscard]] std::optional<OwnerlessTextField>
  payloadReferenceRelayArm(const SwitchStmt &selection, const SwitchArm &arm,
                           const FunctionInfo &function,
                           const SemanticType &ownerType,
                           bool conditional) const;
  // The one read-only, argument-free, non-virtual method `name` of `owner`:
  // the overload a call `this.name()` on a read-only receiver selects.
  [[nodiscard]] const FunctionInfo *
  readOnlyReceiverAccessor(ClassId owner, const std::string &name) const;
  // The receiver fields that `accessor` returns references to, sorted: every
  // return is `this.field`, or a call `this.other()` of another such
  // accessor, or, in a body that declares nothing, the implicit `field` or
  // `other()`.
  [[nodiscard]] std::optional<std::vector<std::string>>
  accessorReceiverFields(const FunctionInfo &accessor,
                         std::vector<const FunctionInfo *> &visiting) const;
  // The receiver field `accessor` returns a reference to when every return
  // designates that one field.
  [[nodiscard]] std::optional<std::string>
  accessorReceiverField(const FunctionInfo &accessor,
                        std::vector<const FunctionInfo *> &visiting) const;
  // The receiver fields that `subject`, a call `this.accessor()` in a method
  // of `owner`, designates; also an implicit `accessor()` where
  // `implicitMembers` says no local can shadow the name.
  [[nodiscard]] std::optional<std::vector<std::string>>
  receiverAccessorFields(const Expr &subject, ClassId owner,
                         std::vector<const FunctionInfo *> &visiting,
                         bool implicitMembers = false) const;
  // The one receiver field that `subject` designates.
  [[nodiscard]] std::optional<std::string>
  receiverAccessorField(const Expr &subject, ClassId owner,
                        std::vector<const FunctionInfo *> &visiting,
                        bool implicitMembers = false) const;

  [[nodiscard]] std::optional<BorrowOriginPlace>
  globalReturnBorrowPlace(const FunctionInfo &function);

  void resolveFunctionBorrowSummaries();

  void recordClassLifecycles();
  [[nodiscard]] bool
  canGenerateDesignatedConstructor(const ClassInfo &owner) const;
  [[nodiscard]] ResolvedCallArguments
  constructionArguments(const Expr *expression,
                        const ResolvedConstructionInfo *construction) const;
  void registerDesignatedConstructors();
  void analyzeDesignatedInitializer(const DirectInitializer &expr);

  void collectMembers(const StmtList &members, ClassInfo &owner,
                      AccessModifier &access,
                      const Token *mutableGroupOrigin = nullptr);

  [[nodiscard]] static FunctionInfo
  projectCallableDeclaration(const CallableDeclaration &declaration);

  void publishCallableDeclaration(
      const FunctionDecl &function, const CallableCandidate &candidate,
      const std::vector<std::string> &namespaceScope, ClassId ownerClass);

  [[nodiscard]] const ClassInfo *
  capabilityRequirement(const ClassInfo &owner, bool transfer,
                        std::unordered_set<ClassId> &visiting) const;

  void validateInterfaceCapabilities();

  void recordClassTypeIdentities();

  void recordClassFieldSymbols();
  void recordClassTypes();

  [[nodiscard]] static bool
  canMaterializeProgramConstant(const ConstantValue &value);

  [[nodiscard]] static bool
  canDataInitializeProgramConstant(const ConstantValue &value);

  void recordProgramStorageEffect(const Expr &expression,
                                  SemanticBindingKind bindingKind,
                                  SymbolId symbol, OccurrenceRole roles);
  void recordStorageBorrowCleanup(const Symbol &symbol);
  void recordProgramScopeBorrowCleanup();
  [[nodiscard]] std::optional<std::size_t>
  beginProgramFullExpression(const Expr &root);
  [[nodiscard]] std::size_t
  beginProgramFullExpression(const ConstructorInitializer &initializer);
  void finishProgramFullExpression(std::size_t frame);
  void recordProgramTemporary(const Expr &producer, const ExpressionInfo &info);
  void consumeProgramTemporary(const ExprPtr &value);
  void recordProgramExecutedCleanupEffects(const SemanticType &type,
                                           const SourceSpan &span,
                                           bool includeDirect = true);
  void recordProgramReplacementCleanup(const Expr &operation,
                                       const SemanticType &type);
  void recordProgramCallEffectTargets(const Expr &expression);
  [[nodiscard]] bool
  hasExactWholeObjectVirtualTarget(const ResolvedCallInfo &resolved,
                                   const SemanticPlace &receiver);
  [[nodiscard]] bool isPersistentStorageSymbol(SymbolId symbol) const;

  void addProgramEffectEdge(ProgramEffectOwner target, const Expr &expression);

  void clearProgramConstantSubstitutionsInBoundary(const Expr &expression,
                                                   SymbolId symbol);

  void forceProgramStorageBoundaryAccess(const ExprPtr &argument);

  void recordProgramArgumentBoundaryEffects(
      std::span<const SemanticType> parameterTypes,
      ResolvedCallArguments arguments);

  void addProgramEffectEdge(ProgramEffectOwner target, SourceSpan span);

  void addUnknownProgramEffect(const Expr &expression, std::string reason);

  void addUnknownProgramEffect(SourceSpan span, std::string reason);

  [[nodiscard]] const ConstructorInfo *
  programConstructor(ConstructorId id) const;

  void recordProgramConstructorDefaultArgumentEffects(
      const ConstructorInfo *constructor, std::size_t suppliedArguments,
      const SourceSpan &span);

  void recordProgramDefaultConstructionEffects(
      const SemanticType &type, const SourceSpan &span,
      std::unordered_set<ClassId> &visiting);

  void recordProgramDefaultConstructionEffects(const SemanticType &type,
                                               const SourceSpan &span);

  void recordProgramSelectedConstructorEffect(
      const ConstructorInfo *constructor, const SemanticType &constructedType,
      const SourceSpan &span, const std::vector<SemanticType> &types = {},
      const std::vector<CompileTimeValue> &values = {});

  [[nodiscard]] bool hasOpenProgramCleanupShape(const SemanticType &type) const;

  void recordProgramCleanupEffects(const SemanticType &type,
                                   const SourceSpan &span,
                                   std::vector<SemanticType> &visiting,
                                   bool includeDirectDestructor = true);

  void recordProgramCleanupEffects(const SemanticType &type,
                                   const SourceSpan &span,
                                   bool includeDirectDestructor = true);

  // The effect edge of a selected overloaded operator's target function.
  void
  recordProgramOperatorTargetEffects(const Expr &expression,
                                     const ResolvedOperatorInfo &operation);

  void recordProgramCallEffects(const Expr &expression);

  // Whether the construction's closed effects were open and recording stopped.
  [[nodiscard]] bool
  recordProgramConstructionEffects(const Expr &site,
                                   const ResolvedConstructionInfo &construction,
                                   std::size_t suppliedArguments);
  [[nodiscard]] bool
  recordProgramConstructionEffects(const SourceSpan &site,
                                   const ResolvedConstructionInfo &construction,
                                   std::size_t suppliedArguments);

  [[nodiscard]] std::vector<SourceUnitId>
  programInitializationUnitOrder() const;

  void collectProgramInitializationStatement(
      const Stmt &statement, SourceUnitId sourceUnit,
      std::optional<ClassId> enclosingClass,
      std::vector<ProgramInitializationStep> &steps) const;

  void
  collectProgramEntryStatement(const Stmt &statement,
                               const FunctionDecl *&entryDeclaration) const;

  [[nodiscard]] ConstructorId
  findProgramEntryConstructor(const SemanticType &type,
                              std::span<const SemanticType> parameters) const;

  [[nodiscard]] static DefinedFailureOperation
  hostedFailure(const SourceSpan &anchor, DefinedFailureCode code,
                DefinedFailureDetail detail);

  void finalizeHostedProgramEntry(const Program &program);

  void reportProgramInitializationAccess(
      const ProgramInitializationStep &initializer, const SourceSpan &primary,
      const ProgramStorageEffectUse *use, const ProgramUnknownEffect *unknown);

  void
  validateProgramInitializationEffects(const ProgramInitializationPlan &plan);

  void finalizeDeferredProgramConstantSubstitutions(
      const ProgramInitializationPlan &plan);

  void finalizeProgramInitialization(const Program &program);

  [[nodiscard]] SourceUnitId statementSourceUnit(const Stmt &statement) const;

  std::span<const StmtPtr> lambdaStatementTail;
  std::size_t lambdaStatementEventStart = 0;
  // Only the worker replaying the suspended statement sees this prefix.
  std::span<const Expr *const> lambdaReplayEvents;
  std::vector<std::pair<SemanticType, LambdaId>> lambdaSpecializations;
  void analyze(const StmtList &statements);
  void analyzeStatementsInRegion(const StmtList &statements, std::size_t region,
                                 std::size_t statementOffset);

  // Constant loop edges are unreachable for move-state purposes, but the
  // current MIR keeps their structural blocks. Preserve semantic loan uses so
  // HIR/MIR borrow endpoints remain aligned while discarding move states and
  // break/continue exits from the skipped edge.
  void analyzeMoveUnreachable(const StmtPtr &statement);

  SemanticType analyzeMoveUnreachable(const ExprPtr &expression);

  SemanticType analyzeExpectedCallableResultMoveUnreachable(
      const ExprPtr &expression, const SemanticType &expectedType);

  void analyzeConditionalArm(const StmtPtr &statement);

  // A direct loop body is still a distinct dynamic region. Giving unbraced
  // bodies the same region boundary as blocks prevents a loan created before
  // the loop from being mistaken for an iteration-local conditional loan.
  void analyzeLoopBody(const StmtPtr &statement);

  void analyze(const StmtPtr &stmt);

  [[nodiscard]] ExpressionInfo classifyExpression(const Expr &expr,
                                                  SemanticType type) const;

  [[nodiscard]] static FailurePropagationKind
  failurePropagation(CallDispatch dispatch);

  // The logical-size check is identity-bound: the outcome detail names the
  // enclosing trusted default-library container, so a vector or string
  // index failure reports "in vector"/"in string". Any other enclosing
  // context keeps the private-storage detail.
  [[nodiscard]] DefinedFailureDetail storageBoundsCheckDetail() const;

  static void addFailureOutcome(DefinedFailureOperation &operation,
                                DefinedFailureCode code,
                                DefinedFailureDetail detail);

  [[nodiscard]] static std::optional<DefinedFailureDetail>
  arithmeticFailureDetail(TokenKind operation);

  void addIntegerOperationFailures(
      DefinedFailureOperation &operation, TokenKind token,
      const SemanticType &resultType,
      const SemanticType &countType = SemanticType::Unknown) const;

  [[nodiscard]] static bool
  numericConversionMayFail(const SemanticType &source,
                           const SemanticType &target);

  [[nodiscard]] SemanticType
  compoundIntermediateType(TokenKind operation, const SemanticType &target,
                           const SemanticType &right,
                           const Expr *leftExpression,
                           const Expr *rightExpression) const;

  void addCompoundConversionFailure(DefinedFailureOperation &operation,
                                    TokenKind token, const SemanticType &target,
                                    const SemanticType &right,
                                    const Expr *leftExpression,
                                    const Expr *rightExpression) const;

  [[nodiscard]] DefinedFailureDetail uniqueOwnerAccessDetail() const;

  [[nodiscard]] DefinedFailureOperation
  classifyDefinedFailure(const Expr &expr, const ExpressionInfo &info) const;

  SemanticType analyze(const Expr &expr);

  SemanticType analyze(const Expr &expr, OccurrenceRole requestedRoles);

  void discardResult(const ExprPtr &expr);
  // Reports a used result of a built-in assignment to a move-only type.
  void checkAssignmentResultUse(const Expr &expr, const SemanticType &result);

  SemanticType analyze(const ExprPtr &expr);

  SemanticType analyze(const ExprPtr &expr, OccurrenceRole roles);

  SemanticType
  analyzeExpectedCallableResult(const ExprPtr &expr,
                                const SemanticType &expectedType,
                                bool inferFromInstantiation = false);

  SemanticType analyzeInitializer(const ExprPtr &expr,
                                  const SemanticType &expectedType,
                                  bool allowExactNullConstruction = false,
                                  bool allowDeclarationConstruction = false);

  [[nodiscard]] bool
  declarationConstructionApplies(const ExprPtr &expr,
                                 const SemanticType &declaredType,
                                 const SemanticType &initializerType);

  SemanticType
  analyzeDeclarationConstruction(const ExprPtr &expr,
                                 const SemanticType &declaredType,
                                 const SemanticType &initializerType);

  // Whether a declaration's initializer of another type could convert to the
  // declared type through an implicit conversion operator of its class.
  [[nodiscard]] bool
  declarationConversionApplies(const ExprPtr &expr,
                               const SemanticType &declaredType,
                               const SemanticType &initializerType);

  SemanticType analyzeDeclarationConversion(const ExprPtr &expr,
                                            const SemanticType &declaredType,
                                            const SemanticType &initializerType,
                                            bool constructionApplies);

  // A declaration initializer whose value an implicit constructor or implicit
  // conversion operator converts to the declared type.
  [[nodiscard]] bool
  recordsDeclarationConversion(const Expr &initializer) const {
    return semanticModel.recordsContextualConstruction(initializer) ||
           semanticModel.recordsContextualConversion(initializer);
  }

  [[nodiscard]] std::vector<ProjectedRawPointerOrigins>
  contextualConstructionRawFields(const Expr &initializer,
                                  const SemanticType &type);

  // The hint for a declaration no implicit conversion accepts, with the
  // explicit spelling that selects any constructor or conversion operator.
  [[nodiscard]] static std::string
  implicitConstructionHint(const std::string &explicitSpelling) {
    return "Only a constructor or conversion operator declared 'implicit' "
           "converts a declaration's initializer; write '" +
           explicitSpelling + "' to convert explicitly.";
  }

  [[nodiscard]] bool isDefaultLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isPreludeUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isThreadLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isAtomicLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isMutexLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isMemoryLibraryUnit(SourceUnitId sourceUnit) const;
  [[nodiscard]] bool isStorageLibraryUnit(SourceUnitId sourceUnit) const;
  struct TextViewOverload {
    const CallableCandidate *candidate;
    std::vector<std::size_t> ephemeralBorrowArguments;
    std::vector<std::size_t> contextualIntegerLiteralArguments;
  };

  [[nodiscard]] std::vector<CallableCandidate>
  textViewAdapters(std::string_view name, std::string_view libraryUnit) const;
  [[nodiscard]] std::vector<CallableCandidate>
  textViewMemberFactories(std::string_view member) const;
  [[nodiscard]] std::optional<CallableCandidate>
  textViewMemberFactory(std::string_view member) const;
  [[nodiscard]] std::vector<TextViewOverload>
  matchTextViewOverloads(std::span<const CallableCandidate> candidates,
                         std::span<const ExprPtr *const> inputs,
                         std::span<const SemanticType> types);
  [[nodiscard]] bool isOptionalLibraryUnit(SourceUnitId sourceUnit) const;
  [[nodiscard]] bool isPolymorphicLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool isSourceLocationLibraryUnit(SourceUnitId sourceUnit) const;
  [[nodiscard]] bool isMetaLibraryUnit(SourceUnitId sourceUnit) const;

  // ---- Compile-time reflection (std/meta) ----
  [[nodiscard]] static std::optional<CompilerTypeKind>
  compilerTypeKind(std::string_view binding);
  [[nodiscard]] ClassId compilerTypeClass(CompilerTypeKind kind) const;
  // Rewrites a concrete instance of a computed compiler type to the type it
  // denotes; every other type is returned unchanged.
  [[nodiscard]] SemanticType rewriteCompilerType(SemanticType type) const;
  struct MetaFieldFacts {
    std::string name;
    bool isPublic = false;
    SemanticType type = SemanticType::Unknown;
    const VariableDecl *declaration = nullptr;
  };
  [[nodiscard]] std::uint64_t metaFieldCount(const SemanticType &type) const;
  [[nodiscard]] std::uint64_t metaTypeKind(const SemanticType &type) const;
  [[nodiscard]] std::optional<MetaFieldFacts>
  metaFieldFacts(const SemanticType &owner, std::uint64_t index) const;
  // The element types of a `constexpr for` sequence value, or nullopt when
  // the type is not a class whose generic arguments are one type pack.
  [[nodiscard]] std::optional<std::vector<SemanticType>>
  compileTimeSequenceElements(const SemanticType &type) const;
  // Whether `T()` is a constant the bounded evaluator can produce, which
  // decides whether a `constexpr for` element binding is constexpr.
  [[nodiscard]] bool
  isConstexprDefaultConstructible(const SemanticType &type) const;
  void analyzeMetaIntrinsicCall(const Call &expr,
                                const CallableCandidate &declaration);
  [[nodiscard]] std::optional<ConstantValue>
  metaIntrinsicConstant(const ResolvedCallInfo &call,
                        const ConstexprInterpreter &context) const;
  [[nodiscard]] bool
  metaQueryAcceptsOpenSubject(IntrinsicKind intrinsic,
                              const SemanticType &subject) const;
  [[nodiscard]] bool
  metaHasStableDeclarations(const SemanticType &subject) const;
  [[nodiscard]] bool mayNameLifetime(const SemanticType &type,
                                     std::vector<SemanticType> &visiting) const;
  [[nodiscard]] std::string
  objectTypeIdentity(const SemanticType &subject) const;
  [[nodiscard]] std::optional<ConstantValue>
  metaQueryConstant(IntrinsicKind intrinsic, const SemanticType &subject,
                    const std::optional<SemanticType> &attribute,
                    std::optional<std::uint64_t> index,
                    std::optional<std::uint64_t> second) const;
  // Why a concrete reflection query has no constant: {code, message}.
  [[nodiscard]] std::pair<std::string, std::string>
  metaQueryFailure(IntrinsicKind intrinsic, const SemanticType &subject,
                   std::optional<std::uint64_t> index,
                   std::optional<std::uint64_t> second) const;
  struct MetaEnumeratorFacts {
    std::string name;
    ConstantValue value;
    std::vector<SemanticType> payloadTypes;
    std::vector<std::string> payloadNames;
    bool payloadEnum = false;
  };
  // Enumerator `index`, in declaration order, of enum `type` (generic
  // instances substituted), or nullopt when `type` is not an enum or the
  // index is out of range.
  [[nodiscard]] std::optional<MetaEnumeratorFacts>
  metaEnumeratorFacts(const SemanticType &type, std::uint64_t index) const;
  [[nodiscard]] std::uint64_t
  metaEnumeratorCount(const SemanticType &type) const;
  // The expanded type arguments of a class or enum instance.
  [[nodiscard]] std::vector<SemanticType>
  metaTypeArguments(const SemanticType &type) const;
  struct MetaMethodFacts {
    std::string name;
    const FunctionDecl *declaration = nullptr;
    bool staticMember = false;
    bool operatorMethod = false;
    bool constexprFunction = false;
    bool virtualMethod = false;
    bool mutableReceiver = false;
    bool publicAccess = false;
    bool consumingReceiver = false;
    bool requiresUnsafe = false;
    bool generic = false;
    bool constrained = false;
    // The result never borrows the receiver: it carries no borrowed state,
    // or its signature writes every region in the class's own lifetime
    // parameters, `static`, or regions its parameters supply.
    bool resultOutlivesReceiver = false;
    SemanticType returnType = SemanticType::Unknown;
    std::vector<SemanticType> parameterTypes;
    std::vector<std::string> parameterNames;
  };
  // Method `index` of class `type` in declaration order (operators and
  // static methods included; constructors and destructors excluded), with
  // the instance's substitution applied; nullopt when out of range.
  [[nodiscard]] std::optional<MetaMethodFacts>
  metaMethodFacts(const SemanticType &type, std::uint64_t index) const;
  [[nodiscard]] std::vector<const FunctionDecl *>
  metaMethodDeclarations(const SemanticType &type) const;
  struct MetaConstructorFacts {
    const ConstructorDecl *declaration = nullptr;
    std::vector<SemanticType> parameterTypes;
    std::vector<std::string> parameterNames;
  };
  [[nodiscard]] std::optional<MetaConstructorFacts>
  metaConstructorFacts(const SemanticType &type, std::uint64_t index) const;
  // Source line of a reflected declaration: kind 0 type, 1 field,
  // 2 enumerator, 3 method, 4 constructor; nullopt when unavailable.
  [[nodiscard]] std::optional<std::uint64_t>
  metaDeclarationLine(const SemanticType &type, std::uint64_t kind,
                      std::uint64_t index) const;
  // The name that it is the line of.
  [[nodiscard]] const Token *metaDeclarationName(const SemanticType &type,
                                                 std::uint64_t kind,
                                                 std::uint64_t index) const;
  [[nodiscard]] std::string metaDeclarationFile(const SemanticType &type) const;
  // std::meta::construct: the call constructs `T` through its designated
  // constructor from the call's arguments.
  void analyzeMetaConstructCall(const Call &expr);
  // Set while analyzeMetaConstructCall resolves the construction: the
  // designated constructor is the only candidate.
  bool selectingDesignatedConstructor = false;
  // Whether the receiver of a reflected access can be dropped without
  // changing observable behaviour (no call that is not a metaobject default
  // construction).
  [[nodiscard]] bool isEffectFreeMetaReceiver(const Expr &expression) const;
  // Whether `type` is `owner` or publicly derives from it.
  [[nodiscard]] bool isSameOrDerivedClass(const SemanticType &type,
                                          const SemanticType &owner) const;
  void analyzeMetaFieldAccess(const Call &expr, const Get &member,
                              const SemanticType &fieldObject,
                              bool mutableAccess);
  void analyzeMetaMethodInvoke(const Call &expr, const Get &member,
                               const SemanticType &methodObject);
  // An aliased reflected call enters ordinary call resolution with exactly
  // the declaration named by its metaobject, never a fresh overload search.
  std::unordered_map<const Get *, const FunctionDecl *> reflectedMethodTargets;
  // Set while the synthesized projection of a reflected field access is
  // analysed: a `[[reflect_private]]` owner then admits its private fields.
  bool analyzingReflectedFieldAccess = false;
  // Set while a lambda's capture list is analysed. A borrowing capture
  // borrows a named local or parameter; an enclosing closure's capture is
  // neither, so it is no place a capture initializer can borrow from.
  bool analyzingCaptureList = false;
  // ---- Declared attributes ----
  // Evaluates every `[[ns::name(args)]]` application once per declaration at
  // the start of the body phase, before any body can query it.
  void analyzeDeclarationAttributes();
  void analyzeDeclarationAttributeList(
      const std::vector<DeclarationAttribute> &attributes, const Stmt &owner);
  std::unordered_set<const Stmt *> analyzedDeclarationAttributeOwners;
  // The attributes of class `subject`, or of its instance field `index`;
  // nullptr when `subject` is not a class or the index is out of range, and a
  // pointer to an empty list when the declaration has none.
  [[nodiscard]] const std::vector<ResolvedDeclarationAttribute> *
  declarationAttributesOf(const SemanticType &subject,
                          std::optional<std::uint64_t> index) const;
  const std::vector<ResolvedDeclarationAttribute> noDeclarationAttributes;
  void analyzeMetaFieldDefault(const Call &expr, const Get &member,
                               const SemanticType &fieldObject);
  void analyzeMetaAttributeAccess(const Call &expr, const Get &member,
                                  const SemanticType &metaObject,
                                  bool typeSubject);
  // `attribute<A>().field`: aliases the read to a literal of the field's
  // constant so run-time code carries the constant, not the attribute object.
  [[nodiscard]] bool foldAttributeMemberRead(const Get &expr,
                                             const SemanticType &objectType);
  // A source expression denoting `value` with exact type `type`, or nullptr
  // when the constant has no literal spelling (aggregates).
  [[nodiscard]] ExprPtr constantLiteralExpression(const ConstantValue &value,
                                                  const SemanticType &type,
                                                  const Token &anchor) const;
  // The keyword token naming a builtin scalar type (`uint32_t`, `bool`...),
  // generated at `anchor`; nullopt for every other type.
  [[nodiscard]] static std::optional<Token>
  builtinTypeToken(const SemanticType &type, const Token &anchor);
  // std::meta::reflectable: a struct or class whose instance fields are all
  // public, or one declared [[reflect_private]].
  [[nodiscard]] bool isReflectableType(const SemanticType &type) const;
  // The element binding of the `constexpr for` copy being analysed and the
  // element it is initialized with; visitCallExpr binds the generated
  // initializer to a default construction of that element.
  struct ExpansionSite {
    LambdaSite site;
    std::uint32_t parent = 0;
  };
  [[nodiscard]] std::vector<LambdaSite>
  lambdaSites(const Token &bracket, std::uint32_t expansion) const;
  struct ConstexprForFrame {
    std::uint32_t expansion = 0;
    ExpansionSite origin{};
    const Call *initializer = nullptr;
    SemanticType element = SemanticType::Unknown;
  };
  std::vector<ConstexprForFrame> constexprForFrames;
  // Expansion ids stamped on the tokens of each expanded copy, and the
  // copies themselves until the model adopts them.
  std::uint32_t nextExpansion = 0;
  std::vector<StmtPtr> expansionArena;
  std::vector<std::shared_ptr<const Expr>> synthesizedExpressions;
  // Deferred statement helpers borrow no closure environment. Each expansion
  // retains definition-site lookup for its body and caller-site lookup for
  // substituted arguments. Flow/loans remain those of the calling body.
  struct MacroLookupContext {
    struct ScopeOverlay {
      std::size_t index = 0;
      std::shared_ptr<const ScopeIdentity> identity;
    };
    std::vector<std::string> namespaceScope;
    SourceUnitId sourceUnit = 0;
    std::optional<ClassId> ownerClass;
    bool staticMember = false;
    bool definition = false;
    // A constructed identifier's diagnostic span cannot provide import
    // authority.
    std::size_t definitionOffset = 0;
    // Opaque identity of a syntax::fresh binder, independent of its spelling.
    std::uint32_t localBindingIdentity = 0;
    // A definition may see only lexical frames created within its expansion.
    // Captured argument syntax is capped at the invocation's lexical depth so
    // later macro-local binders cannot capture same-spelled caller names.
    std::size_t localScopeBegin = 0;
    std::optional<std::size_t> localScopeEnd;
    std::size_t lexicalLambdaDepth = 0;
    // A query can add synthetic locals without exposing intervening macro
    // frames. Identity, not a reused numeric index, owns that permission.
    std::vector<ScopeOverlay> queryScopes;
    std::size_t declarationOrder = 0;
    // Generated syntax keeps definition-site name lookup, but a sealed
    // expression can evaluate bodies available at its invocation.
    std::optional<std::size_t> evaluationOrder;
    std::optional<CallerLocationOrigin> caller;
    std::optional<Token> invocation;
    // Expression copies retain the lexical identity of caller-written
    // lambdas independently of their fresh lookup/binding expansion domain.
    std::optional<std::uint32_t> callableSourceExpansion;
    // Immediate lexical caller, even when diagnostics use the outermost call.
    std::optional<ExpansionSite> origin;
    std::unordered_map<std::string, SemanticType> types;
    std::unordered_map<std::string, CompileTimeValue> values;
  };
  std::unordered_map<std::uint32_t, MacroLookupContext> macroLookup;
  // A speculative worker is confined to the lifetime of its caller. Read
  // earlier expansion domains through that caller instead of repeatedly
  // copying the growing domain map; newly expanded syntax stays local.
  const Impl *macroLookupBase = nullptr;
  struct MacroLookupScope {
    Impl &owner;
    std::vector<std::string> namespaceScope;
    SourceUnitId sourceUnit;
    std::optional<ClassId> ownerClass;
    bool staticMember;
    std::size_t declarationOrder;
    MacroLookupScope(Impl &owner, const MacroLookupContext &context);
    ~MacroLookupScope();
  };
  bool macroProbe = false;
  const Call *macroProbeCall = nullptr;
  const Call *macroStatementCall = nullptr;
  const ExpressionStmt *macroStatementContext = nullptr;
  std::unordered_set<const Expr *> macroProbeArguments;
  // Active nested expansions, and the bodies expanded so far by the
  // outermost written invocation that contains them
  // (CompileLimits::macroDepth and ::macroExpansions).
  std::size_t macroExpansionDepth = 0;
  std::size_t macroExpandedBodies = 0;
  // That outermost invocation, named by limit diagnostics, and whether it
  // already reported exhausting a limit (reported once per invocation).
  std::optional<SourceSpan> macroOutermostInvocation;
  bool macroLimitReported = false;
  std::vector<std::pair<const FunctionDecl *, std::size_t>> macroActiveBodies;
  [[nodiscard]] const MacroLookupContext *
  macroContext(const Token &token) const;
  [[nodiscard]] std::string localSymbolKey(const Token &token) const;
  struct PortableExpansions {
    std::map<std::uint32_t, std::size_t> fresh;
    std::vector<int> &callLines;
  };
  // What `macroContext` says, by names that another build has too. Nothing if
  // some of it has none.
  [[nodiscard]] std::optional<std::string>
  portableContext(std::uint32_t expansion, PortableExpansions &) const;
  // The lambda as another build would find it. Nothing if it could not tell.
  [[nodiscard]] std::shared_ptr<const WrittenLambda>
  writtenLambda(const Lambda &, const std::vector<LambdaCaptureInfo> &,
                const ScopeStack &enclosing) const;
  // Of the whole program, which every worker of this analyzer shares.
  mutable std::shared_ptr<const DeclarationNames> declarationNames;
  [[nodiscard]] const DeclarationNames *namedDeclarations() const;
  // Those whose callable parameters a record states.
  std::unordered_set<const FunctionDecl *> boundCallables;
  void bindRecordedCallables();
  void declareRecordedStatics();
  // Names the function that is analyzed, for the storage that it declares.
  [[nodiscard]] std::string staticOwnerName();
  // See "The order of checks".
  void askForBody(const FunctionDecl *body);
  void advanceTo(const FunctionDecl &declaration);
  void reachRecorded(const FunctionDecl &body);
  void replayBody(const Token &name, const FunctionDecl *function);
  void replayAsks(const std::vector<BodyAsk> &asks);
  [[nodiscard]] const std::vector<BodyAsk> *
  recordedAsks(const Token &name) const;
  [[nodiscard]] const FunctionDecl *functionAt(const BodyPlace &place);
  [[nodiscard]] bool ofPackage(const FunctionDecl &body) const;
  [[nodiscard]] bool unfinished(const FunctionDecl &body) const;
  [[nodiscard]] bool sameOrder(const std::vector<BodyAsk> &asks);
  void recordAsks();
  [[nodiscard]] std::vector<BodyAsk> askedBy(const Token &asker) const;
  struct MacroLocalScopeRange {
    std::size_t begin = 0;
    std::size_t end = 0;
    std::span<const MacroLookupContext::ScopeOverlay> overlays;

    [[nodiscard]] bool contains(std::size_t index, const Scope &scope) const {
      return (index >= begin && index < end) ||
             std::any_of(overlays.begin(), overlays.end(),
                         [&](const auto &entry) {
                           return entry.index == index && entry.identity &&
                                  entry.identity == scope.identity;
                         });
    }
  };
  [[nodiscard]] MacroLocalScopeRange
  macroLocalScopeRange(const Token &token) const;
  void copyRequestSessionForSpeculativeModel(Impl &probe);
  [[nodiscard]] bool
  analyzeMacroCall(const Call &call, const ExpressionStmt *statement = nullptr);
  bool analyzeCapturedCall(const Call &call);
  bool executeProceduralMacro(const Call &call, const FunctionDecl &definition,
                              std::size_t groupStart);
  std::shared_ptr<ConstexprWorkBudget> proceduralWork;
  std::shared_ptr<SyntaxBudget> proceduralSyntaxBudget;
  struct ProceduralCachedExpansion {
    std::string key;
    GenericSubstitution genericContext;
    SealedSyntaxExpression sealed;
    std::uint32_t caller = 0, definition = 0;
    std::vector<std::uint32_t> fresh;
    SyntaxBudget storage;
    std::size_t retainedBytes = 0;
    std::size_t steps = 0;
    bool nativeObjectLayout = false;
    std::vector<Diagnostic> warnings;
    // The written invocation this result was produced for: its source, the
    // byte range of its captured arguments and the line of their first token.
    // A portable reuse moves every location inside that range to the new
    // invocation; `portableKey` is empty when the result cannot move.
    std::string portableKey;
    TokenSourceName source;
    std::size_t sourceBegin = 0, sourceEnd = 0;
    int sourceLine = 0;
    // Files the evaluation observed through std.macro (RFC 0018). Within one
    // analysis every read comes from the same build snapshot, so a reuse
    // observes the same bytes and needs no revalidation.
    std::vector<MacroObservation> observations;
  };
  // Reuse within this analysis only; no editor-preamble or process cache
  // retains these frontend contexts. Bound retained cache memory. An exact
  // key names one invocation in its lexical context. A portable key names
  // only what a procedural body can observe (the definition, the limits and
  // the written argument tokens relative to their start), so equal arguments
  // written elsewhere replay one evaluation at their own locations.
  std::vector<ProceduralCachedExpansion> proceduralExpansions;
  std::unordered_map<std::string, std::size_t> proceduralPortableExpansions;
  std::size_t proceduralCacheBytes = 0;

  struct ActiveProceduralExpansion {
    // Recursion compares the selected function and the observable input text.
    std::pair<FunctionId, std::string> request;
    const Call *invocation;
    // Set only once the result is sealed, while its caller checks it.
    std::shared_ptr<const Expr> expression;
  };
  std::vector<ActiveProceduralExpansion> proceduralActive;
  bool allowProceduralSyntaxType = false;
  std::unordered_map<std::string, bool> proceduralNameKinds;
  [[nodiscard]] std::unique_ptr<Impl> makeMacroProbe(const Call &call);
  struct MacroResultRegion {
    const FunctionDecl *function = nullptr;
    std::size_t lambdaDepth = 0;
    std::uint32_t expansion = 0;
    SemanticType type = SemanticType::Unknown;
    std::vector<std::pair<const ReturnStmt *, ScopeStack>> exits;
  };
  std::vector<MacroResultRegion> macroResultRegions;
  [[nodiscard]] bool analyzeMacroReturn(const ReturnStmt &statement);
  void adoptCallableTypeDiscovery(const Impl &probe, const SemanticType &type);
  [[nodiscard]] bool
  analyzeMacroSelection(const Call &call, const CallableCandidate &selected,
                        const std::vector<SemanticType> &typeArguments,
                        const std::vector<CompileTimeValue> &valueArguments);
  [[nodiscard]] bool validMacroBody(const Stmt &statement,
                                    std::size_t ownLoopDepth = 0) const;
  // Bodies expanded by `constexpr for` inside the declaration being analysed
  // (CompileLimits::constexprForCopies).
  std::size_t constexprForExpandedBodies = 0;

  [[nodiscard]] bool isNumericLibraryUnit(SourceUnitId sourceUnit) const;
  [[nodiscard]] bool isSimdLibraryUnit(SourceUnitId sourceUnit) const;
  [[nodiscard]] bool isAsyncLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool
  isFunctionPointerLibraryUnit(SourceUnitId sourceUnit) const;

  [[nodiscard]] bool
  isDefaultLibraryStorageBorrowCarrier(const ClassInfo &owner) const;

  [[nodiscard]] bool
  isDefaultLibraryMutexGuardCarrier(const ClassInfo &owner) const;

  [[nodiscard]] bool isDefaultLibraryStorageBorrowParameter(
      const ClassInfo &owner, const SemanticType &parameterType) const;

  [[nodiscard]] AccessModifier memberAccess(ClassId ownerId,
                                            const Token &declaration) const;

  [[nodiscard]] AccessModifier memberAccess(const Token &declaration) const;

  [[nodiscard]] AccessModifier
  functionAccess(const FunctionInfo *function) const;

  [[nodiscard]] static AccessModifier
  constructorAccess(const ClassInfo &owner, const ConstructorDecl *declaration);

  SymbolId recordToolingSymbol(
      const Token &name, SymbolKind kind, std::string qualified,
      const SemanticType &type, bool mutableBinding = false,
      bool definition = true, AccessModifier access = AccessModifier::Public,
      bool staticMember = false, bool internalLinkage = false,
      bool compilerPrivate = false, bool instanceDependentType = false);

  [[nodiscard]] SymbolId symbolForDeclaration(const Token &name) const;

  [[nodiscard]] static SymbolKind
  bindingSymbolKind(SemanticBindingKind bindingKind);

  SymbolId recordBindingSymbol(
      const Token &name, const SemanticType &type, bool mutableBinding,
      SemanticBindingKind bindingKind, ClassId ownerClass = 0,
      std::string_view resolvedQualifiedName = {}, bool staticMember = false,
      bool internalLinkage = false, bool instanceDependentType = false);

  SymbolId recordFunctionSymbol(const FunctionDecl &declaration);

  SymbolId toolingSymbolFor(const Symbol &symbol);

  [[nodiscard]] const GenericParameterInfo *
  genericParameterInfo(GenericParameterId id) const;

  void recordGenericParameterUse(const Token &use,
                                 const CompileTimeValue &value,
                                 OccurrenceRole role);

  void recordArrayExtentUses(const ArrayExtentExpr &extent);

  void recordTypeUse(const TypeRef &type);

  void recordQualifiedPathUses(const NamePath &path,
                               bool finalSegmentIsNamespace = false);

  SymbolId recordBindingOccurrence(const Token &name, const SemanticType &type,
                                   bool mutableBinding,
                                   SemanticBindingKind bindingKind,
                                   bool staticMember = false,
                                   bool internalLinkage = false,
                                   bool instanceDependentType = false,
                                   bool threadLocal = false);

  [[nodiscard]] bool
  validateThreadLocalDeclaration(const VariableDecl &declaration);
  void recordThreadLocalDeclaration(const VariableDecl &declaration);
  [[nodiscard]] bool isThreadLocalStorage(SymbolId symbol) const;
  [[nodiscard]] bool isThreadLocalDataOnly(const VariableDecl &declaration,
                                           const SemanticType &type) const;
  [[nodiscard]] DefinedFailureOperation
  threadLocalEnsureFailure(SymbolId symbol, const Token &site) const;

  SymbolId recordParameterBinding(const Parameter &parameter,
                                  const SemanticType &type);

  [[nodiscard]] static std::optional<std::size_t>
  genericParameterIndex(std::span<const GenericParameterInfo> parameters,
                        GenericParameterId id);

  [[nodiscard]] static bool
  sameSignatureValue(const CompileTimeValue &left,
                     std::span<const GenericParameterInfo> leftParameters,
                     const CompileTimeValue &right,
                     std::span<const GenericParameterInfo> rightParameters);

  [[nodiscard]] static bool
  sameSignatureType(const SemanticType &left,
                    std::span<const GenericParameterInfo> leftParameters,
                    const SemanticType &right,
                    std::span<const GenericParameterInfo> rightParameters);

  [[nodiscard]] static bool
  sameFunctionSignature(const CallableCandidate &left,
                        const CallableCandidate &right);

  [[nodiscard]] static bool
  isConversionOperator(const CallableCandidate &candidate) {
    return candidate.declaration != nullptr &&
           candidate.declaration->operatorName() &&
           candidate.declaration->operatorName()->kind ==
               OverloadedOperator::Conversion;
  }

  [[nodiscard]] static bool
  sameConstructorSignature(const ConstructorInfo &left,
                           const ConstructorInfo &right);

  bool appendFunctionOverload(Symbol &existing, Symbol incoming,
                              const Token &name);

  bool declare(const Token &name, SemanticType type, bool assignable,
               SemanticBindingKind bindingKind,
               const VariableDecl *variableDeclaration = nullptr,
               const Parameter *parameterDeclaration = nullptr,
               std::optional<ConstantValue> constant = std::nullopt);

  bool declare(const Token &name, Symbol symbol);

  bool
  declareNamespaceSymbol(const std::vector<std::string> &scope,
                         const Token &name, SemanticType type, bool assignable,
                         bool internalLinkage = false,
                         SymbolId toolingSymbol = 0,
                         const VariableDecl *variableDeclaration = nullptr,
                         std::optional<ConstantValue> constant = std::nullopt);

  bool declareNamespaceSymbol(const std::vector<std::string> &scope,
                              const Token &name, Symbol symbol);
  bool declareNamespaceSymbol(const std::vector<std::string> &scope,
                              const Token &name, Symbol symbol,
                              bool validateOnly);

  [[nodiscard]] static bool directNamespaceChild(std::string_view qualified,
                                                 std::string_view parent,
                                                 std::string &name);

  [[nodiscard]] SemanticCompletionCandidateKind
  completionKind(const Symbol &symbol) const;

  void appendSymbolCompletions(
      std::vector<SemanticCompletionCandidateRecord> &result,
      const std::string &name, const std::string &qualifiedName,
      const Symbol &symbol, std::size_t scopeDistance,
      bool substitutedCallable = false, bool mutableReceiver = true,
      const SemanticType &receiverType = SemanticType::Unknown) const;

  void appendNamespaceChildren(
      std::vector<SemanticCompletionCandidateRecord> &result,
      const std::string &parent, std::size_t scopeDistance,
      std::unordered_set<std::string> *seen = nullptr) const;

  void captureUnqualifiedCompletion(const Token &completion);

  void captureQualifiedCompletion(const NamePath &path,
                                  const TypeRef *ownerType = nullptr,
                                  bool typeOnly = false);

  void captureMemberCompletion(const Token &completion,
                               const SemanticType &objectType,
                               bool mutableReceiver);

  [[nodiscard]] std::optional<UsingBinding>
  resolveUsingDeclaration(const UsingDecl &declaration,
                          const std::vector<std::string> &scope);
  [[nodiscard]] bool visibleUsingMember(const std::string &key,
                                        const Token &use) const;
  [[nodiscard]] std::optional<std::string>
  usingQualifiedName(const Token &use, const std::vector<std::string> &scope,
                     bool *ambiguous = nullptr) const;

  [[nodiscard]] const Symbol *resolve(const Token &name) const;
  void suggestVisibleLocalName(const Token &name, Diagnostic &diagnostic) const;
  [[nodiscard]] const Symbol *
  resolveAsyncEntryReference(const NamePath &path) const;
  [[nodiscard]] const Symbol *
  resolveGeneratedTestReference(const NamePath &path) const;

  [[nodiscard]] Symbol *resolveMutable(const Token &name);

  [[nodiscard]] Symbol *resolvePlaceSymbol(const Token &name);

  [[nodiscard]] std::vector<ResolvedNamespaceSegment>
  resolveNamespaceSegments(const NamePath &path,
                           const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<std::string>
  resolveNamespacePath(const NamePath &path,
                       const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<std::string>
  resolveNamespacePath(const NamePath &path) const;

  [[nodiscard]] const Symbol *resolveQualified(const NamePath &path) const;

  [[nodiscard]] Symbol *resolveQualifiedPlaceSymbol(const NamePath &path);

  // The flow-state carrier of a class static field once body analysis has
  // sealed the catalog; any other symbol is its own carrier.
  [[nodiscard]] Symbol *staticFieldFlowSymbol(Symbol &member);

  [[nodiscard]] std::optional<std::string> resolveInitialNamespaceGlobally(
      const Token &name, const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<std::string>
  resolveNamespacePathGlobally(const NamePath &path,
                               const std::vector<std::string> &fromScope) const;

  [[nodiscard]] const Symbol *resolveGlobally(const Token &name) const;

  [[nodiscard]] const Symbol *
  resolveQualifiedGlobally(const NamePath &path) const;

  [[nodiscard]] SourceUnitId declarationSourceUnit(const Symbol &symbol) const;

  bool reportInvisibleDeclaration(const Token &use, std::string name,
                                  const Token &declaration,
                                  SourceUnitId declarationUnit);

  bool reportInvisibleSymbol(const Token &use, std::string name,
                             const Symbol *symbol);

  [[nodiscard]] std::optional<ResolvedTypeAlias>
  resolveTypeAliasPath(const NamePath &path,
                       const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<ResolvedTypeAlias>
  resolveMemberTypeAlias(ClassId owner, const std::string &name) const;

  [[nodiscard]] std::optional<ResolvedTypeAlias>
  resolveTypeAliasPath(const TypeRef &type,
                       const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<TypeAliasId>
  resolveTypeAliasPathGlobally(const NamePath &path,
                               const std::vector<std::string> &fromScope) const;

  [[nodiscard]] bool validateTypeAliasAccess(const ResolvedTypeAlias &alias,
                                             const Token &use);

  [[nodiscard]] std::optional<ConceptId>
  resolveConceptPath(const NamePath &path,
                     const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<ConceptId>
  resolveConceptPathGlobally(const NamePath &path,
                             const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<ClassId>
  resolveClassPath(const NamePath &path,
                   const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<ClassId>
  resolveClassPathGlobally(const NamePath &path,
                           const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<EnumId>
  resolveEnumPath(const NamePath &path,
                  const std::vector<std::string> &fromScope) const;

  [[nodiscard]] std::optional<EnumId>
  resolveEnumPathGlobally(const NamePath &path,
                          const std::vector<std::string> &fromScope) const;

  [[nodiscard]] const EnumeratorRecord *
  resolveEnumerator(const NamePath &path, bool global = false) const;
  [[nodiscard]] std::optional<EnumeratorRecord>
  resolveEnumerator(const QualifiedName &expression) const;

  [[nodiscard]] std::optional<EnumeratorRecord>
  payloadEnumeratorForCallee(const ExprPtr &callee) const;

  void analyzePayloadConstruction(const Call &call,
                                  const EnumeratorRecord &enumerator);

  // `consumingSubject` is true when the switch consumes its subject (a
  // prvalue or an explicit std::move); by-value bindings then move their
  // fields out instead of copying them.
  [[nodiscard]] std::optional<ResolvedPayloadPatternInfo>
  analyzePayloadSwitchPattern(const ExprPtr &expression,
                              const SemanticType &subjectType,
                              bool consumingSubject);

  // Inspect the symbol selected in the active caller scope. No captured
  // arguments, parser diagnostics, macro execution or body demands enter this
  // query.
  struct MacroInputDiscovery {
    enum class Status {
      Missing,
      Conflict,
      InvalidSignature,
      SameUnit,
      NotYetVisible,
      Resolved
    };
    Status status = Status::Missing;
    const FunctionDecl *declaration = nullptr;
    std::optional<ProceduralInputKind> input;
  };
  [[nodiscard]] MacroInputDiscovery
  discoverMacroInput(const std::optional<Symbol> &symbol,
                     const Call &call) const;

  [[nodiscard]] std::optional<Symbol>
  resolveExpressionSymbol(const ExprPtr &expression) const;

  [[nodiscard]] bool isMutableTarget(const ExprPtr &expression) const;

  [[nodiscard]] bool isMutableObject(const ExprPtr &expression) const;

  [[nodiscard]] static bool isThisObject(const ExprPtr &expression);

  [[nodiscard]] bool receiverRestrictionActive() const;

  [[nodiscard]] std::optional<ResolvedFieldUse>
  receiverRestrictedField(const Token &use, const Symbol &symbol) const;

  [[nodiscard]] std::optional<ResolvedFieldUse>
  receiverRestrictedField(const ExprPtr &expression) const;

  [[nodiscard]] std::optional<ResolvedFieldUse>
  receiverRestrictedMemberRoot(const ExprPtr &object, const Token &memberUse,
                               const Symbol &member) const;

  void appendReceiverRestrictionContext(Diagnostic &diagnostic,
                                        const ResolvedFieldUse &root) const;

  bool reportReceiverRestrictedMutation(const Token &writtenField,
                                        const ResolvedFieldUse &root);

  [[nodiscard]] static const Token *
  receiverRestrictedWrittenField(const ExprPtr &expression);

  bool reportReceiverRestrictedMutation(const ExprPtr &targetExpression);

  bool reportReceiverRestrictedReference(const ExprPtr &initializer);

  [[nodiscard]] SemanticType memberAccessObjectType(const Get &member) const;

  [[nodiscard]] SemanticType memberAccessObjectType(const Set &member) const;

  [[nodiscard]] bool memberReceiverIsMutable(const Get &member) const;

  enum class FreshTemporaryValueFailure {
    None,
    NotClassValue,
    ExplicitMove,
    NonConcreteRecord,
    BorrowedState,
    UnstableBorrowOwner,
    UnsupportedProducer,
  };

  struct FreshTemporaryValueAssessment {
    bool eligible = false;
    FreshTemporaryValueFailure failure =
        FreshTemporaryValueFailure::NotClassValue;
    SemanticType type = SemanticType::Unknown;
  };

  [[nodiscard]] const Expr *
  transparentTemporaryProducer(const ExprPtr &expression) const;

  // Whether `type` is an enum with payload alternatives: a self-contained
  // aggregate value like a class or struct, unlike a scalar-backed enum.
  [[nodiscard]] bool payloadEnumType(const SemanticType &type) const;

  // A fresh self-contained class, struct or payload-enum value that one call
  // may borrow transiently, as opposed to an existing place or a value that
  // carries borrowed state.
  [[nodiscard]] FreshTemporaryValueAssessment
  freshTemporaryValue(const ExprPtr &expression) const;

  // Shared carrier admission for receivers and reference arguments. Receivers
  // require stable owners; call-scoped arguments may use full-expression
  // owners whose lifetime is proved by MIR.
  [[nodiscard]] FreshTemporaryValueAssessment
  freshTemporaryBorrowValue(const ExprPtr &expression,
                            bool allowFullExpressionOwners = false);

  [[nodiscard]] FreshTemporaryValueAssessment
  freshTemporaryReceiverValue(const ExprPtr &expression);

  [[nodiscard]] bool
  freshTemporaryMethodSupported(const CallableCandidate &function) const;

  [[nodiscard]] bool
  freshTemporaryMutableIndirection(const CallableCandidate &function) const;

  // A read-only method that returns one direct text field of its receiver
  // (L-OWN-02).
  [[nodiscard]] bool
  receiverTextFieldRelay(const CallableCandidate &function) const;
  [[nodiscard]] bool
  receiverClassRegionRelay(const CallableCandidate &function) const;

  [[nodiscard]] CallReceiverMode receiverModeForObject(
      const ExprPtr &receiver, const CallableCandidate &function,
      bool allowFreshTemporary, bool consumingReceiver = false);
  [[nodiscard]] bool consumingReceiverValue(const ExprPtr &receiver) const;

  [[nodiscard]] CallReceiverMode
  callReceiverMode(const ExprPtr &callee, const CallableCandidate &function);

  [[nodiscard]] static bool receiverModeAllowsMutation(CallReceiverMode mode);

  void reportMutableReceiverFailure(const ExprPtr &receiver,
                                    const Token &location,
                                    const CallableCandidate &function,
                                    std::string_view operation);

  [[nodiscard]] const ClassInfo *classInfo(const SemanticType &type) const;

  [[nodiscard]] bool isDefaultLibraryClass(const SemanticType &type,
                                           std::string_view expectedName) const;

  [[nodiscard]] std::optional<FunctionId>
  ownedProgramEntryAppendFunction(const FunctionDecl &declaration,
                                  const FunctionInfo &function) const;

  [[nodiscard]] ClassInfo &classInfo(ClassId id);

  [[nodiscard]] const ClassInfo &classInfo(ClassId id) const;

  // The contextual use of `expression`'s result, when its enclosing
  // expression or statement supplied one.
  [[nodiscard]] std::optional<ResultUse>
  resultUseFor(const Expr &expression) const;
  // The access a result of `type` needs under `use`: projections through
  // fields keep the outer use, a member or operator whose every overload has
  // one receiver capability decides it, and an accessor pair defers to its
  // own use. Unknown when a step cannot be resolved.
  [[nodiscard]] ResultUseAccess accessorResultUse(const ResultUse &use,
                                                  SemanticType type) const;
  // True when `operation` on `receiver` is an accessor pair whose result
  // `use` only reads.
  [[nodiscard]] bool
  readOnlyAccessorOperator(const std::optional<ResultUse> &use,
                           const SemanticType &receiver,
                           OverloadedOperator operation) const;
  // Whether `expression` can be an accessor's result or pass its own use on
  // to one. Only these forms read a contextual use.
  [[nodiscard]] static bool consultsResultUse(const Expr *expression);
  // Sets the use of one child expression for the scope's lifetime.
  class ResultUseScope {
  public:
    ResultUseScope(Impl &impl, const Expr *expression,
                   std::vector<ResultUseStep> steps, ResultUseAccess top,
                   bool arrowCallee = false)
        : impl_(impl), active_(consultsResultUse(expression)) {
      if (active_)
        set(expression, std::move(steps), top, arrowCallee);
    }
    // A use passed through unchanged, as by a grouping or a conditional arm.
    ResultUseScope(Impl &impl, const Expr *expression,
                   const std::optional<ResultUse> &use)
        : impl_(impl), active_(use && consultsResultUse(expression)) {
      if (active_)
        set(expression, use->steps, use->top);
    }
    ~ResultUseScope() {
      if (active_)
        impl_.contextualResultUse = std::move(saved_);
    }
    ResultUseScope(const ResultUseScope &) = delete;
    ResultUseScope &operator=(const ResultUseScope &) = delete;

  private:
    void set(const Expr *expression, std::vector<ResultUseStep> steps,
             ResultUseAccess top, bool arrowCallee = false) {
      saved_ = std::move(impl_.contextualResultUse);
      impl_.contextualResultUse = ResultUse{.expression = expression,
                                            .steps = std::move(steps),
                                            .top = top,
                                            .arrowCallee = arrowCallee};
    }

    Impl &impl_;
    bool active_ = false;
    std::optional<ResultUse> saved_;
  };
  // A child's use after one more projection of the parent's result.
  [[nodiscard]] static std::vector<ResultUseStep>
  prependResultUseStep(ResultUseStep step,
                       const std::optional<ResultUse> &parent);
  [[nodiscard]] static ResultUseStep
  operatorResultUseStep(OverloadedOperator operation) {
    return {.kind = ResultUseStep::Kind::Operator, .operation = operation};
  }
  [[nodiscard]] static ResultUseStep
  bindResultUseStep(std::vector<SemanticType> targets) {
    return {.kind = ResultUseStep::Kind::Bind, .targets = std::move(targets)};
  }
  // The Bind step for the argument of `operation` on `receiver`; none when
  // its parameter is not known.
  [[nodiscard]] std::optional<ResultUseStep>
  operatorArgumentUse(const SemanticType &receiver,
                      OverloadedOperator operation) const;
  // Analyzes a subscript's index or a compound assignment's right operand.
  [[nodiscard]] SemanticType
  analyzeOperatorArgument(const ExprPtr &argument, const SemanticType &receiver,
                          std::optional<OverloadedOperator> operation);
  // The Bind step for each argument of `expr`, from the parameters at its
  // position in every candidate of the callee; none when they are not known.
  [[nodiscard]] std::vector<std::optional<ResultUseStep>>
  argumentResultUses(const Call &expr, const SemanticType &calleeType,
                     const std::optional<Symbol> &callee) const;
  [[nodiscard]] std::vector<std::optional<ResultUseStep>>
  constructorArgumentResultUses(const SemanticType &type,
                                std::size_t argumentCount) const;

  [[nodiscard]] const MemberInfo *findMember(const SemanticType &objectType,
                                             const Token &name) const;

  [[nodiscard]] const MemberInfo *
  resolveMember(const SemanticType &objectType, const Token &name,
                std::optional<AccessMode> fieldAccess);

  [[nodiscard]] std::string typeSpelling(const SemanticType &type) const;

  [[nodiscard]] bool tracksValueState(const Symbol &symbol) const;

  static constexpr std::string_view receiverStateName = "__gti_receiver_state";

  void declareReceiverState();

  [[nodiscard]] Symbol *receiverStateSymbol();

  [[nodiscard]] SemanticPlace placeForSymbol(Symbol &symbol);

  [[nodiscard]] std::optional<PlaceProjection>
  fixedArrayIndexProjection(const SemanticType &objectType,
                            const ExprPtr &index, const Expr &selectionSource);

  [[nodiscard]] PlaceKey placeKey(const SemanticPlace &place) const;

  [[nodiscard]] static bool located(const SemanticPlace &place);
  [[nodiscard]] SemanticPlace semanticPlace(const Expr *expression);

  [[nodiscard]] SemanticPlace semanticPlace(const ExprPtr &expression);

  [[nodiscard]] SemanticPlace semanticPlace(const Set &expression);

  [[nodiscard]] SemanticPlace semanticPlace(const IndexSet &expression);

  [[nodiscard]] PlaceKey
  projectedPlaceKey(const SemanticPlace &place,
                    std::span<const PlaceProjection> projections) const;

  [[nodiscard]] static ValueState
  projectedValueState(const Symbol &root,
                      std::span<const PlaceProjection> projections);

  [[nodiscard]] const ProjectedValueState *
  unavailableProjectedState(const SemanticPlace &place,
                            bool includeIndirectDescendants = false) const;

  [[nodiscard]] const ProjectedValueState *
  unavailableAncestorState(const SemanticPlace &place) const;

  [[nodiscard]] bool samePlace(const SemanticPlace &left,
                               const SemanticPlace &right) const;

  [[nodiscard]] SemanticPlace movedSourcePlace(const ExprPtr &expression);

  void setProjectedValueState(const SemanticPlace &place, ValueState state,
                              const Token &origin);
  static void appendMoveContext(Diagnostic &diagnostic,
                                const SemanticMoveOrigins &origins);
  void appendReadOnlyPlaceContext(Diagnostic &diagnostic,
                                  const ExprPtr &expression) const;

  void reinitializePlace(const SemanticPlace &place);

  [[nodiscard]] std::string
  projectedPlaceSpelling(std::string root,
                         const std::vector<PlaceProjection> &projections) const;

  void reportUnavailablePlace(const Token &use,
                              const ProjectedValueState &state,
                              const SemanticPlace *place = nullptr);

  void validateProjectedPlaceRead(const Expr &expression);

  // The receiver is read before the arguments, but used after them: an
  // argument must not have moved it.
  [[nodiscard]] bool validateCallReceiverAvailable(const SemanticPlace &place,
                                                   const Token &use,
                                                   const Token &location);

  SemanticType analyzeProjectionBase(const ExprPtr &expression);

  void requireInitializedReceiver(const Token &location);

  [[nodiscard]] bool packRequiresMove(const SemanticType &type) const;

  void reportUnavailableValue(const Token &use, const Symbol &symbol,
                              std::string_view name = {});

  [[nodiscard]] static ValueState mergedValueState(ValueState left,
                                                   ValueState right);

  [[nodiscard]] static std::vector<ProjectedValueState>
  mergedProjectedValueStates(const Symbol &left, const Symbol &right);

  void mergeValueStates(const ScopeStack &base, const ScopeStack &left,
                        const ScopeStack &right, bool leftCanFallThrough = true,
                        bool rightCanFallThrough = true);

  [[nodiscard]] ScopeStack
  mergedValueStates(const ScopeStack &base,
                    const std::vector<ScopeStack> &states);

  void applyMoveStates(const ScopeStack &source);

  // Replaces the current scope state with `source` without reallocating the
  // Symbol of any binding present in both. An enclosing expression may hold a
  // SemanticPlace (whose root points into `scopes`) across the analysis of a
  // nested expression, so expression-level flow joins restore through this
  // rather than assigning or moving a whole ScopeStack into `scopes`.
  void restoreScopeState(const ScopeStack &source);

  void beginValueControlFlow(ValueControlFlowKind kind, const Stmt &statement);

  [[nodiscard]] ValueControlFlowContext endValueControlFlow();

  void recordValueControlFlowExit(bool isBreak);

  [[nodiscard]] static std::vector<ValueControlFlowContext>
  mergedValueControlFlow(const std::vector<ValueControlFlowContext> &base,
                         const std::vector<ValueControlFlowContext> &left,
                         const std::vector<ValueControlFlowContext> &right);

  void validateLoopBackedge(const ScopeStack &beforeLoop,
                            const ScopeStack &backedge, const Token &location);

  [[nodiscard]] SemanticSourceDebugTables *activeSourceDebugTables();
  void beginSourceDebugBody(SourceDebugBodyKind kind, const void *source,
                            const SourceSpan &extent,
                            std::span<const Parameter> parameters = {},
                            const void *creator = nullptr,
                            std::size_t expansion = 0);
  void recordSourceDebugStatement(const Stmt &statement);
  void recordSourceDebugExpression(const Expr &expression);
  void recordSourceDebugLocal(const VariableDecl &declaration);
  void beginScope();
  void endScope();

  void report(const Token &token, std::string message,
              std::string code = "GTI-S2000");

  void requireUnsafe(const Expr &expression, UnsafeOperationKind operation,
                     const Token &token, std::string_view description);
  void enterUnsafeRegion(const Token &keyword, bool expression);
  void leaveUnsafeRegion();

  [[nodiscard]] std::vector<RawPointerOrigin>
  rawPointerOrigins(const ExprPtr &expression);
  [[nodiscard]] std::vector<RawPointerOrigin>
  rawPointerOrigins(const Expr *expression);
  [[nodiscard]] std::vector<ProjectedRawPointerOrigins>
  rawPointerFields(const Expr *expression);
  [[nodiscard]] std::vector<ProjectedRawPointerOrigins>
  rawPointerFieldsAt(const PlaceKey &place);
  [[nodiscard]] std::vector<std::vector<PlaceProjection>>
  rawPointerFieldPaths(const SemanticType &type);
  [[nodiscard]] std::vector<SemanticType>
  rawPointerTypesAt(const SemanticType &type,
                    const std::vector<PlaceProjection> &projections);
  [[nodiscard]] std::vector<RawPointerOrigin>
  rawCallPointerOrigins(const Expr &expression, bool includeProduced = true);
  [[nodiscard]] std::vector<ProjectedRawPointerOrigins>
  rawProducedFields(const Expr &expression,
                    const std::vector<RawResultField> *fields = nullptr,
                    const RawInvocation *invocation = nullptr,
                    const ResolvedConstructionInfo *contextual = nullptr);
  [[nodiscard]] std::shared_ptr<RawResultQuery>
  rawResultQuery(const Call &call, const ResolvedCallInfo &resolved);
  [[nodiscard]] std::shared_ptr<RawResultQuery>
  rawResultQuery(const ResolvedCallInfo &resolved, SemanticType owner);
  [[nodiscard]] std::shared_ptr<RawResultQuery>
  rawConstructorResultQuery(const ResolvedConstructionInfo &resolved);
  void runRawResultQuery(const std::shared_ptr<RawResultQuery> &query);
  void recordRawResult(const ExprPtr &expression);
  void recordEmptyReturnRawResult(const ReturnStmt &statement);
  void recordRawConstructorResult(const ConstructorDecl &constructor);
  void
  collectRawResultFields(const std::vector<ProjectedRawPointerOrigins> &fields,
                         const std::vector<Parameter> &parameters,
                         const std::vector<SemanticType> &parameterTypes,
                         bool constructedReceiver,
                         std::vector<RawResultField> *output = nullptr);
  std::vector<RawProgramStorageState> saveRawProgramStorage();
  void restoreRawProgramStorage(std::vector<RawProgramStorageState> state);
  void recordRawWrite(const SemanticPlace &place,
                      const std::vector<ProjectedRawPointerOrigins> &fields,
                      bool strong);
  void applyRawCallWrites(const Expr &expression,
                          const RawInvocation *invocation = nullptr);
  void applyUnknownRawWrite(const SemanticPlace &place,
                            const SemanticType &type, const SourceSpan &span,
                            std::size_t query = 0);
  void applyRawCleanupWrites(
      const SemanticType &type, const SourceSpan &span,
      const std::vector<ProjectedRawPointerOrigins> &fields = {});
  void applyRawAliasWrites(std::vector<ProjectedRawPointerOrigins> fields,
                           const SemanticType &type, const SourceSpan &span);
  void
  applyRawPointerFields(const SemanticPlace &place,
                        const std::vector<ProjectedRawPointerOrigins> &fields,
                        bool strong);
  static bool rawWritesAreLinear(const StmtList &statements);
  [[nodiscard]] Symbol *rawPointerRoot(const PlaceKey &place);
  // Roots that every namespace index missed, valid while those indexes keep
  // the membership generations recorded with them. Most audit roots are
  // body-local bindings of other bodies, which no namespace index holds, so
  // a miss otherwise rescans every visible symbol of every source unit.
  std::vector<std::uint64_t> rawRootMissGenerations;
  std::vector<std::uint64_t> rawRootGenerationScratch;
  std::unordered_set<SymbolId> rawRootMisses;
  // Membership generations of the namespace indexes, in search order.
  void namespaceIndexGenerations(std::vector<std::uint64_t> &generations,
                                 const DeclarationIndex<Symbol> *current);
  // Namespace program-storage bindings (globals and static fields), in the
  // indexes' iteration order, valid for the recorded generations. Their raw
  // pointer types are still checked per use: a binding's type is refined in
  // place without changing index membership.
  std::vector<RawProgramStorageState> rawStorageBindings;
  std::vector<std::uint64_t> rawStorageBindingGenerations;
  // Replaces program storage's raw facts with symbolic inputs, so a cached
  // source-result summary describes the storage rather than one caller's
  // current value.
  void seedRawStorageInput(Symbol &symbol);
  // The symbolic raw-pointer facts seedRawStorageInput gives a binding at
  // this place, or nothing when the place has no identity.
  struct RawStorageInputFacts {
    std::vector<RawPointerOrigin> origins;
    std::vector<ProjectedRawPointerOrigins> fields;
  };
  [[nodiscard]] std::optional<RawStorageInputFacts>
  rawStorageInputFacts(const PlaceKey &place, const Symbol &symbol);
  // The facts for a global or static field binding.
  [[nodiscard]] std::optional<RawStorageInputFacts>
  rawStorageInputFacts(const Symbol &symbol);
  void preserveRawCallWrites(const Call &call);
  void invalidateRawCallOrigins(const Call *call,
                                const RawInvocation *invocation = nullptr);
  void
  applyRawPointerLifetimeInvalidations(RawPointerOrigin &origin,
                                       const std::vector<PlaceKey> &places);
  void assignRawPointerFields(const SemanticPlace &place, const Expr *value);
  std::vector<SemanticPlace> rawPointerStoragePlaces(const SemanticPlace &place,
                                                     bool &weak);
  void invalidateRawPointerOrigins(const SemanticPlace &place);
  static void
  mergeRawPointerFields(std::vector<ProjectedRawPointerOrigins> &target,
                        const std::vector<ProjectedRawPointerOrigins> &source);
  static void
  mergeRawPointerOrigins(std::vector<RawPointerOrigin> &target,
                         const std::vector<RawPointerOrigin> &source);
  void validateRawPointerAccess(const ExprPtr &pointer, const Token &site,
                                AccessMode access);
  void validateRawPointerOrigins(const std::vector<RawPointerOrigin> &origins,
                                 const Token &site, AccessMode access,
                                 bool checksLoans = true);
  void recordRawAccess(const std::vector<RawPointerOrigin> &origins,
                       const Token &site, AccessMode access, bool checksLoans);
  void validateRawCallAccesses(const Expr &expression,
                               const RawInvocation *invocation = nullptr);
  void applyRawOperatorInvocation(const Expr &expression,
                                  const RawInvocation &invocation,
                                  bool contextual, bool projection);
  [[nodiscard]] bool rawDispatchAccessFree(const ResolvedCallInfo &resolved,
                                           const SemanticPlace &receiver);
  void beginRawPointerLoop();
  void endRawPointerLoop(const ScopeStack &backedge, bool reachable);
  std::shared_ptr<RawPointerLoopUse>
  deferredRawPointerLoopUse(const ExprPtr &pointer, const Token &site);
  std::shared_ptr<RawPointerLoopUse>
  deferredRawPointerLoopUse(const std::vector<RawPointerOrigin> &origins,
                            const Token &site);
  [[nodiscard]] std::optional<Diagnostic>
  rawPointerLifetimeDiagnostic(const RawPointerOrigin &origin,
                               const Token &site);
  void publishRawLifetimeDiagnostic(const Diagnostic &diagnostic);

  [[nodiscard]] static bool containsRawPointer(const SemanticType &type);

  // A type name written where a value is required (issue #322). Reports
  // "'T' names a type, not a value" and returns true for a TypeName type.
  bool reportTypeUsedAsValue(const Expr &expression, const SemanticType &type);
  void requireBool(const ExprPtr &expression, SemanticType type,
                   const Token &token, std::string_view message);

  [[nodiscard]] static bool
  acceptsContextualIntegerOperand(TokenKind operation);

  [[nodiscard]] static const LiteralExpr *
  contextualIntegerLiteral(const Expr *expression, bool allowSign = true);

  [[nodiscard]] static bool isContextualIntegerLiteral(const Expr *expression);

  [[nodiscard]] static bool
  isContextualIntegerArithmetic(const Expr *expression);
  SemanticType
  materializeContextualIntegerArithmetic(const Expr &expression,
                                         const SemanticType &target);

  // A written integer literal with a numeric suffix (`10u8`), optionally
  // parenthesized and optionally carrying one sign. Its type is the suffix
  // type; it never adopts a contextual type.
  [[nodiscard]] static const LiteralExpr *
  suffixedIntegerLiteral(const Expr *expression, bool allowSign = true);

  [[nodiscard]] static SemanticType integerSuffixType(NumericSuffix suffix);

  // Reports a suffixed literal whose signed value is outside its suffix type.
  void checkSuffixedIntegerLiteralRange(const Expr &expression,
                                        const LiteralExpr &literal);

  SemanticType analyzeContextualIntegerOperand(const ExprPtr &expression,
                                               SemanticType target);

  [[nodiscard]] std::pair<SemanticType, SemanticType>
  analyzeBinaryOperands(const Binary &expression);

  void requireNumeric(SemanticType left, SemanticType right,
                      const Token &token);

  void requireOrdered(SemanticType left, SemanticType right,
                      const Token &token);

  void requireInteger(SemanticType left, SemanticType right,
                      const Token &token);

  void validateIntegerDivisor(const Token &operation, const Expr *right);

  void validateCompoundAssignment(const Token &operation, SemanticType target,
                                  SemanticType value,
                                  const Expr *valueExpression);

  void validateShiftCount(SemanticType result, const Expr *right,
                          const Token &token);

  [[nodiscard]] static bool isInteger(SemanticType type);

  [[nodiscard]] static bool constraintImplies(GenericConstraintSet actual,
                                              GenericConstraintKind required);
  [[nodiscard]] static GenericConstraintSet
  impliedConstraints(GenericConstraintSet constraints);

  [[nodiscard]] GenericConstraintSet
  constraintOf(const SemanticType &type) const;

  [[nodiscard]] bool isNumeric(SemanticType type) const;

  [[nodiscard]] bool isOrdered(SemanticType type) const;

  [[nodiscard]] bool isIntegral(SemanticType type) const;

  [[nodiscard]] bool isSignedNumeric(SemanticType type) const;

  [[nodiscard]] static bool isSignedInteger(SemanticType type);

  [[nodiscard]] static bool isUnsignedInteger(SemanticType type);

  [[nodiscard]] static int integerRank(SemanticType type);

  struct IntegerConstant {
    bool negative = false;
    std::uint64_t magnitude = 0;
  };

  [[nodiscard]] std::optional<IntegerConstant>
  contextualIntegerConstant(const Expr *expression);

  [[nodiscard]] static bool integerFits(SemanticType type,
                                        IntegerConstant value);

  [[nodiscard]] static std::optional<IntegerConstant>
  integerConstant(const Expr *expression);

  [[nodiscard]] std::optional<SwitchCaseValue>
  switchCaseConstant(const Expr *expression,
                     const SemanticType &subjectType) const;

  [[nodiscard]] static bool integerRangeFits(SemanticType target,
                                             SemanticType value);

  [[nodiscard]] static SemanticType promotedInteger(SemanticType type);

  [[nodiscard]] SemanticType widerInteger(SemanticType left,
                                          SemanticType right) const;

  [[nodiscard]] static bool canConvertToUnsigned(SemanticType originalType,
                                                 const Expr *expression,
                                                 SemanticType unsignedTarget);

  [[nodiscard]] static bool isContextuallyBool(const SemanticType &type);

  [[nodiscard]] SemanticType numericResult(SemanticType left,
                                           SemanticType right,
                                           const Expr *leftExpression,
                                           const Expr *rightExpression) const;

  [[nodiscard]] bool isOwnershipAssignable(const SemanticType &target,
                                           const SemanticType &value,
                                           const ExprPtr &expression) const;

  [[nodiscard]] bool isOwnershipAssignment(const SemanticType &target,
                                           const SemanticType &value,
                                           const ExprPtr &expression,
                                           const SemanticPlace &destination);

  [[nodiscard]] static bool isAssignable(SemanticType target,
                                         SemanticType value,
                                         const Expr *expression = nullptr);

  [[nodiscard]] bool isComparable(SemanticType left, SemanticType right,
                                  const Expr *leftExpression,
                                  const Expr *rightExpression) const;

  [[nodiscard]] SemanticType
  baseTypeOf(const TypeRef &type,
             const std::vector<std::string> &fromScope) const;

  [[nodiscard]] SemanticType
  typeOf(const TypeRef &type, const std::vector<std::string> &fromScope) const;

  [[nodiscard]] SemanticType typeOf(const TypeRef &type) const;

  [[nodiscard]] SemanticType
  typeOf(const TypeRef &type, Mutability mutability,
         const std::vector<std::string> &fromScope) const;

  [[nodiscard]] SemanticType typeOf(const TypeRef &type,
                                    Mutability mutability) const;

  [[nodiscard]] SemanticType
  typeOf(const Parameter &parameter,
         const std::vector<std::string> &fromScope) const;

  [[nodiscard]] SemanticType typeOf(const Parameter &parameter) const;
  [[nodiscard]] SemanticType
  parameterBindingType(const Parameter &parameter) const;

  [[nodiscard]] static SemanticType literalType(const Literal &literal);

  [[nodiscard]] static Token expressionToken(const Expr &expression);

  [[nodiscard]] static Token expressionToken(const ExprPtr &expr);

  [[nodiscard]] static Token callableToken(const ExprPtr &callee);

  // Registration owns declaration identities and lookup indexes. Body and
  // concrete-instance analysis share this one request-local catalog; they do
  // not rebuild declaration authority in a second table. The catalog is
  // sealed after the ordered registration prepasses complete.
  struct SemanticCatalog {
    std::unordered_set<std::string> namespaces;
    std::unordered_set<std::string> ambiguousPublications;
    std::unordered_map<std::string, SymbolId> namespaceToolingSymbols;
    DeclarationIndex<NamespaceAliasInfo> namespaceAliases;
    std::unordered_map<SourceUnitId, std::vector<UsingBinding>>
        namespaceUsingDeclarations;
    SymbolId compilerPrivateNamespaceSymbol = 0;
    DeclarationIndex<TypeAliasId> typeAliasIds;
    std::vector<RegisteredTypeAlias> typeAliases;
    DeclarationIndex<ConceptId> conceptIds;
    std::vector<RegisteredConcept> concepts;
    DeclarationIndex<Symbol> namespaceSymbols;
    std::unordered_map<SourceUnitId, DeclarationIndex<Symbol>>
        internalNamespaceSymbols;
    DeclarationIndex<ClassId> classIds;
    DeclarationIndex<EnumId> enumIds;
    std::unordered_map<SourceUnitId, std::unordered_set<std::string>>
        visibleNamespaces;
    std::unordered_map<SourceUnitId, DeclarationIndex<NamespaceAliasInfo>>
        visibleNamespaceAliases;
    std::unordered_map<SourceUnitId, DeclarationIndex<TypeAliasId>>
        visibleTypeAliasIds;
    std::unordered_map<SourceUnitId, DeclarationIndex<ConceptId>>
        visibleConceptIds;
    std::unordered_map<SourceUnitId, DeclarationIndex<Symbol>>
        visibleNamespaceSymbols;
    std::unordered_map<SourceUnitId, DeclarationIndex<ClassId>> visibleClassIds;
    std::unordered_map<SourceUnitId, DeclarationIndex<EnumId>> visibleEnumIds;
    std::unordered_map<const ClassDecl *, ClassId> classDeclIds;
    std::unordered_map<const ConceptDecl *, ConceptId> conceptDeclIds;
    std::unordered_map<const FunctionDecl *, std::vector<GenericParameterInfo>>
        functionGenericParameters;
    std::unordered_map<const FunctionDecl *, std::vector<GenericParameterInfo>>
        definitionOwnerGenericParameters;
    std::unordered_map<std::string, std::vector<ConstraintPredicateDeclaration>>
        constraintPredicateDeclarations;
    struct CallableRegistry {
      std::unordered_map<const FunctionDecl *, CallableDeclaration *> bySyntax;
      std::vector<std::unique_ptr<CallableDeclaration>> records;
    };

    [[nodiscard]] const CallableRegistry &callables() const {
      return *callableRegistry;
    }
    [[nodiscard]] CallableRegistry &writableCallables() {
      assert(!sealed && callableRegistry.use_count() == 1);
      return *callableRegistry;
    }
    std::unordered_map<const ConstructorDecl *,
                       std::vector<GenericParameterInfo>>
        constructorGenericParameters;
    std::unordered_map<std::string, const VariableDecl *>
        rootNativeStorageSymbols;
    std::unordered_map<std::string, std::vector<GlobalBorrowStorageInfo>>
        globalBorrowStorage;
    std::unordered_map<GenericParameterId, GenericConstraintSet>
        genericConstraints;
    std::unordered_map<GenericParameterId, ConceptId> genericConstraintConcepts;
    // Trusted @compiler_type bindings are declaration identities, just like
    // the class catalog. Every concrete/speculative snapshot must retain
    // this registry to rewrite computed types under the same authority.
    std::unordered_map<CompilerTypeKind, ClassId> compilerTypeClasses;
    std::vector<ClassInfo> classes;
    std::vector<ExactClassSpecialization> exactClassSpecializations;
    std::vector<RegisteredConformance> conformances;
    std::vector<EnumInfo> enums;
    // Field and payload symbols written `std::string_view<static>`
    // (staticTextDeclaration): they hold only ownerless text (L-OWN-02).
    std::unordered_set<SymbolId> staticTextSymbols;
    // The members of every union. They share their storage.
    std::unordered_set<SymbolId> unionMemberSymbols;
    std::unordered_set<const VariableDecl *> predeclaredVariables;
    std::unordered_map<const VariableDecl *, const Token *>
        mutableFieldGroupOrigins;
    std::unordered_set<const VariableDecl *> recursiveLayoutFields;
    GenericParameterId nextGenericParameterId = 1;
    ConstructorId nextConstructorId = 1;
    std::size_t nextDefaultArgumentEffectOwner = 1;
    FunctionId nextFunctionId = 1;
    bool sealed = false;
    bool hasThreadGatedClass = false;
    // One seal names the exact immutable declarations and callable records.
    // A fork sharing those records can retain this identity; a new registration
    // or independently rebound registry receives a new one.
    using Seal = std::shared_ptr<const std::vector<std::size_t>>;
    Seal sealedShape;
    // What these declarations say of a type with no parameter or lambda in it,
    // once asked. Shared with the forks that share the declarations.
    struct TypeFacts {
      std::optional<SemanticTypeTraits> traits;
      std::optional<bool> activeCleanup;
      std::optional<std::optional<std::vector<StoredReferencePath>>> paths;
      std::optional<std::optional<std::vector<StoredReferencePath>>> inventory;
      // RFC 0003 M6: holdsOpaqueBorrows, with no access, read-only access
      // and mutable access.
      std::optional<bool> opaqueBorrows;
      std::optional<bool> opaqueReadBorrows;
      std::optional<bool> opaqueMutableBorrows;
      // Generic enums among its parts, which each model asked must record.
      std::vector<SemanticType> enums;
    };
    struct TypeHash {
      std::size_t operator()(const SemanticType &type) const;
    };
    std::shared_ptr<std::unordered_map<SemanticType, TypeFacts, TypeHash>>
        typeFacts;

    SemanticCatalog() = default;
    SemanticCatalog(SemanticCatalog &&) noexcept = default;
    SemanticCatalog &operator=(SemanticCatalog &&) noexcept = default;
    // A regular copy can reopen registration and owns independent callable
    // records. Instance snapshots keep the sealed registry alive instead.
    SemanticCatalog(const SemanticCatalog &other);
    SemanticCatalog &operator=(const SemanticCatalog &other);
    void rebindCallables(Symbol &symbol) const;
    // Whether rebindCallables(symbol) would change it.
    [[nodiscard]] bool rebindsCallables(const Symbol &symbol) const;
    template <typename Visit> void forEachSymbol(Visit visit);
    void rebindCallables();

    void clear() { *this = SemanticCatalog{}; }
    [[nodiscard]] SemanticCatalog snapshotForInstanceAnalysis() const;
    void seal();

    void assertUnchangedSinceSeal() const {
      assert(sealed);
      assert(sealedShape && shape() == *sealedShape);
    }

    [[nodiscard]] CallableDeclaration &
    registerCallable(CallableDeclaration declaration) {
      assert(!sealed);
      auto owned =
          std::make_unique<CallableDeclaration>(std::move(declaration));
      CallableDeclaration &result = *owned;
      auto &registry = writableCallables();
      registry.bySyntax.insert_or_assign(result.syntax, &result);
      if (result.definition != nullptr)
        registry.bySyntax.insert_or_assign(result.definition, &result);
      registry.records.emplace_back(std::move(owned));
      return result;
    }

    [[nodiscard]] CallableDeclaration *
    mutableCallable(const FunctionDecl &syntax) {
      const auto found = writableCallables().bySyntax.find(&syntax);
      return found == callables().bySyntax.end() ? nullptr : found->second;
    }

    [[nodiscard]] const CallableDeclaration *
    callable(const FunctionDecl &syntax) const {
      const auto found = callables().bySyntax.find(&syntax);
      return found == callables().bySyntax.end() ? nullptr : found->second;
    }

    // Identifies the registry for as long as the handle is held; sealed
    // snapshots share their source's.
    [[nodiscard]] std::shared_ptr<const void> callableRegistryIdentity() const {
      return callableRegistry;
    }

  private:
    std::shared_ptr<CallableRegistry> callableRegistry =
        std::make_shared<CallableRegistry>();
    enum class CallableCopy { Independent, ShareSealed };
    [[nodiscard]] SemanticCatalog clone(CallableCopy mode) const;

    [[nodiscard]] std::vector<std::size_t> shape() const {
      return {compilerTypeClasses.size(),
              namespaces.size(),
              namespaceToolingSymbols.size(),
              namespaceAliases.size(),
              namespaceUsingDeclarations.size(),
              compilerPrivateNamespaceSymbol,
              typeAliasIds.size(),
              typeAliases.size(),
              conceptIds.size(),
              concepts.size(),
              namespaceSymbols.size(),
              internalNamespaceSymbols.size(),
              classIds.size(),
              enumIds.size(),
              visibleNamespaces.size(),
              visibleNamespaceAliases.size(),
              visibleTypeAliasIds.size(),
              visibleConceptIds.size(),
              visibleNamespaceSymbols.size(),
              visibleClassIds.size(),
              visibleEnumIds.size(),
              classDeclIds.size(),
              conceptDeclIds.size(),
              functionGenericParameters.size(),
              definitionOwnerGenericParameters.size(),
              constraintPredicateDeclarations.size(),
              callables().bySyntax.size(),
              callables().records.size(),
              constructorGenericParameters.size(),
              rootNativeStorageSymbols.size(),
              globalBorrowStorage.size(),
              genericConstraints.size(),
              genericConstraintConcepts.size(),
              compilerTypeClasses.size(),
              classes.size(),
              exactClassSpecializations.size(),
              conformances.size(),
              enums.size(),
              predeclaredVariables.size(),
              mutableFieldGroupOrigins.size(),
              recursiveLayoutFields.size(),
              nextGenericParameterId,
              nextConstructorId,
              nextDefaultArgumentEffectOwner,
              nextFunctionId};
    }
  };
  // A suspended query lends its spare sealed catalogs to nested queries
  // and their staged predicates. No request, flow or model goes in the pool.
  mutable std::vector<SemanticCatalog> idleQueryCatalogs;
  [[nodiscard]] std::optional<SemanticCatalog> takeIdleQueryCatalog() const;

  // Initialization/move state lives in lexical scopes; loop/switch snapshots
  // and their joins are part of the same body-scoped value-flow owner.
  struct ValueFlowState {
    SemanticCatalog::Seal namespaceSeal;
    ScopeStack scopes;
    std::unordered_map<const Expr *, std::vector<ProjectedRawPointerOrigins>>
        rawOperatorResults;
    std::vector<ValueControlFlowContext> controlFlow;
    std::vector<RawPointerLoop> rawPointerLoops;
    std::size_t nextRawPointerLoop = 1;
    DeclarationIndex<Symbol> namespaceSymbols;
    std::unordered_map<SourceUnitId, DeclarationIndex<Symbol>>
        internalNamespaceSymbols;
    std::unordered_map<SourceUnitId, DeclarationIndex<Symbol>>
        visibleNamespaceSymbols;
    // Class static fields are program storage like namespace globals, but
    // their declarations live in the sealed class catalog. Body analysis
    // keeps their flow facts here, keyed by declaration as their place
    // identity is, so writes never mutate the catalog and later reads,
    // summaries and call writes see them.
    std::unordered_map<const VariableDecl *, Symbol> staticFieldSymbols;

    // `settled` names indexes known to need no edit for this catalog.
    void
    rebindCallables(const SemanticCatalog &catalog,
                    const std::function<bool(const DeclarationIndex<Symbol> &)>
                        &settled = {});

    // Copy every fact, but let the namespace indexes read the source's
    // storage until this state first edits each one (see
    // DeclarationIndex::shareFrom). The source must stay untouched until this
    // state is released, cleared or reassigned. Keep in step with the
    // members above.
    // A longer-lived staged worker can only join an existing loan from
    // a suspended ancestor. A private index may have mutable pointers
    // outstanding in the caller, so it must still be copied in that case.
    enum class NamespaceSharing { SuspendSource, ExistingLoansOnly };
    void assignSharingNamespaces(
        const ValueFlowState &source,
        NamespaceSharing mode = NamespaceSharing::SuspendSource) {
      namespaceSeal = source.namespaceSeal;
      scopes = source.scopes;
      rawOperatorResults = source.rawOperatorResults;
      controlFlow = source.controlFlow;
      rawPointerLoops = source.rawPointerLoops;
      nextRawPointerLoop = source.nextRawPointerLoop;
      const auto assign = [mode](auto &index, const auto &bindings) {
        if (mode == NamespaceSharing::SuspendSource || bindings.sharesStorage())
          index.shareFrom(bindings);
        else
          index = bindings;
      };
      assign(namespaceSymbols, source.namespaceSymbols);
      const auto shareUnits = [&](auto &units, const auto &sourceUnits) {
        units.clear();
        for (const auto &[unit, bindings] : sourceUnits)
          assign(units[unit], bindings);
      };
      shareUnits(internalNamespaceSymbols, source.internalNamespaceSymbols);
      shareUnits(visibleNamespaceSymbols, source.visibleNamespaceSymbols);
      staticFieldSymbols = source.staticFieldSymbols;
    }

    void clear() {
      namespaceSeal.reset();
      scopes.clear();
      rawOperatorResults.clear();
      controlFlow.clear();
      rawPointerLoops.clear();
      nextRawPointerLoop = 1;
      namespaceSymbols.clear();
      internalNamespaceSymbols.clear();
      visibleNamespaceSymbols.clear();
      staticFieldSymbols.clear();
    }

    void beginBody(const SemanticCatalog &catalog) {
      namespaceSeal.reset();
      namespaceSymbols.clear();
      internalNamespaceSymbols.clear();
      visibleNamespaceSymbols.clear();
      staticFieldSymbols.clear();
      extendBody(catalog);
    }

    // Refresh complete declaration sets (including overloads and ambiguity)
    // while retaining variable flow facts established by an earlier body
    // phase, such as the trusted prefix adopted by checkResumed.
    bool extendBody(const SemanticCatalog &catalog) {
      // A requirement fork inherits all flow facts (including body-declared
      // globals) with its namespace indexes. Refresh only for a new catalog.
      if (catalog.sealed && namespaceSeal == catalog.sealedShape)
        return false;
      const auto refresh = [](DeclarationIndex<Symbol> &current,
                              const DeclarationIndex<Symbol> &complete) {
        if (current.empty()) {
          current = complete;
          return;
        }
        std::unordered_map<const VariableDecl *, const Symbol *> values;
        current.forEachValue([&](const Symbol &symbol) {
          if (symbol.variableDeclaration != nullptr)
            values.emplace(symbol.variableDeclaration, &symbol);
        });
        auto updated = complete;
        updated.forEachValue([&](Symbol &symbol) {
          const auto previous = values.find(symbol.variableDeclaration);
          if (previous != values.end())
            symbol = *previous->second;
        });
        // Namespace globals are introduced by body analysis and need not
        // appear in the declaration catalog at all. Keep their exact owned
        // entries and visible ambiguity candidates, not only facts attached
        // to catalog entries that happened to survive registration.
        const auto retainVariable = [&](const OwnedDeclarationName &name,
                                        const Symbol &symbol) {
          if (symbol.variableDeclaration == nullptr)
            return;
          const auto existing = updated.find(name);
          if (existing == updated.end()) {
            updated.emplace(name, symbol);
          } else if (existing->second.variableDeclaration ==
                     symbol.variableDeclaration) {
            existing->second = symbol;
          } else if (name.owner == DeclarationOwner{}) {
            const auto *candidates = updated.ambiguousCandidates(name.spelling);
            if (candidates == nullptr ||
                std::none_of(candidates->begin(), candidates->end(),
                             [&](const Symbol &candidate) {
                               return candidate.variableDeclaration ==
                                      symbol.variableDeclaration;
                             }))
              updated.addAlternative(name.spelling, symbol);
          }
        };
        for (const auto &[name, symbol] : current) {
          retainVariable(name, symbol);
          if (const auto *candidates =
                  current.ambiguousCandidates(name.spelling))
            for (const auto &candidate : *candidates)
              retainVariable(name, candidate);
        }
        current = std::move(updated);
      };
      refresh(namespaceSymbols, catalog.namespaceSymbols);
      for (const auto &[unit, symbols] : catalog.internalNamespaceSymbols)
        refresh(internalNamespaceSymbols[unit], symbols);
      for (const auto &[unit, symbols] : catalog.visibleNamespaceSymbols)
        refresh(visibleNamespaceSymbols[unit], symbols);
      for (const auto &owner : catalog.classes)
        for (const auto &[_, member] : owner.members)
          if (member.symbol.bindingKind == SemanticBindingKind::StaticField &&
              member.symbol.variableDeclaration != nullptr)
            staticFieldSymbols.try_emplace(member.symbol.variableDeclaration,
                                           member.symbol);
      namespaceSeal = catalog.sealedShape;
      return true;
    }
  };

  // A class or enum generic parameter's inline concept, waiting for every
  // type alias, class and concept to be registered (makeGenericParameters).
  struct DeferredInlineConceptConstraint {
    GenericParameterId parameter = 0;
    ConceptId conceptId = 0;
    const Token *site = nullptr;
  };

  // One public check() owns one complete request session. The references below
  // are a migration seam that keeps the analyzer algorithms readable while
  // R-STRUCT-02 moves catalog and flow algorithms behind narrower services.
  // They do not introduce another owner: every binding refers into this one
  // object, and resetRequestState() is its only public-entry reset operation.
  // Mutable request context can be forked independently of the persistent
  // semantic facts. Speculative expression checks use a model delta rather
  // than copying every earlier expression in the caller's program.
  struct RequestSessionContext {
    struct OwnerlessTextCallUse {
      const FunctionDecl *caller = nullptr;
      FunctionId callee = 0;
      std::size_t parameter = 0;
      SemanticType type = SemanticType::Unknown;
      std::optional<std::size_t> forwardedParameter;
      // The forwarded formal's type in the analysis that recorded this use.
      // A concrete instance evaluates only uses recorded against its own
      // signature, not those of the open body or a sibling instance.
      SemanticType callerFormal = SemanticType::Unknown;
      const ExprPtr *argument = nullptr;
      bool ownerless = false;
      // The argument is text a lambda capture provided (L-OWN-02).
      bool capturedText = false;
      bool diagnosed = false;
    };
    struct OwnerlessTextCallableUse {
      FunctionId target = 0;
      Token location;
      bool diagnosed = false;
    };
    // A value holding dynamic text (L-OWN-02). Phase 1 keeps it in the body
    // that creates it: a context that does so consumes it, and every other
    // use is reported once at finalization.
    struct TextDependentValueUse {
      Token location;
      bool consumed = false;
      bool diagnosed = false;
      // A relay waits for the request's own finalization to decide it.
      bool relayed = false;
    };
    // A use of a formal or the receiver of a publishable class inside a
    // contract scope. A field read or a forwarding call consumes it; any
    // other use lets every text field of the formal outlive the call.
    struct TextFieldFormalUse {
      const FunctionDecl *function = nullptr;
      OwnerlessTextField formal;
      bool consumed = false;
    };
    // A formal or receiver passed on as another function's class formal or
    // receiver: that callee's requirements on it become the caller's.
    struct TextFieldForwardUse {
      const FunctionDecl *caller = nullptr;
      OwnerlessTextField callerFormal;
      FunctionId callee = 0;
      OwnerlessTextField calleeFormal;
    };
    // A dependent value passed as a class formal or receiver, with the
    // fields that hold dynamic text, recorded while its scope is live.
    struct TextDependentRelay {
      const Expr *argument = nullptr;
      FunctionId callee = 0;
      OwnerlessTextField calleeFormal;
      std::vector<std::vector<SymbolId>> paths;
      bool decided = false;
    };
    struct MutableLocalCandidate {
      SymbolId symbol = 0;
      Token keyword;
      Token name;
      ProgramEffectOwner owner;
    };
    struct UnsafeBlockCandidate {
      const Token *keyword = nullptr;
      bool expression = false;
      ProgramEffectOwner owner;
    };

    std::vector<SemanticDiagnostic> diagnostics;
    SemanticCatalog catalog;
    // Trusted facts an unevaluated query retains for the type parameters in
    // its arguments: the caller's proofs, not declarations. They extend the
    // catalog's declared constraints in constraintOf() and live in the
    // worker's session, so nested workers inherit them and the sealed
    // catalog the worker returns to its creator's pool stays unchanged.
    std::unordered_map<GenericParameterId, GenericConstraintSet>
        queryArgumentConstraints;
    std::vector<OwnerlessTextCallUse> ownerlessTextCallUses;
    std::vector<OwnerlessTextCallableUse> ownerlessTextCallableUses;
    std::unordered_map<const Expr *, TextDependentValueUse> textDependentValues;
    // Payload arguments of the constructor initializer being analysed that
    // name a text input formal; each call publishes that input's owner.
    std::vector<const Expr *> constructorTextPayloadArguments;
    std::vector<const Expr *> textFieldFormalOrder;
    std::unordered_map<const Expr *, TextFieldFormalUse> textFieldFormalUses;
    std::vector<TextFieldForwardUse> textFieldForwardUses;
    std::vector<TextDependentRelay> textDependentRelays;
    // A contract formal's reference relay to a nested text class, or a field
    // chain under one, and the requirement that any use of it but a field
    // projection places on the formal (L-OWN-02 phase 3).
    struct ContractRelayUse {
      const FunctionDecl *function = nullptr;
      OwnerlessTextField prefix;
      bool projected = false;
    };
    std::vector<const Expr *> contractRelayOrder;
    std::unordered_map<const Expr *, ContractRelayUse> contractRelayUses;
    // Per generic class method: the returns that relay its receiver's
    // type-parameter field (conditionalRelayReturns).
    std::unordered_map<const FunctionDecl *, std::unordered_set<const Expr *>>
        conditionalRelayReturns;
    ValueFlowState valueFlow;
    std::unordered_set<std::string> reportedCompilerPrivateAccess;
    // Every default that is written once and expanded where it is omitted: the
    // default of a parameter by its '=', the default of a field by its name.
    struct DefaultSyntax {
      Token location;
      bool field = false;
    };
    std::unordered_map<const Expr *, DefaultSyntax> defaultArgumentSyntax;
    std::unordered_map<const Expr *, std::vector<const Expr *>>
        defaultArgumentDependencies;
    std::unordered_set<const Expr *> reportedDefaultArgumentCycles;
    // Expressions whose value is discarded: an expression statement, a
    // for-loop increment, a comma's left operand, and what a discarded
    // grouping, comma or conditional evaluates in its place.
    std::unordered_set<const Expr *> discardedResults;
    // Request-owned syntax keys; roots own their spans and never refer into
    // diagnostics storage. Each expression reanalysis replaces its evidence.
    std::unordered_map<const Expr *, SemanticRecoveryIdentity> recoveryCauses;
    std::unordered_map<std::string, const FunctionDecl *> externCSymbols;
    std::unordered_set<const FunctionDecl *> constexprDefinitionsAnalyzed;
    std::unordered_set<const ConstructorDecl *> constexprConstructorsAnalyzed;
    // Only nested staging workers share the request's execution budget.
    std::shared_ptr<ConstexprWorkBudget> constexprWork;
    // Which deferred or held-back bodies are ready here (BodyContext). The
    // request's root analyzer owns it; workers share it unless they complete
    // bodies in a private context of their own.
    std::shared_ptr<BodyContext> bodyContext;
    // Every analyzer of the request shares its proved staged constants.
    std::shared_ptr<StagedConstantResults> stagedConstants;
    std::unordered_set<ProgramEffectOwner, ProgramEffectOwnerHash>
        deferredFlowOwners;
    // The declared result every fixed candidate shares, for a call that
    // forwards a symbolic pack; concrete reanalysis selects its target.
    std::unordered_map<const Call *, SemanticType> deferredPackCallResults;
    std::unordered_map<std::string, std::vector<GenericDefaultConstant>>
        genericDefaultConstants;
    std::vector<GenericDefaultConstantUse> genericDefaultConstantUses;
    std::vector<std::unordered_map<std::string, SemanticType>>
        typeParameterScopes;
    std::vector<std::unordered_map<std::string, CompileTimeValue>>
        valueParameterScopes;
    std::vector<std::unordered_map<std::string, GenericParameterId>>
        typePackScopes;
    std::vector<std::vector<AppliedConceptRequirement>> requirementScopes;
    std::vector<MutableLocalCandidate> mutableLocalCandidates;
    std::unordered_set<SymbolId> mutableBindingUses;
    std::vector<UnsafeBlockCandidate> unsafeBlockCandidates;
    std::vector<const Token *> activeUnsafeBlocks;
    std::unordered_set<const Token *> usedUnsafeBlocks;
    TypeSubstitution instanceTypeSubstitution;
    ValueSubstitution instanceValueSubstitution;
    std::vector<std::string> currentNamespace;
    SourceUnitId currentSourceUnit = 0;
    std::unordered_set<const VariableDecl *> structuredBindingElements;
    // Recovery-only flow facts: never published as valid exhaustive matches.
    std::unordered_set<const SwitchStmt *> recoveredExhaustiveSwitches;
    std::vector<std::unordered_map<std::string, Token>> lambdaUncapturedLocals;
    bool measureTopLevelStatements = false;
    // Trusted bodies the lexical pass skipped; see TrustedBodyAnalysis.
    struct DeferredBody {
      const FunctionDecl *declaration = nullptr;
      FunctionId function = 0;
      std::vector<std::string> namespaceScope;
      SourceUnitId sourceUnit = 0;
      std::optional<ClassId> owner;
      bool declarationErrors = false;
      bool constexprDeclarationValid = false;
      std::size_t declarationOrder = 0;
    };
    std::vector<DeferredBody> deferredBodies;
    std::unordered_set<FunctionId> demandedFunctions;
    // Declarations visitFunctionDecl has processed, bodies analyzeFunctionBody
    // has run, and bodies currently being analysed; see ensureBodyAnalyzed.
    std::unordered_set<const FunctionDecl *> visitedFunctionDeclarations;
    std::unordered_set<const FunctionDecl *> analyzedBodies;
    std::unordered_set<const FunctionDecl *> bodiesInProgress;
    // Functions whose task contract a call read before their bodies were
    // complete: that contract, every borrowing input, stays theirs.
    std::unordered_set<const FunctionDecl *> pinnedTaskContracts;
    bool bodyPhaseActive = false;
    bool onDemandBodyAnalysis = false;
    // See "The order of checks". The body that is being checked, and then the
    // lambdas of it, each by its name or bracket.
    struct Asks {
      std::vector<std::pair<const FunctionDecl *, bool>> order;
      std::unordered_set<const FunctionDecl *> known;
      bool lambda = false;
    };
    std::vector<const Token *> askers;
    std::unordered_map<const Token *, Asks> asks;
    std::unordered_set<const FunctionDecl *> replayedBodies;
    std::map<BodyPlace, const FunctionDecl *> functionsByPlace;
    bool replaying = false;
    // Lexical order of every declaration-level statement the body pass has
    // processed, assigned in source order. Namespace globals and constexpr
    // definitions are visible to a body only when their order is lower than
    // the body's own, which is what the lexical pass guaranteed implicitly
    // before the pass became resumable.
    std::unordered_map<const Stmt *, std::size_t> declarationOrders;
    std::size_t declarationOrderCounter = 0;
    std::size_t currentDeclarationOrder = 0;
    // The resumable top-level walk; see runLexicalPass.
    struct LexicalFrame {
      const StmtList *statements = nullptr;
      std::size_t index = 0;
      std::size_t region = 0;
      const NamespaceDecl *space = nullptr;
      const ClassDecl *owner = nullptr;
      ClassId ownerId = 0;
      SourceUnitId sourceUnit = 0;
    };
    std::vector<LexicalFrame> lexicalFrames;
    std::size_t lexicalFrameVersion = 0;
    // Declaration-level loan and body flow between leaves of the walk; a
    // paused leaf's own flow lives in its BodyLocalState.
    LoanFlowState lexicalLoanFlow;
    BodyFlowState lexicalBodyFlow;
    // Diagnostics emitted while a demand advanced the walk past the leaf
    // being analysed, one entry per open leaf. They are appended after that
    // leaf's own diagnostics so the result reads in source order.
    std::vector<std::vector<Diagnostic>> heldDiagnostics;
    // Every function the body phase's walk can reach. Syntax, so the
    // request's workers share it.
    std::shared_ptr<const std::unordered_set<const FunctionDecl *>>
        lexicallyReachableFunctions;
    SemanticType currentType = SemanticType::Unknown;
    SemanticType currentReturnType = SemanticType::Unknown;
    std::optional<ClassId> currentClass;
    bool analyzingFieldInitializer = false;
    bool analyzingConstructorInitializer = false;
    bool analyzingDefaultArgument = false;
    const Expr *currentDefaultArgumentRoot = nullptr;
    std::unordered_set<std::string> currentDefaultParameterNames;
    bool analyzingCallCallee = false;
    const Call *immediateCallReceiver = nullptr;
    bool analyzingPackFoldElement = false;
    bool analyzingDependentConstantCondition = false;
    bool constantConditionGenericDependency = false;
    // This worker analyses bodies for a question that needs no answer. See
    // ConstexprInterpreter::dispensable.
    bool dispensableQuestion = false;
    bool allowPayloadEnumeratorReference = false;
    bool currentStaticMemberFunction = false;
    bool allowPackTypeReference = false;
    bool resolvingGenericTypeDefault = false;
    bool deferringTypeAliasConstraints = false;
    bool deferringNominalDefaultConstraints = false;
    std::vector<DeferredInlineConceptConstraint>
        deferredInlineConceptConstraints;
    LoanFlowState loanFlow;
    BodyFlowState bodyFlow;
    bool instanceClassContextActive = false;
    bool instanceAnalysisActive = false;
    const SemanticModel *instanceBaseModel = nullptr;
    // The detached canonical model of the open InstanceAnalysisScope, for
    // every kind of concrete reanalysis. instanceBaseModel publishes the
    // same model to function and constructor bodies only.
    const SemanticModel *reanalysisBase = nullptr;
    // The instance whose reanalysis is running, owned by its scope.
    const InstanceAnalysisKey *reanalysisKey = nullptr;
    const FunctionDecl *currentFunctionDeclaration = nullptr;
    const ConstructorDecl *currentConstructorDeclaration = nullptr;
    std::optional<SemanticType> contextualInitializerType;
    const Expr *contextualInitializerExpression = nullptr;
    // The value of the return statement whose declared type it initializes.
    const Expr *contextualReturnValue = nullptr;
    std::optional<SemanticType> contextualOperatorIntegerType;
    // The suffixed literal whose range its enclosing sign already checked.
    const LiteralExpr *signedSuffixedIntegerLiteral = nullptr;
    std::optional<ContextualCallableResult> contextualCallableResult;
    std::optional<ResultUse> contextualResultUse;
    ReceiverMutability currentReceiverMutability = ReceiverMutability::ReadOnly;
    std::size_t constructorDepth = 0;
    std::size_t destructorDepth = 0;
    // Lexical executable-body depth, shared by callable bodies and scoped
    // result regions. Declaration/effect ownership is tracked separately.
    std::size_t functionDepth = 0;
    std::size_t loopDepth = 0;
    std::size_t switchDepth = 0;
    std::size_t lambdaDepth = 0;
    std::size_t unsafeDepth = 0;
    std::size_t suppressLoanPlaceAccessDepth = 0;
    std::size_t preferReadOnlySubscriptReceiverDepth = 0;
    std::vector<const Expr *> suppressedProjectedPlaceReads;
    ProgramEffectOwner currentProgramEffectOwner;
    std::vector<CThreadCallUse> cThreadCallUses;
    // How many lambdas were bound to a record that needs the thread runtime.
    std::size_t keptThreadLambdas = 0;
    std::vector<RawBorrowCallUse> rawBorrowCallUses;
    std::shared_ptr<RawResultQueryState> rawResultQueries;
    // See openReanalyses() and InstanceAnalysisScope.
    std::shared_ptr<std::vector<InstanceAnalysisKey>> openReanalyses;
    // Set while this analyzer reanalyses an instance whose reanalysis is
    // already open further up the staging chain, which owns its assertions.
    bool assertionsOwnedUpChain = false;
    // Whether each concrete class instance with static assertions fails one,
    // keyed by its field-initializer reanalysis; see
    // concreteClassAssertionsFail().
    std::unordered_map<InstanceAnalysisKey, bool, InstanceAnalysisKeyHash>
        classAssertionOutcomes;
    // Shared only along an active layout query's assertion/staging chain.
    // A depth limit alone cannot bound branching invalid assertions.
    std::shared_ptr<LayoutAssertionWork> layoutAssertionWork;
    // While a concrete instance is analysed, each static assertion's own
    // diagnostics are also copied here. If one fails, or the instance's class
    // assertion did, they are all the analysis reports; see
    // beginAssertionTracking().
    bool trackAssertionDiagnostics = false;
    bool trackedAssertionFailed = false;
    std::size_t assertionTrackingStart = 0;
    std::vector<SemanticDiagnostic> assertionDiagnostics;
    std::shared_ptr<CompleteReturnQueryState> completeReturnQueries;
    std::shared_ptr<RawResultQuery> collectingRawResult;
    std::size_t rawAccessObservation = 0;
    bool hasCThreadRequirements = false;
    std::unordered_map<ProgramEffectOwner, ProgramEffectSummary,
                       ProgramEffectOwnerHash>
        programEffects;
    std::map<SymbolId, ProgramInitializationStep> localStaticSteps;
    std::vector<ProgramInitializationStep> threadLocalSteps;
    std::unordered_map<SymbolId, const VariableDecl *> threadLocalDeclarations;
    ProgramExpressionCache programExpressionCache;
    std::vector<ProgramFullExpressionState> fullExpressionStates;
    std::shared_ptr<ProgramConcreteEffectState> programConcreteEffects;
    std::size_t programStoragePlaceUseDepth = 0;
    std::vector<const Expr *> foreignAddressPlaces;
    std::unordered_map<std::string, const VariableDecl *> externCVariables;
    // A signature query shares only its answer with nested requirement
    // workers. All speculative expressions, effects and loans stay private.
    struct LambdaSignatureQuery {
      const Lambda *source;
      LambdaId id;
      std::vector<SemanticType> arguments;
    };
    std::shared_ptr<LambdaSignatureQuery> lambdaQuery;
    // Calls in another concrete body can refer to a lambda that never
    // appeared during symbolic analysis. Forks read a snapshot until a
    // completed instance contributes new checked signatures.
    using InstanceLambdaCalls =
        std::unordered_map<SemanticType, LambdaInfo, SemanticCatalog::TypeHash>;
    std::shared_ptr<InstanceLambdaCalls> instanceLambdaCalls;
    // The same for a generic lambda's checked bodies in an instance. Only
    // lifetime schemes read these.
    std::shared_ptr<InstanceLambdaCalls> specializedLambdaCalls;
    LambdaId nextLambdaId = 1;
    struct SourceLambdaIdentity {
      LambdaId id = 0;
      const Lambda *declaration = nullptr;
      // The lambda of the last build that this is, and those that its further
      // specializations are.
      std::shared_ptr<const CheckedLambda> kept;
      struct Specialization {
        std::shared_ptr<const CheckedLambda> lambda;
        std::optional<LambdaSurroundings> around;
      };
      std::vector<Specialization> specializations;
    };
    // The enclosing generic arguments remain part of SemanticType. This
    // registry identifies the lexical lambda, including constexpr copies,
    // before deferred expression evaluation establishes executable facts.
    std::map<std::tuple<std::string, std::size_t, std::uint32_t>,
             SourceLambdaIdentity>
        sourceLambdaIdentities;
    // The types of those of the last build's lambdas that this one has.
    std::map<std::string, SemanticType, std::less<>> keptClosures;
    std::size_t nextPlaceSelectionId = 1;
    std::vector<SemanticType> invalidOrdinaryLayouts;
    // ---- Trusted prefix preamble (see SemanticPreamble) -----------------
    // A trusted body that bounded (Reachable) analysis would have deferred,
    // analysed while a preamble was built: its own body diagnostics, held
    // back until something reaches it, and the function records it
    // consulted, which carry reachability on.
    struct PreambleBody {
      std::vector<Diagnostic> diagnostics;
      std::vector<FunctionId> demands;
    };
    std::unordered_map<const FunctionDecl *, PreambleBody> preambleBodies;
    std::vector<const FunctionDecl *> preambleBodyOrder;
    // Finalization boundaries recorded when the preamble was frozen, so an
    // analysis resumed from it finalizes only what it added.
    std::size_t preambleForwardings = 0;
    std::size_t preambleCThreadCallUses = 0;
    std::size_t preambleUnsafeBlockCandidates = 0;
    std::size_t preambleMutableLocalCandidates = 0;
    std::size_t preambleGenericDefaultConstantUses = 0;
    std::unordered_map<SourceUnitId, std::size_t> preambleOccurrenceCounts;
    LambdaId preambleFirstLambda = 0;
    // Native record and union shape/layout states, by class position. They
    // outlive registration so a resumed analysis extends them.
    std::vector<bool> cAbiRecordShapes;
    std::vector<std::uint8_t> cAbiRecordStates;
    std::vector<bool> unionShapes;
    std::vector<std::uint8_t> unionStates;
  };
  // The last build's check of this lambda, and what its body returns.
  [[nodiscard]] std::pair<std::shared_ptr<const CheckedLambda>, SemanticType>
  keptLambda(const Lambda &, const WrittenLambda &,
             const std::vector<SemanticType> &openTypes,
             const std::optional<LambdaSurroundings> &around,
             bool specialization,
             RequestSessionContext::SourceLambdaIdentity &);
  struct RequestSessionState : RequestSessionContext {
    SemanticModel semanticModel;
  } requestSession;

  std::vector<SemanticDiagnostic> &diagnostics = requestSession.diagnostics;
  SemanticModel &semanticModel = requestSession.semanticModel;
  // Diagnostic construction lives in its own translation unit
  // (semantic_diagnostics.cpp); the reporter binds this session's sink and
  // model, and analysis facts arrive as call parameters. It is bound per
  // analyzer, not per session state, so a session state copied from a
  // preamble reports into its own sink.
  SemanticDiagnosticReporter reporter{semanticModel, diagnostics};
  SemanticCatalog &catalog = requestSession.catalog;
  ValueFlowState &valueFlow = requestSession.valueFlow;
  ScopeStack &scopes = requestSession.valueFlow.scopes;
  std::unordered_set<std::string> &namespaces =
      requestSession.catalog.namespaces;
  std::unordered_map<std::string, SymbolId> &namespaceToolingSymbols =
      requestSession.catalog.namespaceToolingSymbols;
  DeclarationIndex<NamespaceAliasInfo> &namespaceAliases =
      requestSession.catalog.namespaceAliases;
  std::unordered_set<std::string> &reportedCompilerPrivateAccess =
      requestSession.reportedCompilerPrivateAccess;
  SymbolId &compilerPrivateNamespaceSymbol =
      requestSession.catalog.compilerPrivateNamespaceSymbol;
  DeclarationIndex<TypeAliasId> &typeAliasIds =
      requestSession.catalog.typeAliasIds;
  std::vector<RegisteredTypeAlias> &typeAliases =
      requestSession.catalog.typeAliases;
  DeclarationIndex<ConceptId> &conceptIds = requestSession.catalog.conceptIds;
  std::vector<RegisteredConcept> &concepts = requestSession.catalog.concepts;
  DeclarationIndex<ClassId> &classIds = requestSession.catalog.classIds;
  DeclarationIndex<EnumId> &enumIds = requestSession.catalog.enumIds;
  std::unordered_map<SourceUnitId, std::unordered_set<std::string>>
      &visibleNamespaces = requestSession.catalog.visibleNamespaces;
  std::unordered_map<SourceUnitId, DeclarationIndex<NamespaceAliasInfo>>
      &visibleNamespaceAliases = requestSession.catalog.visibleNamespaceAliases;
  std::unordered_map<SourceUnitId, DeclarationIndex<TypeAliasId>>
      &visibleTypeAliasIds = requestSession.catalog.visibleTypeAliasIds;
  std::unordered_map<SourceUnitId, DeclarationIndex<ConceptId>>
      &visibleConceptIds = requestSession.catalog.visibleConceptIds;
  std::unordered_map<SourceUnitId, DeclarationIndex<ClassId>> &visibleClassIds =
      requestSession.catalog.visibleClassIds;
  std::unordered_map<SourceUnitId, DeclarationIndex<EnumId>> &visibleEnumIds =
      requestSession.catalog.visibleEnumIds;
  std::unordered_map<const ClassDecl *, ClassId> &classDeclIds =
      requestSession.catalog.classDeclIds;
  std::unordered_map<const ConceptDecl *, ConceptId> &conceptDeclIds =
      requestSession.catalog.conceptDeclIds;
  std::unordered_map<const FunctionDecl *, std::vector<GenericParameterInfo>>
      &functionGenericParameters =
          requestSession.catalog.functionGenericParameters;
  std::unordered_map<const ConstructorDecl *, std::vector<GenericParameterInfo>>
      &constructorGenericParameters =
          requestSession.catalog.constructorGenericParameters;
  std::unordered_set<const FunctionDecl *> &constexprDefinitionsAnalyzed =
      requestSession.constexprDefinitionsAnalyzed;
  std::unordered_set<const ConstructorDecl *> &constexprConstructorsAnalyzed =
      requestSession.constexprConstructorsAnalyzed;
  std::unordered_map<std::string, std::vector<GenericDefaultConstant>>
      &genericDefaultConstants = requestSession.genericDefaultConstants;
  std::vector<GenericDefaultConstantUse> &genericDefaultConstantUses =
      requestSession.genericDefaultConstantUses;
  std::unordered_map<const Expr *, RequestSessionState::DefaultSyntax>
      &defaultArgumentSyntax = requestSession.defaultArgumentSyntax;
  std::unordered_map<const Expr *, std::vector<const Expr *>>
      &defaultArgumentDependencies = requestSession.defaultArgumentDependencies;
  std::unordered_set<const Expr *> &reportedDefaultArgumentCycles =
      requestSession.reportedDefaultArgumentCycles;
  std::unordered_set<const Expr *> &discardedResults =
      requestSession.discardedResults;
  std::unordered_map<std::string, const FunctionDecl *> &externCSymbols =
      requestSession.externCSymbols;
  std::unordered_map<std::string, const VariableDecl *>
      &rootNativeStorageSymbols =
          requestSession.catalog.rootNativeStorageSymbols;
  std::unordered_map<std::string, std::vector<GlobalBorrowStorageInfo>>
      &globalBorrowStorage = requestSession.catalog.globalBorrowStorage;
  std::unordered_map<GenericParameterId, GenericConstraintSet>
      &genericConstraints = requestSession.catalog.genericConstraints;
  std::unordered_map<GenericParameterId, ConceptId> &genericConstraintConcepts =
      requestSession.catalog.genericConstraintConcepts;
  std::unordered_map<CompilerTypeKind, ClassId> &compilerTypeClasses =
      requestSession.catalog.compilerTypeClasses;
  std::vector<ClassInfo> &classes = requestSession.catalog.classes;
  std::vector<ExactClassSpecialization> &exactClassSpecializations =
      requestSession.catalog.exactClassSpecializations;
  std::vector<RegisteredConformance> &conformances =
      requestSession.catalog.conformances;
  // The parameters of the conformance block being registered or validated,
  // so diagnostics can spell them while the block is not in `conformances`.
  const std::vector<GenericParameterInfo> *registeringConformanceParameters =
      nullptr;
  // Filled during registration; validated at each block's lexical position
  // once preceding source-defined constexpr predicates are available.
  std::vector<ConformanceTypeCheck> conformanceTypeChecks;
  std::vector<EnumInfo> &enums = requestSession.catalog.enums;
  std::unordered_set<SymbolId> &staticTextSymbols =
      requestSession.catalog.staticTextSymbols;
  std::unordered_set<SymbolId> &unionMemberSymbols =
      requestSession.catalog.unionMemberSymbols;
  std::vector<std::unordered_map<std::string, SemanticType>>
      &typeParameterScopes = requestSession.typeParameterScopes;
  std::vector<std::unordered_map<std::string, CompileTimeValue>>
      &valueParameterScopes = requestSession.valueParameterScopes;
  std::vector<std::unordered_map<std::string, GenericParameterId>>
      &typePackScopes = requestSession.typePackScopes;
  std::vector<std::vector<AppliedConceptRequirement>> &requirementScopes =
      requestSession.requirementScopes;
  TypeSubstitution &instanceTypeSubstitution =
      requestSession.instanceTypeSubstitution;
  ValueSubstitution &instanceValueSubstitution =
      requestSession.instanceValueSubstitution;
  std::vector<std::string> &currentNamespace = requestSession.currentNamespace;
  SourceUnitId &currentSourceUnit = requestSession.currentSourceUnit;
  std::unordered_set<const VariableDecl *> &predeclaredVariables =
      requestSession.catalog.predeclaredVariables;
  std::unordered_map<const VariableDecl *, const Token *>
      &mutableFieldGroupOrigins =
          requestSession.catalog.mutableFieldGroupOrigins;
  std::unordered_set<const VariableDecl *> &recursiveLayoutFields =
      requestSession.catalog.recursiveLayoutFields;
  std::unordered_set<const VariableDecl *> &structuredBindingElements =
      requestSession.structuredBindingElements;
  std::vector<std::unordered_map<std::string, Token>> &lambdaUncapturedLocals =
      requestSession.lambdaUncapturedLocals;
  bool &measureTopLevelStatements = requestSession.measureTopLevelStatements;
  std::vector<RequestSessionState::DeferredBody> &deferredBodies =
      requestSession.deferredBodies;
  std::unordered_set<FunctionId> &demandedFunctions =
      requestSession.demandedFunctions;
  // Lookup is unchanged; a scoped sink records a conservative demand set.
  // Declaration bookkeeping must not itself demand the function's body.
  struct FunctionDemandScope {
    const SemanticModel &model;
    std::unordered_set<FunctionId> *previous;
    // A lookup falls through to the models an instance delta extends. Pausing
    // must reach their sinks too.
    std::vector<
        std::pair<const SemanticModel *, std::unordered_set<FunctionId> *>>
        pausedBases;
    FunctionDemandScope(const SemanticModel &model,
                        std::unordered_set<FunctionId> *sink)
        : model(model), previous(model.setFunctionDemandSink(sink)) {
      if (sink == nullptr)
        for (const auto *base = model.base; base != nullptr; base = base->base)
          pausedBases.emplace_back(base, base->setFunctionDemandSink(nullptr));
    }
    FunctionDemandScope(const FunctionDemandScope &) = delete;
    FunctionDemandScope &operator=(const FunctionDemandScope &) = delete;
    ~FunctionDemandScope() {
      for (auto paused = pausedBases.rbegin(); paused != pausedBases.rend();
           ++paused)
        paused->first->setFunctionDemandSink(paused->second);
      model.setFunctionDemandSink(previous);
    }
  };
  // Also records the lookups made while it is open, for a saved proof. Each
  // sink still receives its own lookups when it closes.
  struct FunctionDemandCapture {
    struct Capture {
      const SemanticModel *model;
      std::unordered_set<FunctionId> *previous;
      std::unordered_set<FunctionId> found;
    };
    std::list<Capture> captures;
    explicit FunctionDemandCapture(const SemanticModel &model) {
      for (const auto *next = &model; next != nullptr; next = next->base) {
        auto &capture = captures.emplace_back(Capture{next, nullptr, {}});
        capture.previous = next->setFunctionDemandSink(&capture.found);
      }
    }
    FunctionDemandCapture(const FunctionDemandCapture &) = delete;
    FunctionDemandCapture &operator=(const FunctionDemandCapture &) = delete;
    [[nodiscard]] std::vector<FunctionId> consulted() const {
      std::set<FunctionId> all;
      for (const auto &capture : captures)
        all.insert(capture.found.begin(), capture.found.end());
      return {all.begin(), all.end()};
    }
    ~FunctionDemandCapture() {
      for (auto &[model, previous, found] : captures) {
        model->setFunctionDemandSink(previous);
        if (previous != nullptr)
          previous->insert(found.begin(), found.end());
      }
    }
  };
  std::unordered_set<const FunctionDecl *> &visitedFunctionDeclarations =
      requestSession.visitedFunctionDeclarations;
  std::unordered_set<const FunctionDecl *> &analyzedBodies =
      requestSession.analyzedBodies;
  std::unordered_set<const FunctionDecl *> &bodiesInProgress =
      requestSession.bodiesInProgress;
  bool &bodyPhaseActive = requestSession.bodyPhaseActive;
  bool &onDemandBodyAnalysis = requestSession.onDemandBodyAnalysis;
  std::unordered_map<const Stmt *, std::size_t> &declarationOrders =
      requestSession.declarationOrders;
  std::size_t &declarationOrderCounter = requestSession.declarationOrderCounter;
  std::size_t &currentDeclarationOrder = requestSession.currentDeclarationOrder;
  std::vector<RequestSessionState::LexicalFrame> &lexicalFrames =
      requestSession.lexicalFrames;
  std::size_t &lexicalFrameVersion = requestSession.lexicalFrameVersion;
  LoanFlowState &lexicalLoanFlow = requestSession.lexicalLoanFlow;
  BodyFlowState &lexicalBodyFlow = requestSession.lexicalBodyFlow;
  std::vector<std::vector<Diagnostic>> &heldDiagnostics =
      requestSession.heldDiagnostics;
  std::shared_ptr<const std::unordered_set<const FunctionDecl *>>
      &lexicallyReachableFunctions = requestSession.lexicallyReachableFunctions;
  // Analyses one deferred body in its own declaration context.
  void analyzeDeferredBody(RequestSessionState::DeferredBody body);

  // A concrete reanalysis of any instance kind (function, constructor,
  // destructor, or class field initializers and static assertions) runs over
  // the completed program, so declaration order gates nothing inside it.
  // Staged and query workers hold no declaration orders at all.
  [[nodiscard]] bool concreteReanalysis() const {
    return reanalysisBase != nullptr;
  }

  // Declaration-level lexical order. `beginDeclaration` gives a declaration
  // statement the next order and makes it current for the analysis of its
  // own initializer or body; the guard restores the enclosing order.
  struct DeclarationOrderScope {
    Impl &impl;
    std::size_t enclosing;
    DeclarationOrderScope(Impl &impl, const Stmt &stmt)
        : impl(impl), enclosing(impl.currentDeclarationOrder) {
      if (impl.concreteReanalysis())
        return;
      const auto found = impl.declarationOrders.find(&stmt);
      impl.currentDeclarationOrder =
          found != impl.declarationOrders.end()
              ? found->second
              : impl.declarationOrders
                    .emplace(&stmt, ++impl.declarationOrderCounter)
                    .first->second;
    }
    ~DeclarationOrderScope() { impl.currentDeclarationOrder = enclosing; }
  };
  [[nodiscard]] bool declaredBeforeCurrent(const Stmt *declaration) const {
    if (concreteReanalysis())
      return true;
    const auto found = declarationOrders.find(declaration);
    return found != declarationOrders.end() &&
           found->second < currentDeclarationOrder;
  }
  [[nodiscard]] bool symbolVisibleNow(const Symbol &symbol) const {
    return concreteReanalysis() || symbol.variableDeclaration == nullptr ||
           symbol.declarationOrder == 0 ||
           symbol.declarationOrder < currentDeclarationOrder;
  }
  [[nodiscard]] bool symbolVisibleAt(const Symbol &symbol,
                                     const Token &token) const {
    const auto *context = macroContext(token);
    return !context ? symbolVisibleNow(symbol)
                    : concreteReanalysis() ||
                          symbol.variableDeclaration == nullptr ||
                          symbol.declarationOrder == 0 ||
                          symbol.declarationOrder < context->declarationOrder;
  }

  // The resumable lexical pass over the program's declarations.
  void runLexicalPass(const StmtList &declarations);
  void advanceLexicalPass(const FunctionDecl *until);
  void rebuildLexicalEnvironment();
  void enterLexicalNamespace(const NamespaceDecl &space, SourceUnitId unit);
  bool enterLexicalClass(const ClassDecl &classDecl, SourceUnitId unit);
  void exitLexicalFrame();
  void processLexicalLeaf(const StmtPtr &statement, bool measure);
  void indexLexicallyReachableFunctions(
      const StmtList &declarations,
      std::unordered_set<const FunctionDecl *> &functions) const;
  // What is asked for in its lifetime, `name` asks for. So does the body around
  // it, if it is a lambda's.
  struct AskerScope {
    RequestSessionState &session;
    std::vector<const Token *> enclosing = session.askers;
    bool replaying = std::exchange(session.replaying, false);
    AskerScope(RequestSessionState &session, const Token &name,
               bool lambda = false)
        : session(session) {
      if (!lambda)
        session.askers.clear();
      if (!lambda || !session.askers.empty()) {
        session.askers.push_back(&name);
        session.asks[&name].lambda = lambda;
      }
    }
    AskerScope(const AskerScope &) = delete;
    AskerScope &operator=(const AskerScope &) = delete;
    ~AskerScope() {
      session.askers = std::move(enclosing);
      session.replaying = replaying;
    }
  };
  [[nodiscard]] bool lexicalAdvanceAllowed() const {
    if (requestSession.replaying)
      return true;
    // A local executable region does not itself grant callable-body demand
    // advancement to a namespace/field initializer. Keep the actual callable
    // context as the authority independently of lexical local-binding depth.
    const bool callableBody =
        functionDepth > 0 && (currentFunctionDeclaration || lambdaDepth > 0);
    return (callableBody || constructorDepth > 0 || destructorDepth > 0) &&
           !analyzingFieldInitializer && !analyzingDefaultArgument;
  }
  void beginClassBody(const ClassDecl &stmt, const ClassInfo &info,
                      const SemanticType &type);
  void endClassBody(const ClassInfo &info);

  // The body-local analysis state one function body owns. On-demand body
  // analysis moves it aside, analyses the callee from a clean state, and
  // restores it; the field list mirrors prepareInstanceAnalysis, which resets
  // the same state for a concrete instance. Program-wide accumulations
  // (model, catalog, diagnostics, identity counters, constexpr definitions)
  // are deliberately not part of it.
  struct BodyLocalState {
    ScopeStack scopes;
    decltype(RequestSessionState::typeParameterScopes) typeParameterScopes;
    decltype(RequestSessionState::valueParameterScopes) valueParameterScopes;
    decltype(RequestSessionState::typePackScopes) typePackScopes;
    decltype(RequestSessionState::requirementScopes) requirementScopes;
    decltype(RequestSessionState::currentNamespace) currentNamespace;
    SourceUnitId currentSourceUnit = 0;
    std::optional<ClassId> currentClass;
    const FunctionDecl *currentFunctionDeclaration = nullptr;
    const ConstructorDecl *currentConstructorDeclaration = nullptr;
    bool analyzingFieldInitializer = false;
    bool analyzingConstructorInitializer = false;
    bool analyzingDefaultArgument = false;
    bool analyzingDependentConstantCondition = false;
    bool constantConditionGenericDependency = false;
    decltype(RequestSessionState::currentDefaultArgumentRoot)
        currentDefaultArgumentRoot{};
    decltype(RequestSessionState::currentDefaultParameterNames)
        currentDefaultParameterNames;
    bool analyzingCallCallee = false;
    bool currentStaticMemberFunction = false;
    bool allowPackTypeReference = false;
    bool allowProceduralSyntaxType = false;
    LoanFlowState loanFlow;
    BodyFlowState bodyFlow;
    std::vector<ProgramFullExpressionState> fullExpressionStates;
    std::vector<ValueControlFlowContext> valueControlFlow;
    decltype(RequestSessionState::contextualInitializerType)
        contextualInitializerType;
    decltype(RequestSessionState::contextualInitializerExpression)
        contextualInitializerExpression{};
    decltype(RequestSessionState::contextualReturnValue)
        contextualReturnValue{};
    // A nested body analysis is not part of the enclosing instance's own
    // assertions.
    bool trackAssertionDiagnostics = false;
    decltype(RequestSessionState::contextualOperatorIntegerType)
        contextualOperatorIntegerType;
    decltype(RequestSessionState::contextualCallableResult)
        contextualCallableResult;
    decltype(RequestSessionState::contextualResultUse) contextualResultUse;
    ReceiverMutability currentReceiverMutability = ReceiverMutability::ReadOnly;
    decltype(RequestSessionState::suppressedProjectedPlaceReads)
        suppressedProjectedPlaceReads;
    std::size_t constructorDepth = 0;
    std::size_t destructorDepth = 0;
    std::size_t functionDepth = 0;
    std::size_t loopDepth = 0;
    std::size_t switchDepth = 0;
    std::size_t lambdaDepth = 0;
    decltype(RequestSessionState::lambdaUncapturedLocals)
        lambdaUncapturedLocals;
    decltype(RequestSessionState::structuredBindingElements)
        structuredBindingElements;
    SemanticType currentType = SemanticType::Unknown;
    SemanticType currentReturnType = SemanticType::Unknown;
    std::optional<LambdaReturnContext> currentLambdaReturn;
    ProgramEffectOwner currentProgramEffectOwner;
    decltype(ValueFlowState::rawPointerLoops) rawPointerLoops;
    std::vector<RawProgramStorageState> rawProgramStorage;
    bool measureTopLevelStatements = false;
    bool onDemandBodyAnalysis = false;
    // A demanded body is a separate declaration check, even when its caller
    // is inside a macro expansion. Resume the caller's invocation afterward.
    std::size_t macroExpansionDepth = 0;
    std::size_t macroExpandedBodies = 0;
    std::optional<SourceSpan> macroOutermostInvocation;
    bool macroLimitReported = false;
    decltype(Impl::macroActiveBodies) macroActiveBodies;
    decltype(Impl::proceduralActive) proceduralActive;
    decltype(Impl::proceduralWork) proceduralWork;
    decltype(Impl::proceduralSyntaxBudget) proceduralSyntaxBudget;
    // `constexpr for` expansion state is per declaration: a demanded callee
    // must neither consume nor reset the caller's expansion budget.
    std::vector<ConstexprForFrame> constexprForFrames;
    std::size_t constexprForExpandedBodies = 0;
  };
  [[nodiscard]] BodyLocalState captureBodyLocalState();
  void restoreBodyLocalState(BodyLocalState state);
  // Analyses `function`'s body now if it has not been analysed yet, so a
  // body-derived fact a caller consumes never depends on source order.
  void ensureBodyAnalyzed(const FunctionInfo &function);
  // The one readiness contract for compile-time paths. Ready when the body's
  // facts are final in this context, or when this analyzer owns the context
  // and can make them final in place (analysing a deferred body, reaching a
  // held-back one). Otherwise the need is recorded in the context and the
  // caller must treat the body's facts as unavailable.
  BodyReadiness requireBody(const FunctionDecl *declaration);
  // Demand before record. Under GTI_COMPILER_VALIDATION, checks that a
  // body-derived fact of `body` (function `id`) read at `site` is final in
  // this context, or was requested first: through requireBody (the need is
  // recorded, so the reading attempt is discarded), or as a lookup an
  // instance analysis consulted (late demand repeats it). A read that did
  // neither is an internal error: the fact is the body's pre-analysis value.
  void checkBodyFactRead(const FunctionDecl *body, FunctionId id,
                         const char *site) const;
  // Makes a pending body of an owned context final: analyses a deferred
  // body or reaches a held-back one.
  void resolveBody(const FunctionDecl *declaration);
  [[nodiscard]] bool ownsBodyContext() const {
    return requestSession.bodyContext != nullptr &&
           requestSession.bodyContext->ownedBy(this);
  }
  // Records a need for a body pending in this context without resolving it
  // here (a compile-time path that cannot use the body where it is).
  void noteBodyNeed(const FunctionDecl *declaration);

  // ---- Body-demand attempts ---------------------------------------------
  // A compile-time query or evaluation that may need a pending body runs as
  // an attempt: the needs recorded while it is open (by this analyzer or any
  // worker sharing the context) and the pending constexpr bodies it looked
  // up are the bodies its result depended on without having them. An attempt
  // with none is clean and its result stands. Otherwise, where this analyzer
  // owns the context and is in the body phase, the attempt is discarded (see
  // AttemptCheckpoint), the bodies are made final in resolution order and the
  // attempt is repeated; elsewhere its needs pass to the enclosing attempt,
  // or to the request, whose frontend net repeats the analysis.

  // Everything a discarded attempt must not leave behind. New request state
  // that an attempt can change is added here, once.
  struct AttemptCheckpoint {
    std::size_t diagnostics = 0;
    std::size_t constexprSteps = 0;
    std::optional<ConstexprWorkBudget::Exhaustion> exhaustion;
    std::shared_ptr<std::size_t> requirementQueryWork;
    std::size_t requirementQueryCharged = 0;
    bool nativeObjectLayout = false;
  };
  [[nodiscard]] AttemptCheckpoint captureAttemptCheckpoint() const;
  // Restores `checkpoint` except diagnostics, which the caller manages.
  void restoreAttemptCheckpoint(const AttemptCheckpoint &checkpoint);
  // Re-applies what the attempt between `from` and `to` charged on top of
  // the current state (an attempt kept after its needs could not be met).
  void reapplyAttemptCharges(const AttemptCheckpoint &from,
                             const AttemptCheckpoint &to);
  // Opens an attempt on the context for the scope's duration.
  class BodyAttemptScope {
  public:
    BodyAttemptScope(BodyContext &context, BodyContext::AttemptNeeds &needs);
    ~BodyAttemptScope();
    BodyAttemptScope(const BodyAttemptScope &) = delete;
    BodyAttemptScope &operator=(const BodyAttemptScope &) = delete;

  private:
    BodyContext &context;
    BodyContext::AttemptNeeds &needs;
  };
  // The bodies a closed attempt needed that are still pending here, in
  // resolution order.
  [[nodiscard]] std::vector<const FunctionDecl *>
  attemptOutstandingNeeds(const BodyContext &context,
                          const BodyContext::AttemptNeeds &needs) const;
  // Repeats are bounded: every repeat follows progress (a body became
  // final), and a request has finitely many pending bodies, so the bound is
  // only a guard against a wrong progress test.
  static constexpr std::size_t bodyDemandRoundLimit = 64;
  // Journals a write to a request- or snapshot-lived cache (see
  // BodyContext::write).
  void writeBodyDependentCache(std::function<void()> cacheWrite) {
    if (requestSession.bodyContext != nullptr)
      requestSession.bodyContext->write(std::move(cacheWrite));
    else
      cacheWrite();
  }
  // Constexpr and procedural definitions whose bodies are pending here. A
  // staged-result key counts them as available: a result is recorded only by
  // a clean attempt, which used none of them, so demanding one later must
  // not change the key (see StagedConstantResults).
  [[nodiscard]] std::vector<const FunctionDecl *>
  pendingConstexprDefinitions() const;
  // It also counts the constants that the lifetime check refused: what was
  // found out with one is no more a fact than what was found without a body.
  [[nodiscard]] std::uint64_t bodyNeedSerial() const {
    return (requestSession.bodyContext
                ? requestSession.bodyContext->needSerial()
                : 0) +
           constantRefusalSerial();
  }
  [[nodiscard]] std::uint64_t constantRefusalSerial() const {
    return requestSession.stagedConstants
               ? requestSession.stagedConstants->refusalSerial
               : 0;
  }
  // Whether the last withLateDemand result was computed with every needed
  // body available; only such a result may be retained across snapshots.
  bool lateDemandResultClean = true;
  [[nodiscard]] bool bodyDemandResolving() const {
    return ownsBodyContext() && bodyPhaseActive && !instanceAnalysisActive;
  }

  template <typename Attempt>
  auto withBodyDemands(Attempt &&attempt) -> decltype(attempt()) {
    const std::shared_ptr<BodyContext> context = requestSession.bodyContext;
    if (context == nullptr || !context->anyUnfinished())
      return attempt();
    const bool resolving = bodyDemandResolving();
    for (std::size_t round = 0;; ++round) {
      const AttemptCheckpoint checkpoint = captureAttemptCheckpoint();
      const std::uint64_t startRevision = context->revision();
      BodyContext::AttemptNeeds needs{
          .resolving = resolving,
          .reschedulable = resolving && round + 1 < bodyDemandRoundLimit
                               ? &deferredBodyIndex
                               : nullptr};
      auto result = [&] {
        const BodyAttemptScope scope(*context, needs);
        return attempt();
      }();
      const std::vector<const FunctionDecl *> outstanding =
          attemptOutstandingNeeds(*context, needs);
      // Any recorded need taints the attempt, even one a nested attempt made
      // available meanwhile: this result was computed without the body.
      if (outstanding.empty() && needs.needs.empty()) {
        context->commitWrites(needs);
        context->carryRequests(needs);
        return result;
      }
      const auto passOn = [&] {
        context->carryRequests(needs);
        for (const FunctionDecl *body : outstanding)
          if (context->pending(body))
            context->need(*body);
      };
      if (!resolving || round + 1 >= bodyDemandRoundLimit) {
        passOn();
        return result;
      }
      // Discard the attempt: its diagnostics are set aside (a failure it
      // reported may be an artefact of the missing body) and its charges
      // undone, so the repeat charges the same work afresh.
      const AttemptCheckpoint attemptEnd = captureAttemptCheckpoint();
      std::vector<Diagnostic> attemptDiagnostics(
          std::make_move_iterator(
              diagnostics.begin() +
              static_cast<std::ptrdiff_t>(checkpoint.diagnostics)),
          std::make_move_iterator(diagnostics.end()));
      diagnostics.resize(checkpoint.diagnostics);
      restoreAttemptCheckpoint(checkpoint);
      for (const FunctionDecl *body : outstanding)
        resolveBody(body);
      if (context->revision() != startRevision)
        continue;
      // Nothing became available: keep the attempt as it was.
      diagnostics.insert(diagnostics.end(),
                         std::make_move_iterator(attemptDiagnostics.begin()),
                         std::make_move_iterator(attemptDiagnostics.end()));
      reapplyAttemptCharges(checkpoint, attemptEnd);
      passOn();
      return result;
    }
  }
  void enterDeclarationContext(const std::vector<std::string> &namespaceScope,
                               SourceUnitId sourceUnit,
                               std::optional<ClassId> owner);
  void addEnclosingClassStaticMembers(ClassId owner);
  void exitDeclarationContext(std::optional<ClassId> owner);
  SemanticType &currentType = requestSession.currentType;
  SemanticType &currentReturnType = requestSession.currentReturnType;
  std::optional<ClassId> &currentClass = requestSession.currentClass;
  bool &analyzingFieldInitializer = requestSession.analyzingFieldInitializer;
  bool &analyzingConstructorInitializer =
      requestSession.analyzingConstructorInitializer;
  bool &analyzingDefaultArgument = requestSession.analyzingDefaultArgument;
  const Expr *&currentDefaultArgumentRoot =
      requestSession.currentDefaultArgumentRoot;
  std::unordered_set<std::string> &currentDefaultParameterNames =
      requestSession.currentDefaultParameterNames;
  bool &analyzingCallCallee = requestSession.analyzingCallCallee;
  const Call *&immediateCallReceiver = requestSession.immediateCallReceiver;
  bool &analyzingPackFoldElement = requestSession.analyzingPackFoldElement;
  bool &analyzingDependentConstantCondition =
      requestSession.analyzingDependentConstantCondition;
  bool &constantConditionGenericDependency =
      requestSession.constantConditionGenericDependency;
  bool &allowPayloadEnumeratorReference =
      requestSession.allowPayloadEnumeratorReference;
  bool &currentStaticMemberFunction =
      requestSession.currentStaticMemberFunction;
  bool &allowPackTypeReference = requestSession.allowPackTypeReference;
  bool &resolvingGenericTypeDefault =
      requestSession.resolvingGenericTypeDefault;
  bool &deferringTypeAliasConstraints =
      requestSession.deferringTypeAliasConstraints;
  bool &deferringNominalDefaultConstraints =
      requestSession.deferringNominalDefaultConstraints;
  std::vector<DeferredInlineConceptConstraint>
      &deferredInlineConceptConstraints =
          requestSession.deferredInlineConceptConstraints;
  LoanFlowState &loanFlow = requestSession.loanFlow;
  BodyFlowState &bodyFlow = requestSession.bodyFlow;
  std::vector<ValueControlFlowContext> &valueControlFlow =
      requestSession.valueFlow.controlFlow;
  bool &instanceClassContextActive = requestSession.instanceClassContextActive;
  bool &instanceAnalysisActive = requestSession.instanceAnalysisActive;
  const SemanticModel *&instanceBaseModel = requestSession.instanceBaseModel;
  const SemanticModel *&reanalysisBase = requestSession.reanalysisBase;
  const InstanceAnalysisKey *&reanalysisKey = requestSession.reanalysisKey;
  const FunctionDecl *&currentFunctionDeclaration =
      requestSession.currentFunctionDeclaration;
  const ConstructorDecl *&currentConstructorDeclaration =
      requestSession.currentConstructorDeclaration;
  std::optional<SemanticType> &contextualInitializerType =
      requestSession.contextualInitializerType;
  const Expr *&contextualInitializerExpression =
      requestSession.contextualInitializerExpression;
  const Expr *&contextualReturnValue = requestSession.contextualReturnValue;
  std::optional<SemanticType> &contextualOperatorIntegerType =
      requestSession.contextualOperatorIntegerType;
  const LiteralExpr *&signedSuffixedIntegerLiteral =
      requestSession.signedSuffixedIntegerLiteral;
  std::optional<ContextualCallableResult> &contextualCallableResult =
      requestSession.contextualCallableResult;
  std::optional<ResultUse> &contextualResultUse =
      requestSession.contextualResultUse;
  ReceiverMutability &currentReceiverMutability =
      requestSession.currentReceiverMutability;
  std::size_t &constructorDepth = requestSession.constructorDepth;
  std::size_t &destructorDepth = requestSession.destructorDepth;
  std::size_t &functionDepth = requestSession.functionDepth;
  std::size_t &loopDepth = requestSession.loopDepth;
  std::size_t &switchDepth = requestSession.switchDepth;
  std::size_t &lambdaDepth = requestSession.lambdaDepth;
  std::size_t &unsafeDepth = requestSession.unsafeDepth;
  std::size_t &suppressLoanPlaceAccessDepth =
      requestSession.suppressLoanPlaceAccessDepth;
  std::size_t &preferReadOnlySubscriptReceiverDepth =
      requestSession.preferReadOnlySubscriptReceiverDepth;
  std::vector<const Expr *> &suppressedProjectedPlaceReads =
      requestSession.suppressedProjectedPlaceReads;
  ProgramEffectOwner &currentProgramEffectOwner =
      requestSession.currentProgramEffectOwner;
  std::unordered_map<ProgramEffectOwner, ProgramEffectSummary,
                     ProgramEffectOwnerHash> &programEffects =
      requestSession.programEffects;
  std::size_t &programStoragePlaceUseDepth =
      requestSession.programStoragePlaceUseDepth;
  GenericParameterId &nextGenericParameterId =
      requestSession.catalog.nextGenericParameterId;
  ConstructorId &nextConstructorId = requestSession.catalog.nextConstructorId;
  std::size_t &nextDefaultArgumentEffectOwner =
      requestSession.catalog.nextDefaultArgumentEffectOwner;
  FunctionId &nextFunctionId = requestSession.catalog.nextFunctionId;
  LambdaId &nextLambdaId = requestSession.nextLambdaId;
  std::size_t &nextPlaceSelectionId = requestSession.nextPlaceSelectionId;

  TargetInfo target;
  const SourceGraph *sourceGraph = nullptr;
  // By requester and declaring unit: 0 until asked, else 1 or 2 if visible.
  mutable std::vector<std::vector<std::uint8_t>> visibleUnits;
  // Collects the generic enums the type query in progress asks for.
  mutable std::vector<SemanticType> *enumsAsked = nullptr;
  const SourceManager *sources = nullptr;
  // The written `async int main` can be the body of its generated entry.
  bool asyncProgramEntryBound = false;
  // Mirrors FrontendOptions::toolingOccurrences; reapplied after the
  // model is cleared at the start of each check().
  bool toolingOccurrences = true;
  FrontendWorkMetrics *workMetrics = nullptr;
  RawPointerAuditMode rawPointerAudit = RawPointerAuditMode::Off;
  // Fragment analysis may resolve declarations without publishing executable
  // code. Closed executable/library requests need every actual GTI call target.
  bool requireFunctionDefinitions = false;
  TrustedBodyAnalysis trustedBodies = TrustedBodyAnalysis::Complete;
  // Whether what the last build recorded of a body stands for checking it. A
  // worker that checks one instance takes this from the analysis it serves.
  bool readsRecords = trustedBodies == TrustedBodyAnalysis::Reachable;
  SourceDebugProfile sourceDebugProfile = SourceDebugProfile::None;
  // The compilation's per-request limits (FrontendOptions::limits). Every
  // worker analyzer this one creates receives the same value.
  CompileLimits compileLimits;
  // Only a synchronous result-summary worker has an external base. Its
  // caller is suspended until the worker and the instance delta have been
  // destroyed.
  const SemanticModel *const summaryBase;

  // Staging lends this base during a synchronous instance analysis. HIR
  // consumes the resulting delta before the caller can mutate its model.
  const SemanticModel *stagedBase = nullptr;
  struct StagedBaseScope {
    Impl &worker;
    const SemanticModel *previous;
    StagedBaseScope(Impl &worker, const SemanticModel &base)
        : worker(worker), previous(std::exchange(worker.stagedBase, &base)) {}
    ~StagedBaseScope() { worker.stagedBase = previous; }
    StagedBaseScope(const StagedBaseScope &) = delete;
    StagedBaseScope &operator=(const StagedBaseScope &) = delete;
  };
  const SemanticModel &borrowedInstanceBase(const SemanticModel &owned) const {
    if (summaryBase)
      return *summaryBase;
    return stagedBase ? *stagedBase : owned;
  }

  // ---- Staged constant evaluation worker --------------------------------
  struct StagedInstanceMemo;
  // The model the constants required here stage against: this analyzer's
  // canonical model, which an open concrete reanalysis has detached into its
  // scope. Never the reanalysis's partial delta, whose copy would keep
  // reading through to a scope that is gone once the reanalysis closes.
  [[nodiscard]] const SemanticModel &constexprStagingModel() const {
    return reanalysisBase != nullptr ? *reanalysisBase : semanticModel;
  }
  // The analyzer a staged constexpr evaluation lowers its constant instance
  // through. It owns its catalog, flow state and visible definition sets,
  // so it is kept while those inputs remain the same. The worker is keyed by
  // the current declaration order, whether a
  // concrete reanalysis (which sees every analysed definition) is open, and
  // the constexpr definitions and constructors available. Completing the
  // primary analysis drops the worker. A late-demand batch does not: it
  // completes only deferred trusted bodies, never constexpr ones, so nothing a
  // staged constant can execute changes. Per-evaluation context (the work
  // budget, raw result queries, the open reanalyses, the lambda identity
  // floor) is refreshed on every use.
  struct StagedWorker {
    std::unique_ptr<Impl> impl;
    std::shared_ptr<StagedInstanceMemo> instanceMemo;
    bool reanalysis = false;
    std::size_t declarationOrder = 0;
    std::size_t definitions = 0;
    std::size_t constructors = 0;
    // The body context revision the snapshot was taken at: a body completed
    // since then is missing from it.
    std::uint64_t bodyRevision = 0;
  };
  StagedWorker stagedWorker;
  [[nodiscard]] Impl &
  stagedWorkerFor(const std::shared_ptr<ConstexprWorkBudget> &work,
                  bool dispensable = false);
  // Whether the constant depends on a parameter that has no concrete type or
  // value, of its own code or of the body that asks for it.
  [[nodiscard]] bool
  openConstantInputs(const GenericSubstitution &substitution) const;
};

// The frozen analyzer of a trusted prefix (see semantic_preamble.h). It owns
// the prefix program, so the syntax its state refers to stays alive, and the
// spent analyzer whose session state resumed analyses copy. Immutable once
// built; analyzers on several threads may adopt it at once.
class SemanticPreamble {
public:
  SemanticPreamble(Program prefix, std::unique_ptr<SemanticVisitor::Impl> state)
      : prefix(std::move(prefix)), state(std::move(state)) {}
  ~SemanticPreamble() = default;

  SemanticPreamble(const SemanticPreamble &) = delete;
  SemanticPreamble &operator=(const SemanticPreamble &) = delete;

  [[nodiscard]] std::size_t declarationCount() const {
    return prefix.declarations().size();
  }
  // Distinct for every preamble ever built in this process, so reusable
  // records that refer to a preamble's synthesized syntax are never served
  // under another preamble of the same units.
  [[nodiscard]] std::uint64_t identity() const { return identity_; }

  Program prefix;
  std::unique_ptr<SemanticVisitor::Impl> state;

  // Requirements proved of argument types built only from this preamble's own
  // declarations, shared by every analysis that adopts it. A named concept,
  // or a requirement written in a preamble declaration and queried with that
  // declaration's lookup scope, is evaluated in its declaring unit, which
  // sees only its direct includes, never a later program's units. Only
  // satisfied requirements are recorded.
  struct ConceptProofKey {
    ConceptId conceptId = 0;
    const ConceptApplication *syntax = nullptr;
    const ConstraintExpression *expression = nullptr;
    std::size_t expressionApplication = 0;
    bool trustedMemberAccess = false;
    std::optional<std::vector<std::string>> lookupScope;
    std::vector<SemanticType> arguments;
    friend bool operator==(const ConceptProofKey &,
                           const ConceptProofKey &) = default;
  };
  [[nodiscard]] bool provedConcept(const ConceptProofKey &key) const {
    const std::lock_guard lock(conceptProofMutex);
    const auto found = conceptProofs.find({key.conceptId, key.syntax});
    return found != conceptProofs.end() &&
           std::find(found->second.begin(), found->second.end(), key) !=
               found->second.end();
  }
  void recordConceptProof(ConceptProofKey key) const {
    const std::lock_guard lock(conceptProofMutex);
    if (conceptProofCount >= 65536)
      return;
    auto &proved = conceptProofs[{key.conceptId, key.syntax}];
    if (std::find(proved.begin(), proved.end(), key) == proved.end()) {
      proved.push_back(std::move(key));
      ++conceptProofCount;
    }
  }

  // Initializer-effect results of concrete instances whose target and type
  // arguments are this preamble's own declarations, shared by every analysis
  // that adopts it (see Impl::closeConcreteProgramEffects). Such an instance
  // analysis reads only preamble declarations, so its exported effect graph
  // is the same in every adopting program. Nodes keep their order; an edge to
  // ConcreteLocal{i + 1} names nodes[i], and an edge to ConcreteInstance{j +
  // 1} names queries[j] by identity, registered again on replay.
  struct EffectQueryKey {
    SemanticVisitor::Impl::ProgramEffectOwner target;
    SemanticType owner = SemanticType::Unknown;
    std::vector<SemanticType> types;
    std::vector<CompileTimeValue> values;
    friend bool operator==(const EffectQueryKey &,
                           const EffectQueryKey &) = default;
  };
  // Only clean, valid analyses are recorded; an invalid query is analysed
  // again so its diagnostics keep their ordinary provider.
  struct EffectQueryResult {
    std::vector<std::pair<SemanticVisitor::Impl::ProgramEffectOwner,
                          SemanticVisitor::Impl::ProgramEffectSummary>>
        nodes;
    std::optional<std::size_t> root;
    std::vector<std::pair<EffectQueryKey, SourceSpan>> queries;
  };
  [[nodiscard]] std::shared_ptr<const EffectQueryResult>
  effectQuery(std::size_t hash, const EffectQueryKey &key) const {
    const std::lock_guard lock(effectQueryMutex);
    const auto bucket = effectQueries.find(hash);
    if (bucket == effectQueries.end())
      return nullptr;
    for (const auto &[candidate, result] : bucket->second)
      if (candidate == key)
        return result;
    return nullptr;
  }
  void recordEffectQuery(std::size_t hash, EffectQueryKey key,
                         EffectQueryResult result) const {
    const std::lock_guard lock(effectQueryMutex);
    if (effectQueryCount >= 65536)
      return;
    auto &bucket = effectQueries[hash];
    for (const auto &[candidate, _] : bucket)
      if (candidate == key)
        return;
    bucket.emplace_back(
        std::move(key),
        std::make_shared<const EffectQueryResult>(std::move(result)));
    ++effectQueryCount;
  }

private:
  mutable std::mutex effectQueryMutex;
  mutable std::unordered_map<
      std::size_t,
      std::vector<
          std::pair<EffectQueryKey, std::shared_ptr<const EffectQueryResult>>>>
      effectQueries;
  mutable std::size_t effectQueryCount = 0;
  mutable std::mutex conceptProofMutex;
  mutable std::map<std::pair<ConceptId, const ConceptApplication *>,
                   std::vector<ConceptProofKey>>
      conceptProofs;
  mutable std::size_t conceptProofCount = 0;
  std::uint64_t identity_ = nextIdentity();
  static std::uint64_t nextIdentity();
};

} // namespace lang
