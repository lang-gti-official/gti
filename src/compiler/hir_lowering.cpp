#include "gti/application_functions.h"
#include "gti/hir.h"
#include "gti/hir_expression_cache.h"
#include "gti/instance_identities.h"
#include "gti/instance_requests.h"
#include "gti/source_graph.h"
#include <cstdlib>

#include "diagnostic_registry.h"
#include "gti/generic_instantiation_limits.h"
#include "gti/semantic_analyzer.h"
#include "gti/support.h"
#include "gti/work_census.h"
#include "hir_mir_reuse.h"

#include <limits>
#include <map>
#include <span>
#include <tuple>
#include <unordered_set>

namespace lang {

namespace {

// An element bounds check: the only failure of selecting an array or text
// view element.
[[nodiscard]] bool indexBoundsOrigin(const DefinedFailureOrigin &origin) {
  return !origin.outcomes.empty() &&
         std::all_of(origin.outcomes.begin(), origin.outcomes.end(),
                     [](const DefinedFailureOutcome &outcome) {
                       return outcome.code ==
                              DefinedFailureCode::IndexOutOfBounds;
                     });
}

} // namespace

class HirLowerer::Impl {
public:
  explicit Impl(TargetInfo target, HirLoweringScope scope)
      : target(std::move(target)), errorLimit(scope.errorLimit),
        reachablePrefixRequested(scope.reachablePrefix),
        entryDeclarations(scope.entryDeclarations),
        completeDeclarations(std::move(scope.completeDeclarations)),
        borrowCheckedDeclarations(std::move(scope.borrowCheckedDeclarations)),
        expressionCache(scope.expressionCache), reuse(scope.reuse),
        packageGraph(scope.packageGraph),
        verifiedUnits(scope.verifiedUnits.begin(), scope.verifiedUnits.end()),
        packageSources(scope.packageSources),
        packageSourcePlaces(scope.packageSourcePlaces),
        packageConstructors(scope.packageConstructors),
        constantSignatures(scope.constantSignatures),
        inspectsApart(scope.inspectsApart),
        beforeInspected(std::move(scope.beforeInspected)),
        overlook(std::move(scope.overlook)),
        recordWrittenUses(scope.recordWrittenUses),
        executableRootsOnly(scope.executableRootsOnly),
        recordDemands(scope.recordDemands),
        demandRowLimit(std::min(scope.demandRowLimit, HirDemandTrace::maxRows)),
        omitLibraryOnlyBodies(scope.omitLibraryOnlyBodies),
        trustedUnits(scope.trustedUnits.begin(), scope.trustedUnits.end()),
        trustedSources(scope.trustedSources.begin(),
                       scope.trustedSources.end()) {}

  HirLoweringResult lowerEditedFunction(const SemanticModel &model,
                                        SemanticInstanceProvider &provider,
                                        FunctionId root,
                                        const BlockStmt &changed) {
    initialize(model, provider, model.sourceDebugProfile());
    // This closure has no claim to the complete program's statement inventory.
    output.program.semanticAnalysisSeal = {
        .programSnapshot = model.analysisSeal().programSnapshot,
        .target = target,
        .sourceGraph = model.analysisSeal().sourceGraph};
    const auto *function = model.findFunction(root);
    if (!function || !function->bodyDeclaration() ||
        !enqueueFunction(*function, {}, {}, {}, {}, function->returnType,
                         function->parameterTypes)) {
      output.program.valid_ = false;
      return std::move(output);
    }
    editedDeclaration = function->bodyDeclaration();
    replacementBody = &changed;
    prepareModuleStorage(false);
    processPendingInstances();
    for (const auto &[id, entry] : output.program.packageEntries_)
      if (functionAnalyses.contains(id))
        output.recheckedFunctions.push_back(id);
    for (const auto &[id, entry] : output.program.packageConstructors_)
      if (constructorAnalyses.contains(id))
        output.recheckedConstructors.push_back(id);
    finishSourceDebugInventory();
    nameTypeIdentities();
    output.program.valid_ = output.requiredSemanticBodies.empty() &&
                            !hasErrorDiagnostics(output.diagnostics) &&
                            lifecycleValid;
    return std::move(output);
  }

  [[nodiscard]] HirLoweringResult lowerConstantFunction(
      const SemanticModel &semantics, SemanticInstanceProvider &provider,
      FunctionId root, const std::vector<FunctionId> &completedFunctions,
      const GenericSubstitution &substitution,
      const std::vector<ConstructorId> &completedConstructors,
      const Expr *expressionRoot, std::span<const SymbolId> storageDependencies,
      const SourceGraph *producerGraph) {
    initializeConstant(semantics, provider, completedFunctions,
                       completedConstructors);
    constantExpression = expressionRoot;
    constantExpressionFunction = root;
    const FunctionInfo *function = semantics.findFunction(root);
    // Only callees stage lazily: the requested root must itself be a
    // completed constexpr definition.
    if (function == nullptr || function->declaration == nullptr ||
        (!function->declaration->isConstexpr() &&
         !function->declaration->isProceduralMacro()) ||
        std::find(constantFunctions.begin(), constantFunctions.end(), root) ==
            constantFunctions.end()) {
      output.program.valid_ = false;
      return std::move(output);
    }
    // The parent model already owns its native-layout requirement. A
    // reusable producer must report the *additional* requirement from
    // staging its concrete instances, even under an already marked caller.
    // Keep the target and all actual layouts, including erased queries.
    if (function->declaration->isProceduralMacro()) {
      proceduralClosure = true;
      output.program.nativeObjectLayout_ = false;
      if (producerGraph && producerGraph->findUnit(function->sourceUnit)) {
        // Only the producer's graph goes into this partial HIR. Keep the
        // original source IDs and every trust/contract field for the units
        // that can supply declarations. No caller may supply a trusted fact.
        auto &domain = output.program.semanticAnalysisSeal.sourceGraph;
        const auto keep =
            producerGraph->proceduralDependencies(function->sourceUnit);
        domain.entry = function->sourceUnit;
        std::erase_if(domain.units,
                      [&](const auto &u) { return !keep.contains(u.id); });
        for (auto &u : domain.units)
          u.entry = u.id == domain.entry;
        std::erase_if(domain.dependencies, [&](const auto &edge) {
          return !keep.contains(edge.source);
        });
      }
    }
    std::vector<SemanticType> types;
    std::vector<CompileTimeValue> values;
    std::vector<SemanticType> ownerTypes;
    std::vector<CompileTimeValue> ownerValues;
    if (function->ownerClass != 0) {
      const auto *owner = semantics.findClassType(function->ownerClass);
      if (owner == nullptr) {
        output.program.valid_ = false;
        return std::move(output);
      }
      for (const auto &parameter : owner->genericParameters) {
        if (parameter.value ? !substitution.values.contains(parameter.id)
                            : !substitution.types.contains(parameter.id)) {
          output.program.valid_ = false;
          return std::move(output);
        }
        if (parameter.value)
          ownerValues.push_back(substitution.values.at(parameter.id));
        else
          SemanticType::appendExpandedArgument(
              ownerTypes, substitution.types.at(parameter.id));
      }
      // A selected class profile's binders are not its public arguments:
      // Profile<void, E> binds only E. Reconstruct the exact semantic pattern
      // before ordinary instance discovery, just as a runtime receiver does.
      if (!owner->genericArgumentPatterns.empty()) {
        ownerTypes.clear();
        for (const auto &pattern : owner->genericArgumentPatterns)
          SemanticType::appendExpandedArgument(
              ownerTypes, substitute(pattern, substitution));
      }
    }
    for (const auto &parameter : function->genericParameters) {
      if (parameter.value ? !substitution.values.contains(parameter.id)
                          : !substitution.types.contains(parameter.id)) {
        output.program.valid_ = false;
        return std::move(output);
      }
      if (parameter.value)
        values.push_back(substitution.values.at(parameter.id));
      else
        SemanticType::appendExpandedArgument(
            types, substitution.types.at(parameter.id));
    }
    auto parameters = function->parameterTypes;
    for (auto &type : parameters)
      type = provider.computedType(substitute(type, substitution));
    if (enqueueFunction(*function, ownerTypes, ownerValues, std::move(types),
                        std::move(values),
                        provider.computedType(
                            substitute(function->returnType, substitution)),
                        std::move(parameters)) == 0) {
      output.program.valid_ = false;
      return std::move(output);
    }
    for (const auto symbol : storageDependencies)
      stageConstantProgramStorage(symbol);
    return finishConstant();
  }

  [[nodiscard]] HirLoweringResult lowerConstantConstructor(
      const SemanticModel &semantics, SemanticInstanceProvider &provider,
      const ResolvedConstructionInfo &root,
      const std::vector<FunctionId> &completedFunctions,
      const std::vector<ConstructorId> &completedConstructors,
      std::span<const SymbolId> storageDependencies) {
    initializeConstant(semantics, provider, completedFunctions,
                       completedConstructors);
    if (enqueueConstructor(root) == 0) {
      output.program.valid_ = false;
      return std::move(output);
    }
    for (const auto symbol : storageDependencies)
      stageConstantProgramStorage(symbol);
    return finishConstant();
  }

  [[nodiscard]] HirLoweringResult lower(const Program &source,
                                        const SemanticModel &semantics,
                                        SemanticInstanceProvider &provider) {
    initialize(semantics, provider, semantics.sourceDebugProfile());
    if (!baseModel->analysisSeal().matchesProgram(source, target)) {
      output.program.valid_ = false;
      return std::move(output);
    }
    if (recordDemands && reachablePrefixRequested && !entryDeclarations &&
        !borrowCheckedDeclarations && !omitLibraryOnlyBodies)
      output.demands.emplace();
    // For a reachable prefix, discover everything reachable from the program
    // roots first. Every instance is appended to its table when first
    // enqueued and is complete once processed, so the tables at this point
    // are a closed prefix of the final program: nothing discovered later is
    // referenced from it. An entry-unit scope seeds the roots and the unit's
    // own declarations and never seeds the rest. Otherwise every declaration
    // is seeded first, which keeps the complete program's established
    // instance order.
    if (entryDeclarations) {
      seedProgramRoots(source.declarations());
      const StmtList &declarations = source.declarations();
      const std::size_t end =
          std::min(declarations.size(),
                   entryDeclarations->first + entryDeclarations->second);
      for (std::size_t index = entryDeclarations->first; index < end; ++index) {
        seedDeclaration(declarations[index], std::nullopt);
      }
    } else if (reachablePrefixRequested) {
      {
        const DemandScope demand(*this, HirDemandTrace::Root::Kind::Program);
        seedProgramRoots(source.declarations());
      }
      if (packageGraph)
        for (const auto &unit : packageGraph->sourceUnits())
          for (const auto &entries : unit.packageEntries)
            if (unit.entry && entries->application) {
              incompleteDemands = true;
              seedEditedFunctions(source.declarations(), *entries);
              seedRequestedInstances(source, *entries);
            }
    } else {
      seedDeclarations(source.declarations(), std::nullopt);
    }
    {
      const DemandScope demand(*this,
                               HirDemandTrace::Root::Kind::ModuleStorage);
      prepareModuleStorage(true);
    }
    processPendingInstances();
    seedRequestedClosures();
    const InstanceCounts reachable = instanceCounts();
    demandPhase = HirDemandTrace::Phase::Diagnostic;
    // Every other declaration in scope is still lowered: concrete semantic
    // analysis of its instances is what reports their diagnostics.
    if (reachablePrefixRequested && !entryDeclarations) {
      if (completeDeclarations) {
        const StmtList &declarations = source.declarations();
        for (const auto &[first, count] : *completeDeclarations) {
          const std::size_t end = std::min(declarations.size(), first + count);
          for (std::size_t index = first; index < end; ++index) {
            seedDemandDeclaration(declarations[index]);
          }
        }
      } else {
        if (borrowCheckedDeclarations) {
          const StmtList &declarations = source.declarations();
          for (const auto &[first, count] : *borrowCheckedDeclarations) {
            const std::size_t end =
                std::min(declarations.size(), first + count);
            for (std::size_t index = first; index < end; ++index)
              seedDemandDeclaration(declarations[index]);
          }
          processPendingInstances();
          borrowCheckedCounts = instanceCounts();
        }
        for (const auto &declaration : source.declarations())
          seedDemandDeclaration(declaration);
      }
      processPendingInstances();
    }
    finishSourceDebugInventory();
    nameTypeIdentities();
    output.program.valid_ = output.requiredSemanticBodies.empty() &&
                            !hasErrorDiagnostics(output.diagnostics) &&
                            lifecycleValid;
    const PhaseTimeScope verifyScope("hir-verify-plans");
    if (output.program.valid_ &&
        !verifyHirProgramPlans(*baseModel, output.program).valid()) {
      output.program.valid_ = false;
    }
    if (output.program.valid_ && reachable != instanceCounts()) {
      HirProgram prefix = reachablePrefix(reachable);
      if (verifyHirProgramPlans(*baseModel, prefix).valid()) {
        output.reachable = std::move(prefix);
      }
    }
    if (output.program.valid_ && borrowCheckedCounts &&
        *borrowCheckedCounts != instanceCounts()) {
      HirProgram prefix = reachablePrefix(*borrowCheckedCounts);
      if (verifyHirProgramPlans(*baseModel, prefix).valid())
        output.borrowChecked = std::move(prefix);
    }
    finishDemands(reachable);
    if (inspectsApart && output.program.valid_)
      lowerInspected(source);
    return std::move(output);
  }

private:
  // What HirLoweringScope::inspectsApart asks for. It starts from the finished
  // program and gives everything that it changes back.
  void lowerInspected(const Program &source) {
    const PhaseTimeScope timeScope("region-check-extra-hir");
    const UncountedWork uncounted;
    if (beforeInspected)
      beforeInspected();
    const InstanceCounts before = instanceCounts();
    HirProgram finished = output.program;
    HirLoweringResult kept = std::exchange(
        output, HirLoweringResult{.program = std::move(output.program)});
    auto *const expressions = std::exchange(expressionCache, nullptr);
    auto *const lowerings = std::exchange(reuse, nullptr);
    const bool demanded = std::exchange(recordDemands, false);
    // The program is within its limit. This adds what nothing calls and what
    // each constant ran under a limit of its own, so it gets a larger one,
    // which still ends an endless expansion.
    const std::size_t limit = maximumDiscoveredInstances;
    maximumDiscoveredInstances = discoveredGenericInstances + 4 * limit;
    inspectsEveryBody = true;
    const StmtList &declarations = source.declarations();
    // An editor judges the other files where they are open themselves.
    const auto scope = entryDeclarations
                           ? std::optional(std::vector{*entryDeclarations})
                           : completeDeclarations;
    if (scope)
      for (const auto &[first, count] : *scope)
        for (std::size_t index = first;
             index < std::min(declarations.size(), first + count); ++index)
          seedDeclaration(declarations[index], std::nullopt);
    else
      seedDeclarations(declarations, std::nullopt);
    processPendingInstances();
    lowerConstantInstances();
    finishSourceDebugInventory();
    maximumDiscoveredInstances = limit;
    inspectsEveryBody = false;
    recordDemands = demanded;
    reuse = lowerings;
    expressionCache = expressions;
    HirLoweringResult made = std::exchange(output, std::move(kept));
    output.program = std::move(finished);
    const auto after = [&] {
      std::swap(output.program, made.program);
      const InstanceCounts counts = instanceCounts();
      std::swap(output.program, made.program);
      return counts;
    }();
    const auto plans = verifyHirProgramPlans(*baseModel, made.program);
    const bool complete =
        lifecycleValid && made.requiredSemanticBodies.empty() &&
        !hasErrorDiagnostics(made.diagnostics) && plans.valid();
    lifecycleValid = true;
    if (before == after && complete)
      return;
    // The frontend analyzes these library bodies and lowers again.
    for (const FunctionDecl *body : made.requiredSemanticBodies)
      if (std::ranges::find(output.requiredSemanticBodies, body) ==
          output.requiredSemanticBodies.end())
        output.requiredSemanticBodies.push_back(body);
    if (complete)
      output.inspected = std::move(made.program);
    else
      output.inspectionGap = !made.diagnostics.empty()
                                 ? made.diagnostics.front().message
                             : !plans.valid() ? plans.errors.front()
                                              : "they could not be lowered";
  }

  // With what they call, which can be more than an evaluation needed. What
  // cannot be lowered is missing from the program, and the inspection says so.
  void lowerConstantInstances() {
    const HirConstantInstances *const constants =
        instanceProvider->constantInstances();
    // Lowering one can evaluate more.
    for (std::size_t i = 0; constants && i < constants->all().size(); ++i) {
      enqueueInstance(HirConstantInstances::Instance(constants->all()[i]));
      processPendingInstances();
    }
  }

  void enqueueInstance(const HirConstantInstances::Instance &one) {
    std::optional<HirClassInstanceId> owner;
    if (one.owner.kind == SemanticType::Class)
      owner = enqueueClass(one.owner);
    if (const auto *function = std::get_if<const FunctionDecl *>(&one.source)) {
      if (const FunctionInfo *info = baseModel->findFunction(**function))
        (void)enqueueFunction(*info, one.owner.arguments,
                              one.owner.valueArguments, one.types, one.values,
                              one.returnType, one.parameterTypes);
    } else if (const auto *constructor =
                   std::get_if<const ConstructorDecl *>(&one.source)) {
      if (const ConstructorInfo *info =
              baseModel->findConstructor(**constructor))
        (void)enqueueConstructor({.constructor = info->id,
                                  .declaration = *constructor,
                                  .constructedType = one.owner,
                                  .typeArguments = one.types,
                                  .valueArguments = one.values,
                                  .parameterTypes = one.parameterTypes,
                                  .borrowOrigin = one.borrowOrigin,
                                  .borrowArgument = one.borrowParameter,
                                  .borrowAccess = one.borrowAccess,
                                  .borrowArguments = one.borrowParameters});
    } else if (owner &&
               std::holds_alternative<const DestructorDecl *>(one.source)) {
      (void)enqueueDestructor(*owner);
    }
  }

  // Values that hold syntax exist only where the compiler runs the code.
  [[nodiscard]] bool lowersSyntax() const {
    return constantClosure || inspectsEveryBody;
  }

  using DemandKind = HirDemandTrace::Kind;
  using DemandRoot = HirDemandTrace::Root;
  using DemandNode = HirDemandTrace::Node;

  class DemandScope {
  public:
    DemandScope(Impl &impl, DemandKind kind, std::size_t id)
        : impl(impl), previous(impl.demandParent),
          walked(std::exchange(impl.walksArguments, false)) {
      if (impl.output.demands)
        impl.demandParent = DemandNode{kind, id};
    }
    DemandScope(Impl &impl, DemandRoot::Kind kind,
                const std::optional<SourceSpan> &source = {})
        : impl(impl), previous(impl.demandParent),
          walked(std::exchange(impl.walksArguments, false)) {
      if (!impl.output.demands)
        return;
      auto &trace = *impl.output.demands;
      if (!impl.demandRowAvailable())
        return;
      // The members of one using group share its extent, so they are one root.
      // So is everything that an edit requests.
      std::size_t row = trace.roots.size() + 1;
      if (kind == DemandRoot::Kind::Requested ||
          (kind == DemandRoot::Kind::Declaration && source)) {
        const SourceSpan extent = source.value_or(SourceSpan{});
        row = impl.demandRoots
                  .try_emplace(
                      std::tuple(extent.source, extent.start, extent.end), row)
                  .first->second;
      }
      if (row > trace.roots.size())
        trace.roots.push_back({kind, source, impl.demandPhase});
      impl.demandParent = DemandNode{DemandKind::Root, row};
    }
    ~DemandScope() {
      impl.demandParent = previous;
      impl.walksArguments = walked;
    }
    DemandScope(const DemandScope &) = delete;
    DemandScope &operator=(const DemandScope &) = delete;

  private:
    Impl &impl;
    std::optional<DemandNode> previous;
    bool walked;
  };

  struct InstanceCounts {
    std::size_t enums = 0;
    std::size_t symbols = 0;
    std::size_t classes = 0;
    std::size_t functions = 0;
    std::size_t nativeCallbacks = 0;
    std::size_t threadTasks = 0;
    std::size_t constructors = 0;
    std::size_t destructors = 0;
    std::size_t lambdas = 0;

    friend bool operator==(const InstanceCounts &,
                           const InstanceCounts &) = default;
  };

  void mergeDemands() {
    auto &edges = output.demands->edges;
    std::ranges::sort(edges, {}, [](const HirDemandTrace::Edge &edge) {
      return std::tie(edge.phase, edge.from, edge.to);
    });
    const auto repeated = std::ranges::unique(edges);
    edges.erase(repeated.begin(), repeated.end());
  }

  // Only distinct demands count against the limit. Merging whenever the rows
  // have doubled keeps the trace within twice its final size.
  bool demandRowAvailable() {
    auto &trace = *output.demands;
    if (trace.edges.size() >= demandMergeSize ||
        trace.roots.size() + trace.edges.size() >= demandRowLimit) {
      mergeDemands();
      demandMergeSize =
          std::max(minimumDemandMergeSize, 2 * trace.edges.size());
      if (trace.roots.size() + trace.edges.size() >= demandRowLimit) {
        dropLargeDemands();
        return false;
      }
    }
    return true;
  }

  void dropLargeDemands() {
    output.demands.reset();
    output.demandsTooLarge = true;
  }

  std::size_t demand(DemandKind kind, std::size_t id) {
    if (output.demands && id != 0 && !walksArguments) {
      if (!demandParent)
        output.demands.reset();
      else if (demandRowAvailable())
        output.demands->edges.push_back(
            {*demandParent, {kind, id}, demandPhase});
    }
    return id;
  }

  // The instances that a type names, among the first `counts` ones.
  void demandType(const SemanticType &type, const InstanceCounts &counts) {
    if (type.kind == SemanticType::Class) {
      const auto concrete = baseModel->resolveExactClassSpecialization(type);
      if (const auto id = instanceIndex.findClass(
              concrete.classId, concrete.arguments, concrete.valueArguments);
          id && *id <= counts.classes)
        (void)demand(DemandKind::Class, *id);
    } else if (type.kind == SemanticType::Enum) {
      const auto &enums = output.program.enums;
      const auto it = std::ranges::find(enums, type, &HirEnum::type);
      if (const auto id = static_cast<std::size_t>(it - enums.begin()) + 1;
          it != enums.end() && id <= counts.enums)
        (void)demand(DemandKind::Enum, id);
    }
    for (const auto &argument : type.arguments)
      demandType(argument, counts);
  }

  // What each instance's signature names. Naming a type does not instantiate
  // it, so look when discovery is over: during it, the answer would depend on
  // which instance came first, and an edit's would differ from its producer's.
  void demandSignatures(const InstanceCounts &reachable) {
    const auto all = instanceCounts();
    const auto visit = [&](DemandKind kind, const auto &rows, std::size_t live,
                           const auto &types) {
      for (std::size_t i = 0; output.demands && i < rows.size(); ++i) {
        demandPhase = i < live ? HirDemandTrace::Phase::Executable
                               : HirDemandTrace::Phase::Diagnostic;
        const DemandScope scope(*this, kind, i + 1);
        types(rows[i], [&](const auto &named) {
          for (const auto &type : named)
            demandType(type, i < live ? reachable : all);
        });
      }
    };
    const auto &program = output.program;
    visit(
        DemandKind::Class, program.classes, reachable.classes,
        [](const auto &row, const auto &demand) { demand(row.typeArguments); });
    visit(DemandKind::Function, program.functions, reachable.functions,
          [](const auto &row, const auto &demand) {
            demand(std::span(&row.returnType, 1));
            demand(row.parameterTypes);
            demand(row.typeArguments);
          });
    visit(DemandKind::Constructor, program.constructors, reachable.constructors,
          [](const auto &row, const auto &demand) {
            demand(row.parameterTypes);
            demand(row.typeArguments);
          });
  }

  // A generated declaration has no extent. Its name token then locates it,
  // such as the keyword of an embedded file.
  [[nodiscard]] static std::optional<SourceSpan>
  demandSource(const StmtPtr &statement) {
    if (!statement)
      return std::nullopt;
    if (statement->extent() && !statement->extent()->source.empty())
      return statement->extent();
    const auto at = [](const Token &name) -> std::optional<SourceSpan> {
      if (name.source.text().empty())
        return std::nullopt;
      return SourceSpan{.source = name.source.text(),
                        .start = name.position,
                        .end = name.position +
                               std::max<std::size_t>(1, name.lexeme.size()),
                        .line = name.line};
    };
    if (const auto *variable = stmtAs<VariableDecl>(statement.get()))
      return at(variable->name());
    if (const auto *function = stmtAs<FunctionDecl>(statement.get()))
      return at(function->name());
    if (const auto *type = stmtAs<ClassDecl>(statement.get()))
      return at(type->name());
    if (const auto *type = stmtAs<EnumDecl>(statement.get()))
      return at(type->name());
    return std::nullopt;
  }

  // Each declaration is a root of its own, whatever it is a member of, so that
  // an edit can take one away without knowing what the others demand.
  void seedDemandDeclaration(
      const StmtPtr &statement,
      const std::optional<SourceSpan> &around = std::nullopt) {
    if (!output.demands || demandParent) {
      seedDeclaration(statement, std::nullopt);
      return;
    }
    // A generated member without a place belongs to what surrounds it.
    auto source = demandSource(statement);
    if (!source)
      source = around;
    const auto members = [&](const StmtList &declarations) {
      for (const StmtPtr &member : declarations)
        seedDemandDeclaration(member, source);
    };
    if (const auto *conditional = stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target))
        members(*branch);
      return;
    }
    if (const auto *space = stmtAs<NamespaceDecl>(statement.get()))
      return members(space->declarations());
    if (const auto *externC = stmtAs<ExternCDecl>(statement.get()))
      return members(externC->declarations());
    if (!source) {
      output.demands.reset();
      seedDeclaration(statement, std::nullopt);
      return;
    }
    if (const auto *owner = stmtAs<ClassDecl>(statement.get())) {
      {
        const DemandScope root(*this, DemandRoot::Kind::Declaration, source);
        seedClass(*owner);
      }
      return members(owner->members());
    }
    const DemandScope root(*this, DemandRoot::Kind::Declaration, source);
    seedDeclaration(statement, std::nullopt);
  }

  void
  initializeConstant(const SemanticModel &semantics,
                     SemanticInstanceProvider &provider,
                     const std::vector<FunctionId> &completedFunctions,
                     const std::vector<ConstructorId> &completedConstructors) {
    // A constant is evaluated, never debugged, and often in the middle of a
    // body whose facts are still being collected. So this request neither
    // carries the model's debug facts nor looks at them.
    initialize(semantics, provider, SourceDebugProfile::None);
    constantFunctions = completedFunctions;
    constantConstructors = completedConstructors;
    constantClosure = true;
    // Preserve source and declaration-proof identity without claiming completed
    // whole-program semantic analysis. The absent active-statement inventory
    // still prevents this partial closure from passing whole-program sealing.
    output.program.semanticAnalysisSeal = {
        .programSnapshot = semantics.analysisSeal().programSnapshot,
        .target = target,
        .sourceGraph = semantics.analysisSeal().sourceGraph};
  }

  HirLoweringResult finishConstant() {
    ensurePlaceDomain(output.program.moduleBody);
    processPendingInstances();
    auto &storage = output.program.programInitialization;
    if (!storage.steps.empty()) {
      std::stable_sort(storage.steps.begin(), storage.steps.end(),
                       [](const auto &left, const auto &right) {
                         return left.sourceUnit < right.sourceUnit;
                       });
      std::unordered_set<HirBindingId> bindings;
      for (std::size_t index = 0; index < storage.steps.size(); ++index) {
        auto &step = storage.steps[index];
        step.id = index + 1;
        if (step.sourceUnit != 0 &&
            (storage.unitOrder.empty() ||
             storage.unitOrder.back() != step.sourceUnit))
          storage.unitOrder.push_back(step.sourceUnit);
        bindings.insert(step.binding);
      }
      finalizeLifetimes(output.program.moduleBody, *baseModel, bindings);
      finishInitializerSourceDebug(output.program.moduleBody);
    }
    finishSourceDebugInventory();
    nameTypeIdentities();
    output.program.valid_ =
        output.requiredSemanticBodies.empty() &&
        !hasErrorDiagnostics(output.diagnostics) && lifecycleValid &&
        (constantSignatures || output.program.lambdas.empty());
    // Without the lifetime check of the whole program, a constant has no lambda
    // bodies. Name the first one the closure reached, so a context that cannot
    // fall back says why.
    for (const HirLambda &lambda : output.program.lambdas)
      if (lambda.source != nullptr && !constantSignatures) {
        output.constantRejection = HirLoweringResult::ConstantRejection{
            lambda.source->bracket(),
            "Compile-time evaluation does not support lambda expressions in "
            "the functions it executes."};
        break;
      }
    return std::move(output);
  }

  // A function closure can reach globals and class statics through callees.
  // Keep their exact bindings, initializer effects and cleanup plans together.
  void prepareModuleStorage(bool includeHostedEntry) {
    output.program.foreignStorage_ = baseModel->foreignStorageDeclarations();
    for (const auto &storage : output.program.foreignStorage_)
      seedConcreteDeclarationType(storage.type);
    lowerEmbeddingPlan();
    lowerProgramInitializationPlan();
    lowerThreadLocalInitializationPlan();
    if (includeHostedEntry)
      lowerHostedProgramEntryPlan();
    std::unordered_set<HirBindingId> programStorageBindings;
    for (const auto &step : output.program.programInitialization.steps)
      programStorageBindings.insert(step.binding);
    finalizeLifetimes(output.program.moduleBody, *baseModel,
                      programStorageBindings);
    ensurePlaceDomain(output.program.moduleBody);
  }

  void initialize(const SemanticModel &semantics,
                  SemanticInstanceProvider &provider,
                  SourceDebugProfile sourceDebug) {
    instanceProvider = &provider;
    maximumDiscoveredInstances = provider.genericInstanceLimit();
    packageKeys.reset();
    packageRoots.reset();
    baseModel = &semantics;
    editedDeclaration = nullptr;
    replacementBody = nullptr;
    output = {};
    demandPhase = HirDemandTrace::Phase::Executable;
    demandParent.reset();
    demandMergeSize = minimumDemandMergeSize;
    demandRoots.clear();
    incompleteDemands = false;
    output.program.nativeObjectLayout_ = semantics.requiresNativeObjectLayout();
    output.program.executionProfile_ = target.executionProfile;
    output.program.sourceDebugProfile_ = sourceDebug;
    output.program.programKind_ = baseModel->programKind();
    output.program.semanticAnalysisSeal = baseModel->analysisSeal();
    asksTypeIdentity = false;
    constantClosure = false;
    proceduralClosure = false;
    constantExpression = nullptr;
    constantExpressionFunction = 0;
    constantFunctions.clear();
    constantConstructors.clear();
    constantUnavailableFunctions.clear();
    constantUnavailableConstructors.clear();
    instanceIndex = HirInstanceIndex();
    nextValueId = 1;
    nextBindingId = 1;
    nextStatementId = 1;
    placeSnapshotId = baseModel->placeSnapshot();
    nextPlaceBodyId = 1;
    lifecycleValid = sourceDebug != semantics.sourceDebugProfile() ||
                     semantics.verifySourceDebug().empty();
    processedClasses = 0;
    processedFunctions = 0;
    scannedVirtualContractFunctions = 0;
    processedConstructors = 0;
    processedDestructors = 0;
    discoveryDepth = 0;
    discoverySite.reset();
    discoveryOrigin = {};
    discoveryLimitReached = false;
    discoveredGenericInstances = 0;
    classDiscoveryDepths.clear();
    functionDiscoveryDepths.clear();
    constructorDiscoveryDepths.clear();
    destructorDiscoveryDepths.clear();
    lambdaTargets.clear();
    programLambdaTargets.clear();
    loweredProgramStorage.clear();
    functionAnalyses.clear();
    constructorAnalyses.clear();
    functionDefaultAnalyses.clear();
    constructorDefaultAnalyses.clear();
    retainedSourceStatements.clear();
    activeDefaultArguments.clear();
    conditionalOperands = 0;
    activeDefaultSourceLocation.reset();
    currentSourceFunctionName.clear();
    collectionResults.clear();
  }
  struct LoweredProgramStorage {
    HirBindingId binding = 0;
    std::optional<HirValueId> initializer;
    HirStatementId statement = 0;
  };

  // These are compilation resource bounds, not a termination proof or a
  // semantic restriction on exact recursive calls. Existing canonical
  // instances never consume another step in the discovery chain.
  static constexpr std::size_t maximumDiscoveryDepth =
      GenericInstantiationLimits::maximumDepth;
  std::size_t maximumDiscoveredInstances = 0;

  // The first request distinguishes callers of a generic wrapper. A library
  // assertion can also identify the application call that crossed into it.
  struct RequestOrigin {
    std::optional<SourceSpan> first;
    std::optional<SourceSpan> libraryCall;
  };

  struct InstanceDiscovery {
    std::size_t depth;
    RequestOrigin origin;
  };

  [[nodiscard]] InstanceDiscovery
  nextDiscovery(const std::optional<SourceSpan> &site,
                const Token &declaration) const {
    RequestOrigin origin = discoveryOrigin;
    if (!origin.first)
      origin.first = site;
    if (site && !trustedSources.contains(site->source) &&
        trustedSources.contains(declaration.source.text()))
      origin.libraryCall = site;
    return {discoveryDepth + 1, std::move(origin)};
  }

  struct DiscoveryScope {
    DiscoveryScope(std::size_t &depth, std::optional<SourceSpan> &site,
                   RequestOrigin &origin, const InstanceDiscovery &next,
                   std::optional<SourceSpan> nextSite)
        : depth(depth), site(site), origin(origin), previous(depth),
          previousSite(site), previousOrigin(origin) {
      depth = next.depth;
      site = std::move(nextSite);
      origin = next.origin;
    }
    ~DiscoveryScope() {
      depth = previous;
      site = std::move(previousSite);
      origin = std::move(previousOrigin);
    }
    std::size_t &depth;
    std::optional<SourceSpan> &site;
    RequestOrigin &origin;
    std::size_t previous;
    std::optional<SourceSpan> previousSite;
    RequestOrigin previousOrigin;
  };

  [[nodiscard]] bool admitInstance(const Token &declaration,
                                   const std::optional<SourceSpan> &site,
                                   bool generic) {
    if (discoveryLimitReached ||
        errorLimitReached(output.diagnostics, errorLimit)) {
      return false;
    }
    if (discoveryDepth < maximumDiscoveryDepth &&
        (!generic || discoveredGenericInstances < maximumDiscoveredInstances)) {
      return true;
    }
    const bool depthLimit = discoveryDepth >= maximumDiscoveryDepth;
    const std::string limit = std::to_string(
        depthLimit ? maximumDiscoveryDepth : maximumDiscoveredInstances);
    auto diagnostic = makeDiagnostic(
        DiagnosticId::GenericInstantiationLimit,
        site.value_or(discoverySite.value_or(tokenSpan(declaration))),
        {depthLimit ? "discovery-depth" : "distinct-instance", limit});
    diagnostic.related.push_back(
        {tokenSpan(declaration),
         "Declaration requiring this concrete instance."});
    if (!depthLimit)
      diagnostic.hints.push_back(
          compileLimitHint(compileLimitInfo(&CompileLimits::genericInstances),
                           maximumDiscoveredInstances));
    diagnostic.hints.emplace_back(
        "Ensure type/value-changing generic recursion terminates through a "
        "selected compile-time branch or exact specialization; runtime "
        "conditions do not limit instantiation.");
    output.diagnostics.push_back(std::move(diagnostic));
    discoveryLimitReached = true;
    lifecycleValid = false;
    return false;
  }

  [[nodiscard]] SemanticType
  substitute(const SemanticType &type,
             const GenericSubstitution &substitution) const {
    return substituteSemanticType(type, substitution, baseModel);
  }

  [[nodiscard]] static std::vector<const Expr *>
  omittedDefaultArguments(std::span<const Parameter> parameters,
                          std::size_t suppliedArguments) {
    std::vector<const Expr *> result;
    for (std::size_t index = suppliedArguments; index < parameters.size();
         ++index) {
      if (!parameters[index].defaultArgument ||
          !parameters[index].defaultArgument->expression) {
        return {};
      }
      result.push_back(parameters[index].defaultArgument->expression.get());
    }
    return result;
  }

  [[nodiscard]] GenericSubstitution
  classSubstitution(const ClassTypeInfo &declaration,
                    const std::vector<SemanticType> &typeArguments,
                    const std::vector<CompileTimeValue> &valueArguments) const {
    GenericSubstitution result;
    std::size_t typeIndex = 0;
    std::size_t valueIndex = 0;
    for (const GenericParameterInfo &parameter :
         declaration.genericParameters) {
      if (!parameter.typeArgumentPath.empty()) {
        if (auto type = projectGenericTypeArgument(
                typeArguments, parameter.typeArgumentPath, parameter.id,
                parameter.pack)) {
          result.types.emplace(parameter.id, std::move(*type));
        }
      } else if (parameter.pack) {
        std::vector<SemanticType> elements(
            typeArguments.begin() + static_cast<std::ptrdiff_t>(typeIndex),
            typeArguments.end());
        result.types.emplace(
            parameter.id,
            SemanticType::concreteTypePack(parameter.id, std::move(elements)));
        typeIndex = typeArguments.size();
      } else if (parameter.value) {
        if (valueIndex < valueArguments.size()) {
          result.values.emplace(parameter.id, valueArguments[valueIndex++]);
        }
      } else if (typeIndex < typeArguments.size()) {
        result.types.emplace(parameter.id, typeArguments[typeIndex++]);
      }
    }
    return result;
  }

  [[nodiscard]] std::optional<HirClassInstanceId>
  enqueueClass(const SemanticType &type,
               std::optional<SourceSpan> site = std::nullopt) {
    const SemanticType resolvedType =
        baseModel == nullptr ? type
                             : baseModel->resolveExactClassSpecialization(type);
    // An existing instance discovered its arguments when it was created, and
    // admission is monotone, so revisiting them can only propagate a first
    // instantiation site. Re-walking them on every hit made each lookup of a
    // nested generic proportional to its whole argument tree.
    if (resolvedType.kind == SemanticType::Class && resolvedType.classId != 0) {
      if (const std::optional<std::size_t> existing = instanceIndex.findClass(
              resolvedType.classId, resolvedType.arguments,
              resolvedType.valueArguments);
          existing &&
          (!site || output.program.classes[*existing - 1].instantiationSite)) {
        return demand(DemandKind::Class, *existing);
      }
    }
    // A class demands its own arguments; see `demandSignatures`. Which user of
    // it came first says nothing about the program.
    const bool walked = std::exchange(
        walksArguments,
        walksArguments || (resolvedType.kind == SemanticType::Class &&
                           resolvedType.classId != 0));
    for (const SemanticType &argument : resolvedType.arguments) {
      if (constantClosure && resolvedType.kind == SemanticType::Class) {
        // A type argument identifies an instantiation; it is not an object
        // executed by that instantiation. Metadata and user-defined type tags
        // may name runtime-only types without constructing them. Actual fields,
        // signatures and operations discover their own required layouts below.
        // Keep exact enum identities even when no class layout is required.
        (void)seedEnumIdentities(argument);
      } else {
        (void)enqueueClass(argument, site);
      }
    }
    walksArguments = walked;
    if (resolvedType.kind == SemanticType::Enum) {
      enqueueEnum(resolvedType);
      return std::nullopt;
    }
    if (resolvedType.kind != SemanticType::Class || resolvedType.classId == 0) {
      return std::nullopt;
    }
    if (const std::optional<std::size_t> existing = instanceIndex.findClass(
            resolvedType.classId, resolvedType.arguments,
            resolvedType.valueArguments)) {
      HirClassInstance &instance = output.program.classes[*existing - 1];
      if (!instance.instantiationSite && site) {
        classDiscoveryDepths[*existing - 1].origin =
            nextDiscovery(site, instance.source->name()).origin;
        instance.instantiationSite = std::move(site);
      }
      return demand(DemandKind::Class, *existing);
    }
    const ClassTypeInfo *declaration =
        baseModel->findClassType(resolvedType.classId);
    if (declaration == nullptr || declaration->declaration == nullptr) {
      return std::nullopt;
    }
    // Syntax capabilities are request-local compile-time values, not dormant
    // runtime layouts. Full declaration discovery must not publish them merely
    // because an imported library exports a procedural macro.
    if (!lowersSyntax() && baseModel->containsProceduralSyntax(resolvedType))
      return std::nullopt;
    // These trusted declarations establish primitive identities in semantics;
    // they have no nominal class representation or executable lifecycle.
    if (declaration->compilerCapability ==
        CompilerCapabilityTypeKind::NativeCScalar) {
      return std::nullopt;
    }
    const bool generic = !declaration->genericParameters.empty();
    if (!admitInstance(declaration->declaration->name(), site, generic)) {
      return std::nullopt;
    }
    const ClassLifecycleInfo *lifecycle =
        baseModel->findClassLifecycle(*declaration->declaration);
    const bool lifecycleBoundBorrowCarrier =
        instanceProvider->lifecycleBoundBorrowCarrierFor(resolvedType);
    // Lifecycle-bearing structural values may execute transiently. The
    // constant executor checks their concrete operations and cleanup recipes;
    // staging never turns arbitrary runtime capabilities into constant ones.
    // Checked erasure needs the opaque type's identity to verify its loans.
    const bool capability =
        declaration->compilerCapability != CompilerCapabilityTypeKind::None &&
        declaration->compilerCapability !=
            CompilerCapabilityTypeKind::ErasedObject;
    // Where the lifetime check judges the whole program, the constant can name
    // every class, and the executor refuses the objects that it meets.
    if (constantClosure && !constantSignatures &&
        (declaration->kind == ClassKind::Union || declaration->polymorphic ||
         !declaration->bases.empty() || lifecycleBoundBorrowCarrier ||
         capability)) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const HirClassInstanceId id = output.program.classes.size() + 1;
    const GenericSubstitution capabilitySubstitution = classSubstitution(
        *declaration, resolvedType.arguments, resolvedType.valueArguments);
    const auto concreteCondition =
        [&](const std::optional<CapabilityCondition> &condition)
        -> std::optional<CapabilityCondition> {
      if (!condition)
        return std::nullopt;
      auto concrete = *condition;
      for (auto &node : concrete.nodes)
        if (node.kind == CapabilityConditionNode::Kind::Transfer ||
            node.kind == CapabilityConditionNode::Kind::Share)
          node.type = substitute(node.type, capabilitySubstitution);
      return concrete;
    };
    SemanticTypeTraits instanceTraits =
        instanceProvider->traitsFor(resolvedType);
    if (declaration->compilerCapability ==
        CompilerCapabilityTypeKind::OptionalStorage) {
      instanceTraits.copyable = false;
      instanceTraits.copyAssignable = false;
      instanceTraits.moveAssignable = false;
    }
    const auto concreteSpecialMember = [](SpecialMemberStatus status,
                                          bool available) {
      return status == SpecialMemberStatus::Generated && !available
                 ? SpecialMemberStatus::Deleted
                 : status;
    };
    output.program.classes.push_back(
        {.id = id,
         .sourceUnit = declaration->sourceUnit,
         .declaration = resolvedType.classId,
         .source = declaration->declaration,
         .typeArguments = resolvedType.arguments,
         .valueArguments = resolvedType.valueArguments,
         .instantiationSite = std::move(site),
         .type = resolvedType,
         .traits = instanceTraits,
         .compilerCapability = declaration->compilerCapability,
         .syntaxKind = declaration->syntaxKind,
         .lifecycleBoundBorrowCarrier = lifecycleBoundBorrowCarrier,
         .mutexGuardBorrowCarrier = declaration->mutexGuardBorrowCarrier,
         .unobservedDrop = declaration->unobservedDrop,
         .transferPolicy = declaration->transferPolicy,
         .sharePolicy = declaration->sharePolicy,
         .transferCondition = concreteCondition(declaration->transferCondition),
         .shareCondition = concreteCondition(declaration->shareCondition),
         .kind = declaration->kind,
         .abstract = declaration->abstract,
         .polymorphic = declaration->polymorphic,
         .cAbiRecord = declaration->cAbiRecord,
         .cOpaqueHandle = declaration->cOpaqueHandle,
         .cAbiLayout = declaration->cAbiLayout,
         .unionLayout = declaration->unionLayout,
         .defaultConstructor = lifecycle == nullptr
                                   ? SpecialMemberStatus::Deleted
                                   : lifecycle->defaultConstructor,
         .generatedDefaultRequiresSchedule =
             lifecycle != nullptr && lifecycle->generatedDefaultInitializers,
         .copyConstructor =
             lifecycle == nullptr
                 ? SpecialMemberStatus::Deleted
                 : concreteSpecialMember(lifecycle->copyConstructor,
                                         instanceTraits.copyable),
         .moveConstructor =
             lifecycle == nullptr
                 ? SpecialMemberStatus::Deleted
                 : concreteSpecialMember(lifecycle->moveConstructor,
                                         instanceTraits.movable),
         .copyAssignment =
             lifecycle == nullptr
                 ? SpecialMemberStatus::Deleted
                 : concreteSpecialMember(lifecycle->copyAssignment,
                                         instanceTraits.copyAssignable),
         .moveAssignment =
             lifecycle == nullptr
                 ? SpecialMemberStatus::Deleted
                 : concreteSpecialMember(lifecycle->moveAssignment,
                                         instanceTraits.moveAssignable),
         .destructorStatus = lifecycle == nullptr ? SpecialMemberStatus::Deleted
                                                  : lifecycle->destructor,
         .requiresActiveDropState =
             lifecycle != nullptr && lifecycle->requiresActiveDropState,
         .inactiveDropPointerField =
             lifecycle ? lifecycle->inactiveDropPointerField : std::nullopt,
         .requiresActiveCleanup =
             instanceProvider->requiresActiveCleanupFor(resolvedType)});
    instanceIndex.recordClass(resolvedType.classId, resolvedType.arguments,
                              resolvedType.valueArguments, id);
    classDiscoveryDepths.push_back(
        nextDiscovery(output.program.classes.back().instantiationSite,
                      declaration->declaration->name()));
    discoveredGenericInstances += generic;
    if (declaration->enclosingClass != 0) {
      // Keep the lexical declaration shell even when only its child is used.
      // No outer object is constructed or captured. Register this instance
      // before following the parent, whose fields can refer back to the child.
      const DemandScope demandScope(*this, DemandKind::Class, id);
      (void)enqueueClass(SemanticType::classType(declaration->enclosingClass));
    }
    return demand(DemandKind::Class, id);
  }

  [[nodiscard]] HirFunctionInstanceId
  enqueueFunction(const FunctionInfo &declaration,
                  const std::vector<SemanticType> &classTypeArguments,
                  const std::vector<CompileTimeValue> &classValueArguments,
                  std::vector<SemanticType> functionTypeArguments,
                  std::vector<CompileTimeValue> functionValueArguments,
                  SemanticType returnType,
                  std::vector<SemanticType> parameterTypes,
                  std::optional<SourceSpan> site = std::nullopt) {
    if (declaration.macroExpansion &&
        !(lowersSyntax() && declaration.declaration &&
          declaration.declaration->isProceduralMacro()))
      return 0;
    const auto syntaxType = [&](const SemanticType &type) {
      return baseModel->containsProceduralSyntax(type);
    };
    const auto *ownerInfo =
        declaration.ownerClass
            ? baseModel->findClassType(declaration.ownerClass)
            : nullptr;
    if (!lowersSyntax() &&
        ((ownerInfo && ownerInfo->containsSyntax) ||
         (declaration.declaration &&
          declaration.declaration->isProceduralMacro()) ||
         declaration.proceduralOnly || syntaxIntrinsic(declaration.intrinsic) ||
         syntaxType(returnType) ||
         std::any_of(parameterTypes.begin(), parameterTypes.end(),
                     syntaxType) ||
         std::any_of(classTypeArguments.begin(), classTypeArguments.end(),
                     syntaxType) ||
         std::any_of(functionTypeArguments.begin(), functionTypeArguments.end(),
                     syntaxType) ||
         syntaxType(declaration.returnType) ||
         std::any_of(declaration.parameterTypes.begin(),
                     declaration.parameterTypes.end(), syntaxType)))
      return 0;
    // Constant staging is lazy: a callee outside the completed constexpr
    // closure keeps its exact signature but no body, and the MIR evaluator
    // rejects the request only if execution reaches the call. Its own body is
    // never lowered, so nothing it would call is discovered either.
    const bool constantUnavailable =
        constantClosure &&
        (declaration.declaration == nullptr ||
         (!declaration.declaration->isConstexpr() &&
          !declaration.declaration->isProceduralMacro()) ||
         std::find(constantFunctions.begin(), constantFunctions.end(),
                   declaration.id) == constantFunctions.end());
    // Calls can discover an instance through individual arguments or through
    // one forwarded pack. Virtual members are also seeded from declarations.
    // These paths must publish the same concrete signature; source pack
    // bindings remain grouped in the body for forwarding and cleanup.
    std::vector<SemanticType> concreteParameters;
    for (SemanticType &parameter : parameterTypes) {
      SemanticType::appendExpandedArgument(concreteParameters,
                                           std::move(parameter));
    }
    parameterTypes = std::move(concreteParameters);
    // Free functions ignore class arguments, matching the previous scan.
    const bool freeFunction = declaration.ownerClass == 0;
    const std::vector<SemanticType> noTypeArguments;
    const std::vector<CompileTimeValue> noValueArguments;
    if (const std::optional<std::size_t> existing = instanceIndex.findFunction(
            declaration.id, freeFunction ? noTypeArguments : classTypeArguments,
            freeFunction ? noValueArguments : classValueArguments,
            functionTypeArguments, functionValueArguments)) {
      return demand(DemandKind::Function, *existing);
    }

    std::optional<HirClassInstanceId> owner;
    const Token &declarationToken =
        declaration.declaration != nullptr
            ? (declaration.declaration->operatorName()
                   ? declaration.declaration->operatorName()->symbol
                   : declaration.declaration->name())
            : Token{};
    const std::optional<SourceSpan> classUse =
        site ? site
             : (declarationToken.lexeme.empty()
                    ? std::optional<SourceSpan>{}
                    : std::optional<SourceSpan>{tokenSpan(declarationToken)});
    const ClassTypeInfo *genericOwner =
        declaration.ownerClass == 0
            ? nullptr
            : baseModel->findClassType(declaration.ownerClass);
    const bool generic =
        !declaration.genericParameters.empty() ||
        (genericOwner != nullptr && !genericOwner->genericParameters.empty());
    if (!admitInstance(declarationToken, site, generic)) {
      return 0;
    }
    // The function demands these, not its first caller; see `processFunction`
    // and `demandSignatures`.
    const bool walked = std::exchange(walksArguments, true);
    if (declaration.ownerClass != 0) {
      owner = enqueueClass(SemanticType::classType(declaration.ownerClass,
                                                   classTypeArguments,
                                                   classValueArguments),
                           classUse);
    }
    (void)enqueueClass(returnType, classUse);
    for (const SemanticType &parameter : parameterTypes) {
      (void)enqueueClass(parameter, classUse);
    }
    walksArguments = walked;
    // Discovering signature classes may consume the final inventory entry.
    // Recheck immediately before publication, as well as before expansion.
    if (!admitInstance(declarationToken, site, generic)) {
      return 0;
    }
    const HirFunctionInstanceId id = output.program.functions.size() + 1;
    functionDiscoveryDepths.push_back(nextDiscovery(site, declarationToken));
    discoveredGenericInstances += generic;
    if (freeFunction || owner.has_value()) {
      // An instance whose owner failed to resolve was never matchable by the
      // previous scan; leave it out of the index for exact equivalence.
      instanceIndex.recordFunction(
          declaration.id,
          freeFunction ? std::vector<SemanticType>{} : classTypeArguments,
          freeFunction ? std::vector<CompileTimeValue>{} : classValueArguments,
          functionTypeArguments, functionValueArguments, id);
    }
    if (constantUnavailable)
      constantUnavailableFunctions.push_back(id);
    output.program.functions.push_back(
        {.id = id,
         .sourceUnit = declaration.sourceUnit,
         .declaration = declaration.id,
         .source =
             constantUnavailable ? nullptr : declaration.bodyDeclaration(),
         .owner = owner,
         .typeArguments = std::move(functionTypeArguments),
         .valueArguments = std::move(functionValueArguments),
         .returnType = std::move(returnType),
         .parameterTypes = std::move(parameterTypes),
         .publishedTextFields = declaration.publishedTextFields,
         .declaredStores = declaration.declaredStores,
         .storedOnlyResultParameters = declaration.storedOnlyResultParameters,
         .referenceResultSuppliers = declaration.referenceResultSuppliers,
         .dependentTextReturn = declaration.dependentTextReturn,
         .entryKind = declaration.entryKind,
         .returnBorrowOrigin = declaration.returnBorrowOrigin,
         .explicitReturnBorrowOrigin = declaration.explicitReturnBorrowOrigin,
         .returnBorrowParameter = declaration.returnBorrowParameter,
         .returnBorrowAccess = declaration.returnBorrowAccess,
         .returnBorrowParameters = declaration.returnBorrowParameters,
         .returnBorrowFields = declaration.returnBorrowFields,
         .completeReturnBorrow = declaration.completeReturnBorrow,
         .returnBorrowPlace = declaration.returnBorrowPlace,
         .restoresReferenceResult = declaration.restoresReferenceResult,
         .restoredBorrowFields = declaration.restoredBorrowFields,
         .ownedPointeeProjection = declaration.ownedPointeeProjection,
         .instantiationSite = std::move(site),
         .staticMember = declaration.staticMember,
         .receiverMutability =
             declaration.declaration
                 ? declaration.declaration->receiverMutability()
                 : ReceiverMutability::ReadOnly,
         .overloadedOperator =
             declaration.declaration && declaration.declaration->operatorName()
                 ? std::optional{declaration.declaration->operatorName()->kind}
                 : std::nullopt,
         .internalLinkage = declaration.internalLinkage,
         .constexprFunction = declaration.constexprFunction,
         .proceduralFunction = declaration.declaration &&
                               declaration.declaration->isProceduralMacro(),
         .requiresUnsafe = declaration.requiresUnsafe,
         .neverReturns = declaration.neverReturns,
         .tracksCaller = declaration.tracksCaller,
         .codegenAttributes = declaration.codegenAttributes,
         .cThreadOperation = declaration.cThreadOperation,
         .threadConfinedCallback = declaration.threadConfinedCallback,
         .unborrowedParameters =
             declaration.declaration
                 ? declaration.declaration->unborrowedParameters()
                 : std::vector<std::size_t>{},
         .processMemoryOperation = declaration.processMemoryOperation,
         .linkage = declaration.linkage,
         .externalSymbol = declaration.externalSymbol,
         .cArrayCountParameter = declaration.cArrayCountParameter,
         .virtualMethod = declaration.virtualMethod,
         .pureVirtual = declaration.pureVirtual,
         .overrideMethod = declaration.overrideMethod,
         .virtualRoots = declaration.virtualRoots});
    if (declaration.isAsync) {
      HirFunctionInstance &instance = output.program.functions[id - 1];
      instance.async = true;
      if (instance.returnType.kind == SemanticType::Class &&
          instance.returnType.arguments.size() == 1)
        instance.asyncResultType = instance.returnType.arguments.front();
      else
        lifecycleValid = false;
      // Whichever caller is lowered first asks for this function, but the
      // function itself needs these.
      const DemandScope demand(*this, DemandKind::Function, id);
      const auto completion = asyncCompletionTarget();
      output.program.functions[id - 1].asyncCompletionTarget = completion;
    }
    if (declaration.entryKind == ProgramEntryKind::OwnedArguments) {
      const DemandScope demand(*this, DemandKind::Function, id);
      const FunctionInfo *append =
          baseModel->findFunction(declaration.entryArgumentAppendFunction);
      const HirFunctionInstance &entry = output.program.functions[id - 1];
      if (append != nullptr && entry.parameterTypes.size() == 2 &&
          entry.parameterTypes[1].kind == SemanticType::Class &&
          entry.parameterTypes[1].arguments.size() == 1) {
        const SemanticType argumentsType = entry.parameterTypes[1];
        const SemanticType argumentType = argumentsType.arguments.front();
        const HirFunctionInstanceId appendTarget = enqueueFunction(
            *append, argumentsType.arguments, argumentsType.valueArguments, {},
            {}, SemanticType::Void, {argumentType});
        output.program.functions[id - 1].entryArgumentAppendTarget =
            appendTarget;
      }
    }
    seedInstanceSignatureClasses(
        output.program.functions[id - 1].typeArguments,
        output.program.functions[id - 1].returnType,
        output.program.functions[id - 1].parameterTypes);
    return demand(DemandKind::Function, id);
  }

  [[nodiscard]] HirNativeCallbackAdapterId
  enqueueNativeCallback(const NativeFunctionConversionInfo &conversion) {
    if (!conversion.type.hasNativeFunctionShape()) {
      lifecycleValid = false;
      return 0;
    }
    const FunctionInfo *target = baseModel->findFunction(conversion.function);
    const SemanticType *returnType = conversion.type.nativeFunctionReturnType();
    const std::span<const SemanticType> parameters =
        conversion.type.nativeFunctionParameterTypes();
    if (target == nullptr || target->declaration != conversion.declaration ||
        target->ownerClass != 0 || target->linkage != LanguageLinkage::Gti ||
        !target->genericParameters.empty() || target->parameterPack ||
        returnType == nullptr || target->returnType != *returnType ||
        target->parameterTypes.size() != parameters.size() ||
        !std::equal(target->parameterTypes.begin(),
                    target->parameterTypes.end(), parameters.begin())) {
      lifecycleValid = false;
      return 0;
    }
    const HirFunctionInstanceId function = enqueueFunction(
        *target, {}, {}, {}, {}, *returnType,
        std::vector<SemanticType>(parameters.begin(), parameters.end()));
    if (function == 0) {
      lifecycleValid = false;
      return 0;
    }
    const auto existing = std::find_if(
        output.program.nativeCallbacks.begin(),
        output.program.nativeCallbacks.end(),
        [&](const HirNativeCallbackAdapter &adapter) {
          return adapter.target == function && adapter.type == conversion.type;
        });
    if (existing != output.program.nativeCallbacks.end()) {
      return existing->id;
    }
    const HirNativeCallbackAdapterId id =
        output.program.nativeCallbacks.size() + 1;
    output.program.nativeCallbacks.push_back(
        {.id = id,
         .target = function,
         .type = conversion.type,
         .cThreadCallback = conversion.cThreadCallback});
    return id;
  }

  [[nodiscard]] HirConstructorInstanceId
  enqueueConstructor(const ResolvedConstructionInfo &construction,
                     std::optional<SourceSpan> site = std::nullopt) {
    const auto *declaration =
        construction.declaration == nullptr
            ? nullptr
            : baseModel->findConstructor(*construction.declaration);
    const bool constant =
        declaration != nullptr && declaration->constexprConstructor;
    // A defaulted copy or move constructor has no body to complete; its
    // generated member-wise transfer stages with its class.
    const bool defaulted = construction.declaration != nullptr &&
                           construction.declaration->specifier() &&
                           construction.declaration->specifier()->kind ==
                               SpecialMemberSpecifierKind::Defaulted &&
                           construction.declaration->parameters().size() == 1;
    // A selected implicit copy or move is a structural transfer. It has no
    // source body to stage. Declared constructors still require completion.
    const bool implicitTransfer =
        construction.kind != ConstructorKind::Ordinary &&
        construction.declaration == nullptr && construction.constructor == 0;
    // Designated construction selects a generated constructor that only stores
    // its inputs. No source body has to complete before it can run.
    const bool designated = !construction.designatedArguments.empty();
    // As for a function: the evaluator stops where such a constructor is
    // reached, and its body is never lowered.
    const bool signatureOnly =
        constantClosure && constantSignatures && !constant && !defaulted &&
        !designated && !construction.generatedDefault &&
        construction.kind == ConstructorKind::Ordinary &&
        construction.declaration != nullptr && construction.constructor != 0;
    if (constantClosure && !signatureOnly && !implicitTransfer &&
        !construction.generatedDefault &&
        (!constant ||
         (!defaulted && !designated &&
          std::find(constantConstructors.begin(), constantConstructors.end(),
                    construction.constructor) == constantConstructors.end()))) {
      lifecycleValid = false;
      return 0;
    }
    const std::optional<HirClassInstanceId> owner =
        enqueueClass(construction.constructedType, site);
    const ClassTypeInfo *ownerType =
        owner ? baseModel->findClassType(construction.constructedType.classId)
              : nullptr;
    const ClassLifecycleInfo *ownerLifecycle =
        ownerType != nullptr && ownerType->declaration != nullptr
            ? baseModel->findClassLifecycle(*ownerType->declaration)
            : nullptr;
    const bool generatedBody = construction.generatedDefault &&
                               ownerLifecycle != nullptr &&
                               ownerLifecycle->generatedDefaultInitializers;
    if (!owner || construction.kind != ConstructorKind::Ordinary ||
        (!generatedBody && (construction.generatedDefault ||
                            construction.declaration == nullptr ||
                            construction.constructor == 0))) {
      return 0;
    }
    const ConstructorId identity = generatedBody ? 0 : construction.constructor;
    // A dependent text publication is a call-site fact; it never forms the
    // constructor's own borrow summary.
    const bool summary = !construction.dependentTextPublication;
    if (const std::optional<std::size_t> existing =
            instanceIndex.findConstructor(identity, *owner,
                                          construction.typeArguments,
                                          construction.valueArguments)) {
      HirConstructorInstance &instance =
          output.program.constructors[*existing - 1];
      if (construction.borrowOrigin != BorrowOriginKind::None && summary) {
        instance.borrowOrigin = construction.borrowOrigin;
        instance.borrowParameter = construction.borrowArgument;
        instance.borrowParameters = construction.borrowArguments;
        instance.borrowAccess = construction.borrowAccess;
      }
      return demand(DemandKind::Constructor, instance.id);
    }
    const HirConstructorInstanceId id = output.program.constructors.size() + 1;
    const Token &declarationToken = construction.declaration == nullptr
                                        ? ownerType->declaration->name()
                                        : construction.declaration->name();
    const bool generic =
        !ownerType->genericParameters.empty() ||
        (declaration != nullptr && !declaration->genericParameters.empty());
    // A generated default is the already-admitted owner's field schedule,
    // not another source instantiation edge. Retain that owner's depth while
    // still counting a distinct generic constructor toward the request budget.
    // Ordinary constructor bodies retain their independent discovery edge.
    const InstanceDiscovery constructorDiscovery =
        generatedBody ? classDiscoveryDepths[*owner - 1]
                      : nextDiscovery(site, declarationToken);
    const bool admitted = [&] {
      DiscoveryScope scope(discoveryDepth, discoverySite, discoveryOrigin,
                           {.depth = constructorDiscovery.depth - 1,
                            .origin = constructorDiscovery.origin},
                           site ? site : discoverySite);
      return admitInstance(declarationToken, site, generic);
    }();
    if (!admitted) {
      return 0;
    }
    constructorDiscoveryDepths.push_back(constructorDiscovery);
    discoveredGenericInstances += generic;
    output.program.constructors.push_back(
        {.codegenAttributes = declaration ? declaration->codegenAttributes
                                          : FunctionCodegenAttributes{},
         .id = id,
         .sourceUnit = output.program.classes[*owner - 1].sourceUnit,
         .declaration = identity,
         .source = generatedBody || signatureOnly ? nullptr
                                                  : construction.declaration,
         .generatedDefault = generatedBody,
         .constexprConstructor = constant,
         .requiresUnsafe =
             declaration != nullptr && declaration->requiresUnsafe,
         .owner = *owner,
         .typeArguments = construction.typeArguments,
         .valueArguments = construction.valueArguments,
         .parameterTypes = construction.parameterTypes,
         .borrowOrigin =
             summary ? construction.borrowOrigin : BorrowOriginKind::None,
         .borrowParameter = summary ? construction.borrowArgument : 0,
         .borrowAccess = construction.borrowAccess,
         .borrowParameters = summary ? construction.borrowArguments
                                     : std::vector<std::size_t>{},
         .declaredStores = declaration != nullptr && !generatedBody
                               ? declaration->declaredStores
                               : std::vector<DeclaredStore>{},
         .instantiationSite = std::move(site)});
    if (signatureOnly)
      constantUnavailableConstructors.emplace(id, construction.declaration);
    instanceIndex.recordConstructor(identity, *owner,
                                    construction.typeArguments,
                                    construction.valueArguments, id);
    seedInstanceSignatureClasses(
        output.program.constructors[id - 1].typeArguments, SemanticType::Void,
        output.program.constructors[id - 1].parameterTypes);
    return demand(DemandKind::Constructor, id);
  }

  [[nodiscard]] std::optional<HirDestructorInstanceId>
  enqueueDestructor(HirClassInstanceId owner) {
    if (owner == 0 || owner > output.program.classes.size()) {
      return std::nullopt;
    }
    const HirClassInstance &classInstance = output.program.classes[owner - 1];
    const ClassTypeInfo *classType =
        baseModel->findClassType(classInstance.declaration);
    const ClassLifecycleInfo *lifecycle =
        classType == nullptr || classType->declaration == nullptr
            ? nullptr
            : baseModel->findClassLifecycle(*classType->declaration);
    if (lifecycle == nullptr || !lifecycle->declaredDestructor ||
        lifecycle->declaredDestructor->declaration == nullptr ||
        lifecycle->destructor != SpecialMemberStatus::Declared ||
        lifecycle->declaredDestructor->declaration->body() == nullptr) {
      return std::nullopt;
    }
    if (const std::optional<std::size_t> existing =
            instanceIndex.findDestructor(owner)) {
      return demand(DemandKind::Destructor, *existing);
    }
    const HirDestructorInstanceId id = output.program.destructors.size() + 1;
    const bool generic = !classType->genericParameters.empty();
    if (!admitInstance(lifecycle->declaredDestructor->declaration->name(),
                       classInstance.instantiationSite, generic)) {
      return std::nullopt;
    }
    destructorDiscoveryDepths.push_back(
        nextDiscovery(classInstance.instantiationSite,
                      lifecycle->declaredDestructor->declaration->name()));
    discoveredGenericInstances += generic;
    output.program.destructors.push_back(
        {.codegenAttributes = lifecycle->declaredDestructor->codegenAttributes,
         .id = id,
         .sourceUnit = classInstance.sourceUnit,
         .source = lifecycle->declaredDestructor->declaration,
         .owner = owner});
    instanceIndex.recordDestructor(owner, id);
    return demand(DemandKind::Destructor, id);
  }

  // Declarations are emitted even when their generic owner has no executable
  // instance. Their nondependent signature components still require concrete
  // representation identities; discovering them must not instantiate a
  // dependent owner or any of its function bodies.
  bool seedConcreteDeclarationType(const SemanticType &type) {
    bool concrete =
        type != SemanticType::Unknown &&
        type.kind != SemanticType::TypeParameter &&
        (type.kind != SemanticType::TypePack || type.concretePack) &&
        type.arrayLengthParameterId == 0;
    for (const CompileTimeValue &value : type.valueArguments) {
      concrete = concrete && value.kind == CompileTimeValue::UInt64;
    }
    for (const SemanticType &argument : type.arguments) {
      // Do not short-circuit discovery of a concrete sibling or nested type.
      const bool argumentConcrete = seedConcreteDeclarationType(argument);
      concrete = concrete && argumentConcrete;
    }
    if (concrete) {
      (void)enqueueClass(type);
    }
    return concrete;
  }

  // An alias or an identity-only type argument needs an exact enum identity,
  // but is not itself a request for a concrete class layout or executable
  // lifecycle. Walk its argument graph without using the representation-bearing
  // class discovery path. An enum's actual alternative fields still discover
  // their required class layouts through enqueueEnum.
  bool seedEnumIdentities(const SemanticType &type) {
    bool concrete =
        type != SemanticType::Unknown &&
        type.kind != SemanticType::TypeParameter &&
        (type.kind != SemanticType::TypePack || type.concretePack) &&
        type.arrayLengthParameterId == 0;
    for (const CompileTimeValue &value : type.valueArguments)
      concrete = concrete && value.kind != CompileTimeValue::Parameter;
    for (const SemanticType &argument : type.arguments) {
      const bool argumentConcrete = seedEnumIdentities(argument);
      concrete = concrete && argumentConcrete;
    }
    if (concrete && type.kind == SemanticType::Enum)
      enqueueEnum(type);
    return concrete;
  }

  void enqueueEnum(const SemanticType &type) {
    const auto existing =
        std::ranges::find(output.program.enums, type, &HirEnum::type);
    if (existing != output.program.enums.end()) {
      (void)demand(DemandKind::Enum,
                   existing - output.program.enums.begin() + 1);
      return;
    }
    std::optional<EnumTypeInfo> info = instanceProvider->enumTypeFor(type);
    // Nongeneric declarations are already concrete semantic descriptors.
    // Lightweight provider clients need no instantiation service for them.
    if (!info) {
      const EnumTypeInfo *declaration = baseModel->findEnumType(type.enumId);
      if (declaration != nullptr && declaration->genericParameters.empty() &&
          type == SemanticType::enumType(declaration->id))
        info = *declaration;
    }
    if (!info) {
      return;
    }
    HirEnum lowered{.declaration = info->id,
                    .type = type,
                    .sourceUnit = info->sourceUnit,
                    .source = info->declaration,
                    .qualifiedName = info->qualifiedName,
                    .underlyingType = info->underlyingType,
                    .traits = instanceProvider->traitsFor(type),
                    .requiresActiveCleanup =
                        instanceProvider->requiresActiveCleanupFor(type),
                    .payload = info->payload};
    lowered.enumerators.reserve(info->enumerators.size());
    for (const EnumeratorInfo &enumerator : info->enumerators) {
      HirEnumerator variant{.source = enumerator.declaration,
                            .value = enumerator.value,
                            .variantIndex = enumerator.variantIndex,
                            .payloadTypes = enumerator.payloadTypes,
                            .payloadSymbols = enumerator.payloadSymbols,
                            .payloadStaticText = enumerator.payloadStaticText};
      for (const SemanticType &payload : enumerator.payloadTypes) {
        variant.payloadRequiresActiveCleanup.push_back(
            instanceProvider->requiresActiveCleanupFor(payload));
      }
      lowered.enumerators.push_back(std::move(variant));
    }
    // Publish the identity before discovering contained types: finite owning
    // recursion may revisit this enum through a concrete class's fields.
    output.program.enums.push_back(std::move(lowered));
    const auto id = output.program.enums.size();
    (void)demand(DemandKind::Enum, id);
    const DemandScope demandScope(*this, DemandKind::Enum, id);
    for (const EnumeratorInfo &enumerator : info->enumerators) {
      for (const SemanticType &payload : enumerator.payloadTypes) {
        (void)enqueueClass(payload);
      }
    }
  }

  [[nodiscard]] InstanceCounts instanceCounts() const {
    const HirProgram &program = output.program;
    return {.enums = program.enums.size(),
            .symbols = program.concreteSymbols.size(),
            .classes = program.classes.size(),
            .functions = program.functions.size(),
            .nativeCallbacks = program.nativeCallbacks.size(),
            .threadTasks = program.threadTasks.size(),
            .constructors = program.constructors.size(),
            .destructors = program.destructors.size(),
            .lambdas = program.lambdas.size()};
  }

  void finishDemands(const InstanceCounts &reachable) {
    demandSignatures(reachable);
    if (!output.demands)
      return;
    mergeDemands();
    auto &trace = *output.demands;
    const auto covers = [&](HirDemandTrace::Phase phase,
                            const InstanceCounts &counts) {
      std::map<DemandNode, std::vector<DemandNode>> adjacency;
      for (const auto &edge : trace.edges)
        if (phase == HirDemandTrace::Phase::Diagnostic || edge.phase == phase)
          adjacency[edge.from].push_back(edge.to);
      std::vector<DemandNode> pending;
      for (std::size_t i = 0; i < trace.roots.size(); ++i)
        if (phase == HirDemandTrace::Phase::Diagnostic ||
            trace.roots[i].phase == phase)
          pending.push_back({DemandKind::Root, i + 1});
      std::set<DemandNode> reached;
      while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        if (!reached.insert(node).second)
          continue;
        const auto edges = adjacency.find(node);
        if (edges != adjacency.end())
          pending.insert(pending.end(), edges->second.begin(),
                         edges->second.end());
      }
      const auto exact = [&](DemandKind kind, std::size_t size) {
        const auto first = reached.lower_bound({kind, 0});
        const auto last = reached.upper_bound(
            {kind, std::numeric_limits<std::size_t>::max()});
        std::size_t expected = 0;
        for (auto node = first; node != last; ++node)
          if (node->id != ++expected)
            return false;
        return expected == size;
      };
      return exact(DemandKind::Class, counts.classes) &&
             exact(DemandKind::Function, counts.functions) &&
             exact(DemandKind::Constructor, counts.constructors) &&
             exact(DemandKind::Destructor, counts.destructors) &&
             exact(DemandKind::Lambda, counts.lambdas) &&
             exact(DemandKind::Enum, counts.enums);
    };
    const auto written = [](const Token &token) {
      return !token.generated && token.expansion == 0 &&
             !token.source.text().empty();
    };
    const auto &program = output.program;
    // A macro can create a lambda whose bracket has no written location.
    // Its body still has an exact owner when this HIR contains one formation
    // in a fully lowered creator, with that creator itself rooted in a
    // written declaration. Demand edges alone are insufficient: a signature
    // can name a lambda type without forming its body.
    struct LambdaCreator {
      std::optional<DemandNode> parent;
      bool ambiguous = false;
      bool demand = false;
    };
    const auto generatedLambda = [](const HirLambda &lambda) {
      return lambda.source && (lambda.source->bracket().generated ||
                               lambda.source->bracket().expansion != 0);
    };
    std::vector<LambdaCreator> lambdaCreators;
    if (std::ranges::any_of(program.lambdas, generatedLambda)) {
      lambdaCreators.resize(program.lambdas.size() + 1);
      const auto formations = [&](const HirBody &body, DemandNode parent) {
        for (const HirValue &value : body.values) {
          if (value.kind != HirValueKind::Lambda || !value.lambdaTarget)
            continue;
          const auto id = *value.lambdaTarget;
          if (id == 0 || id > program.lambdas.size())
            continue;
          auto &creator = lambdaCreators[id];
          if (value.source != program.lambdas[id - 1].source ||
              (creator.parent && *creator.parent != parent)) {
            creator.ambiguous = true;
          } else {
            creator.parent = parent;
          }
        }
      };
      for (const auto &row : program.functions)
        if (!row.bodyOmitted)
          formations(row.body, {DemandKind::Function, row.id});
      for (const auto &row : program.constructors)
        if (!row.bodyOmitted)
          formations(row.body, {DemandKind::Constructor, row.id});
      for (const auto &row : program.destructors)
        if (!row.bodyOmitted)
          formations(row.body, {DemandKind::Destructor, row.id});
      for (const auto &row : program.lambdas)
        formations(row.body, {DemandKind::Lambda, row.id});
      for (const auto &edge : trace.edges)
        if (edge.to.kind == DemandKind::Lambda && edge.to.id > 0 &&
            edge.to.id < lambdaCreators.size()) {
          auto &creator = lambdaCreators[edge.to.id];
          creator.demand |= creator.parent == edge.from;
        }
    }
    enum class OwnerState { Unseen, Checking, Rooted, Unknown };
    std::vector<OwnerState> lambdaOwnerState(lambdaCreators.size());
    const auto rootedLambda = [&](auto &self, std::size_t id) -> bool {
      if (id == 0 || id >= lambdaCreators.size())
        return false;
      auto &state = lambdaOwnerState[id];
      if (state != OwnerState::Unseen)
        return state == OwnerState::Rooted;
      state = OwnerState::Checking; // A cycle has no written root.
      const auto &creator = lambdaCreators[id];
      if (creator.ambiguous || !creator.demand || !creator.parent ||
          !program.lambdas[id - 1].source)
        return false;
      const auto parent = *creator.parent;
      bool rooted = false;
      switch (parent.kind) {
      case DemandKind::Function:
        if (parent.id > 0 && parent.id <= program.functions.size()) {
          const auto &row = program.functions[parent.id - 1];
          rooted = !row.bodyOmitted && row.source && row.source->body() &&
                   written(row.source->name());
        }
        break;
      case DemandKind::Constructor:
        if (parent.id > 0 && parent.id <= program.constructors.size()) {
          const auto &row = program.constructors[parent.id - 1];
          rooted = !row.bodyOmitted &&
                   (sourceOwnedGeneratedConstructor(program, row) ||
                    (row.source && written(row.source->name())));
        }
        break;
      case DemandKind::Destructor:
        if (parent.id > 0 && parent.id <= program.destructors.size()) {
          const auto &row = program.destructors[parent.id - 1];
          rooted =
              !row.bodyOmitted && row.source && written(row.source->name());
        }
        break;
      case DemandKind::Lambda:
        rooted = self(self, parent.id);
        break;
      default:
        break;
      }
      state = rooted ? OwnerState::Rooted : OwnerState::Unknown;
      return rooted;
    };
    const auto recordUnresolved = [&](DemandKind kind, const auto &rows,
                                      const auto &hasOwner) {
      for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!hasOwner(rows[i])) {
          if (trace.roots.size() + trace.edges.size() +
                  trace.unresolvedOwners.size() >=
              demandRowLimit)
            return false;
          trace.unresolvedOwners.push_back({kind, i + 1});
        }
      }
      return true;
    };
    if (!recordUnresolved(DemandKind::Class, program.classes,
                          [&](const auto &row) {
                            return row.source && written(row.source->name());
                          }) ||
        !recordUnresolved(DemandKind::Function, program.functions,
                          [&](const auto &row) {
                            return !row.bodyOmitted && row.source &&
                                   written(row.source->name());
                          }) ||
        !recordUnresolved(DemandKind::Constructor, program.constructors,
                          [&](const auto &row) {
                            return sourceOwnedGeneratedConstructor(program,
                                                                   row) ||
                                   (!row.bodyOmitted && row.source &&
                                    written(row.source->name()));
                          }) ||
        !recordUnresolved(DemandKind::Destructor, program.destructors,
                          [&](const auto &row) {
                            return !row.bodyOmitted && row.source &&
                                   written(row.source->name());
                          }) ||
        !recordUnresolved(DemandKind::Lambda, program.lambdas,
                          [&](const auto &row) {
                            return !row.bodyOmitted && row.source &&
                                   (written(row.source->bracket()) ||
                                    (generatedLambda(row) &&
                                     rootedLambda(rootedLambda, row.id)));
                          }) ||
        !recordUnresolved(DemandKind::Enum, program.enums,
                          [&](const auto &row) {
                            return row.source && written(row.source->name());
                          })) {
      dropLargeDemands();
      return;
    }
    // Adapter metadata has no class discovery of its own. Native and task
    // targets go through enqueueFunction or the recorded task lambda edge.
    // This covers type demand only; adapter effects are verified separately.
    trace.closed =
        output.valid() &&
        (reachable == instanceCounts() || output.reachable.has_value()) &&
        covers(HirDemandTrace::Phase::Executable, reachable) &&
        covers(HirDemandTrace::Phase::Diagnostic, instanceCounts());
    const auto gap = [&](const SemanticSourceUnitSeal &unit) {
      if (unit.role != SourceUnitRole::Application)
        return false;
      if (unit.compiledScalarInterface)
        return true;
      // An unchanged dependency's checked record stands for the declarations
      // that the program does not reach, in this build as in the next.
      if (verifiedUnits.contains(unit.id))
        return false;
      return unit.declarationCount && completeDeclarations &&
             std::ranges::none_of(*completeDeclarations, [&](auto range) {
               const auto [start, count] = range;
               if (unit.declarationStart < start)
                 return false;
               const auto offset = unit.declarationStart - start;
               return offset <= count &&
                      unit.declarationCount <= count - offset;
             });
    };
    // The graph marks the bodies that a dependency's record stands for.
    const auto boundApplication = [](const auto &entries) {
      return std::ranges::any_of(entries, [](const auto &row) {
        return !row.second.record || row.second.record->application;
      });
    };
    trace.complete = trace.closed && !incompleteDemands &&
                     output.omittedInstanceBodies == 0 &&
                     !std::ranges::any_of(
                         baseModel->analysisSeal().sourceGraph.units, gap) &&
                     !boundApplication(program.packageEntries()) &&
                     !boundApplication(program.packageConstructors()) &&
                     !boundApplication(program.packageDestructors()) &&
                     !boundApplication(program.packageLambdas());
  }

  // Instance identities are table positions, so truncating every table keeps
  // all identities in the prefix unchanged.
  [[nodiscard]] std::optional<DeclarationQuery>
  declarationQuery(const SemanticModel &model, const Expr &expression) {
    const auto *query = model.findDeclarationQuery(expression);
    if (query == nullptr)
      return std::nullopt;
    asksTypeIdentity |= query->identity.has_value();
    return *query;
  }

  // The names of types that lambdas are part of are known once every body that
  // creates one is lowered. A type without a name keeps its placeholder: no
  // code that names it is ever taken from another build.
  void nameTypeIdentities() {
    if (!asksTypeIdentity || constantClosure)
      return;
    std::vector<HirValue *> asks;
    const auto find = [&](HirBody &body) {
      for (auto &value : body.values)
        if (value.declarationQuery && value.declarationQuery->identity &&
            value.constant)
          asks.push_back(&value);
    };
    auto &program = output.program;
    find(program.moduleBody);
    for (auto &row : program.classes) {
      find(row.fieldInitializers);
      find(row.staticFieldInitializers);
    }
    for (auto &row : program.functions)
      find(row.body);
    for (auto &row : program.constructors)
      find(row.body);
    for (auto &row : program.destructors)
      find(row.body);
    for (auto &row : program.lambdas)
      find(row.body);
    std::vector<const SemanticType *> types;
    for (const auto *value : asks)
      types.push_back(&*value->declarationQuery->identity);
    auto names = typeIdentities(*baseModel, program, types);
    for (std::size_t i = 0; i < asks.size(); ++i)
      if (!names[i].empty())
        asks[i]->constant = ConstantValue{std::move(names[i])};
  }

  [[nodiscard]] HirProgram reachablePrefix(const InstanceCounts &counts) const {
    HirProgram prefix = output.program;
    prefix.enums.resize(counts.enums);
    prefix.concreteSymbols.resize(counts.symbols);
    prefix.classes.resize(counts.classes);
    prefix.functions.resize(counts.functions);
    std::erase_if(prefix.packageEntries_, [&](const auto &entry) {
      return entry.first > counts.functions;
    });
    std::erase_if(prefix.packageConstructors_, [&](const auto &entry) {
      return entry.first > counts.constructors;
    });
    std::erase_if(prefix.packageDestructors_, [&](const auto &entry) {
      return entry.first > counts.destructors;
    });
    std::erase_if(prefix.packageLambdas_, [&](const auto &entry) {
      return entry.first > counts.lambdas;
    });
    prefix.nativeCallbacks.resize(counts.nativeCallbacks);
    prefix.threadTasks.resize(counts.threadTasks);
    prefix.constructors.resize(counts.constructors);
    prefix.destructors.resize(counts.destructors);
    prefix.lambdas.resize(counts.lambdas);
    return prefix;
  }

  // Program roots are the hosted entry, library exports, and the C boundary:
  // C declarations and records form the native interface that the native
  // header and layout checks publish whether or not GTI uses them. Native
  // code reaches GTI functions only through callback conversions that GTI
  // code performs. Every other executable instance is discovered from these
  // roots by ordinary enqueueing. Enum identities stay complete because
  // type-only uses do not enqueue them.
  void seedProgramRoots(const StmtList &declarations) {
    std::unordered_set<FunctionId> roots;
    if (const auto &entry = baseModel->hostedProgramEntryPlan()) {
      roots.insert(entry->entry);
    }
    if (const auto &embedding = baseModel->embeddingPlan()) {
      for (const SemanticEmbeddingExport &selected : embedding->exports) {
        roots.insert(selected.function);
      }
    }
    seedRootDeclarations(declarations, roots);
  }

  // Complete lowering already has an instance of every non-generic class. A
  // reachable prefix must also discover a class that an instance names only
  // in its type arguments or signature: no value of it may ever be
  // constructed, yet the instance's identity and signature spell it.
  // Complete lowering and constant closures need no class layout for an
  // identity-only type argument, but every enum it names still needs an exact
  // catalog row: declarations seed only non-generic enums, and a constant
  // closure seeds none. Signature types are discovered when the instance is
  // enqueued.
  void seedInstanceSignatureClasses(std::vector<SemanticType> typeArguments,
                                    SemanticType returnType,
                                    std::vector<SemanticType> parameterTypes) {
    // The instance demands these, not the first user of it.
    const bool walked = std::exchange(walksArguments, true);
    // Both complete and reachable lowering retain generic argument identities.
    // Even when no value/signature uses the enum, MIR must have its exact row.
    // Do not instantiate otherwise unused class layouts merely to find enums.
    for (const SemanticType &argument : typeArguments)
      (void)seedEnumIdentities(argument);
    if (reachablePrefixRequested) {
      for (const SemanticType &argument : typeArguments) {
        seedConcreteDeclarationType(argument);
      }
      seedConcreteDeclarationType(returnType);
      for (const SemanticType &parameter : parameterTypes) {
        seedConcreteDeclarationType(parameter);
      }
    }
    walksArguments = walked;
  }

  // Template declarations are emitted whether or not they are instantiated,
  // so the concrete classes their signatures, fields, and bases name are
  // seeded exactly as complete seeding does for every declaration.
  void seedTemplateSignature(const SemanticType &returnType,
                             const std::vector<SemanticType> &parameters) {
    // An async waker is a frame-header handle whose representation the
    // backend owns; naming it in a signature requests no class layout.
    const auto seed = [&](const SemanticType &type) {
      if (type.kind == SemanticType::Class) {
        const ClassTypeInfo *info = baseModel->findClassType(type.classId);
        if (info != nullptr &&
            info->compilerCapability == CompilerCapabilityTypeKind::AsyncWaker)
          return;
      }
      seedConcreteDeclarationType(type);
    };
    seed(returnType);
    for (const SemanticType &parameter : parameters)
      seed(parameter);
  }

  void seedRootDeclarations(const StmtList &declarations,
                            const std::unordered_set<FunctionId> &roots,
                            bool templateContext = false) {
    for (const StmtPtr &statement : declarations) {
      if (const auto *conditional = stmtAs<ConditionalStmt>(statement.get())) {
        if (const StmtList *branch = conditional->activeBranch(target)) {
          seedRootDeclarations(*branch, roots, templateContext);
        }
      } else if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
        seedRootDeclarations(space->declarations(), roots, templateContext);
      } else if (const auto *externC = stmtAs<ExternCDecl>(statement.get())) {
        seedRootDeclarations(externC->declarations(), roots, templateContext);
      } else if (executableRootsOnly &&
                 !stmtAs<FunctionDecl>(statement.get())) {
        continue;
      } else if (const auto *alias = stmtAs<TypeAliasDecl>(statement.get())) {
        if (const TypeAliasInfo *info = baseModel->findTypeAlias(*alias))
          seedEnumIdentities(info->type);
      } else if (const auto *classDeclaration =
                     stmtAs<ClassDecl>(statement.get())) {
        const ClassTypeInfo *info = baseModel->findClassType(*classDeclaration);
        const bool emittedAsTemplate =
            templateContext ||
            (info != nullptr && !info->genericParameters.empty());
        if (info != nullptr && !emittedAsTemplate &&
            (info->cAbiRecord || info->cOpaqueHandle)) {
          (void)enqueueClass(
              SemanticType::classType(info->id, info->genericArgumentPatterns));
        }
        if (info != nullptr && emittedAsTemplate) {
          for (const ClassBaseTypeInfo &base : info->bases) {
            seedConcreteDeclarationType(base.type);
          }
          for (const ClassFieldTypeInfo &field : info->fields) {
            seedConcreteDeclarationType(field.type);
          }
          for (const ClassFieldTypeInfo &field : info->staticFields) {
            seedConcreteDeclarationType(field.type);
          }
        }
        seedRootDeclarations(classDeclaration->members(), roots,
                             emittedAsTemplate);
      } else if (const auto *enumDeclaration =
                     stmtAs<EnumDecl>(statement.get())) {
        const EnumTypeInfo *info = baseModel->findEnumType(*enumDeclaration);
        if (info != nullptr && info->genericParameters.empty()) {
          enqueueEnum(SemanticType::enumType(info->id));
        }
      } else if (const auto *constructor =
                     stmtAs<ConstructorDecl>(statement.get())) {
        const ConstructorInfo *info = baseModel->findConstructor(*constructor);
        if (info != nullptr &&
            (templateContext || !info->genericParameters.empty())) {
          seedTemplateSignature(SemanticType::Void, info->parameterTypes);
        }
      } else if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
        const FunctionInfo *info = baseModel->findFunction(*function);
        if (info == nullptr) {
          continue;
        }
        if (templateContext || !info->genericParameters.empty()) {
          // A compiler intrinsic is never emitted as a template, so its
          // signature requests no class layout of its own.
          if (!executableRootsOnly && info->intrinsic == IntrinsicKind::None)
            seedTemplateSignature(info->returnType, info->parameterTypes);
          continue;
        }
        if (info->ownerClass != 0 ||
            (!roots.contains(info->id) &&
             (info->linkage != LanguageLinkage::C ||
              // Program start and exit call these with no call in the source.
              (executableRootsOnly && !function->body() &&
               info->cThreadOperation != CThreadRuntimeOperation::Begin &&
               info->cThreadOperation != CThreadRuntimeOperation::End)))) {
          continue;
        }
        (void)enqueueFunction(*info, {}, {}, {}, {}, info->returnType,
                              info->parameterTypes);
      }
    }
  }

  void seedDeclarations(const StmtList &declarations,
                        std::optional<ClassId> enclosingClass) {
    for (const StmtPtr &statement : declarations) {
      seedDeclaration(statement, enclosingClass);
    }
  }

  // A class without its members.
  const ClassTypeInfo *seedClass(const ClassDecl &declaration) {
    const ClassTypeInfo *info = baseModel->findClassType(declaration);
    if (!info)
      return nullptr;
    for (const ClassBaseTypeInfo &base : info->bases)
      seedConcreteDeclarationType(base.type);
    for (const ClassFieldTypeInfo &field : info->fields)
      seedConcreteDeclarationType(field.type);
    for (const ClassFieldTypeInfo &field : info->staticFields)
      seedConcreteDeclarationType(field.type);
    if (info->genericParameters.empty())
      // A class for one form of argument, as `Box<int>`, is named by it.
      (void)enqueueClass(
          SemanticType::classType(info->id, info->genericArgumentPatterns));
    return info;
  }

  void seedDeclaration(const StmtPtr &statement,
                       std::optional<ClassId> enclosingClass) {
    if (const auto *conditional = stmtAs<ConditionalStmt>(statement.get())) {
      if (const StmtList *branch = conditional->activeBranch(target)) {
        seedDeclarations(*branch, enclosingClass);
      }
      return;
    }
    if (const auto *namespaceDeclaration =
            stmtAs<NamespaceDecl>(statement.get())) {
      seedDeclarations(namespaceDeclaration->declarations(), enclosingClass);
      return;
    }
    if (const auto *externC = stmtAs<ExternCDecl>(statement.get())) {
      seedDeclarations(externC->declarations(), enclosingClass);
      return;
    }
    if (const auto *alias = stmtAs<TypeAliasDecl>(statement.get())) {
      if (const TypeAliasInfo *info = baseModel->findTypeAlias(*alias))
        seedEnumIdentities(info->type);
      return;
    }
    if (const auto *classDeclaration = stmtAs<ClassDecl>(statement.get())) {
      const ClassTypeInfo *classInfo = seedClass(*classDeclaration);
      seedDeclarations(classDeclaration->members(),
                       classInfo == nullptr
                           ? std::optional<ClassId>{}
                           : std::optional<ClassId>{classInfo->id});
      return;
    }
    if (const auto *enumDeclaration = stmtAs<EnumDecl>(statement.get())) {
      const EnumTypeInfo *info = baseModel->findEnumType(*enumDeclaration);
      if (info != nullptr && info->genericParameters.empty()) {
        enqueueEnum(SemanticType::enumType(info->id));
      }
      return;
    }
    if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
      const FunctionInfo *info = baseModel->findFunction(*function);
      if (info != nullptr) {
        seedSignature(*info);
      }
      if (info == nullptr || (function->isConsteval() && !inspectsEveryBody) ||
          !info->genericParameters.empty()) {
        return;
      }
      std::vector<SemanticType> classArguments;
      if (info->ownerClass != 0) {
        const ClassTypeInfo *owner = baseModel->findClassType(info->ownerClass);
        if (owner == nullptr || !owner->genericParameters.empty()) {
          return;
        }
        classArguments = owner->genericArgumentPatterns;
      }
      (void)enqueueFunction(*info, classArguments, {}, {}, {}, info->returnType,
                            info->parameterTypes);
      return;
    }
    if (const auto *constructor = stmtAs<ConstructorDecl>(statement.get())) {
      if (const ConstructorInfo *info =
              baseModel->findConstructor(*constructor)) {
        seedSignature(*info);
        if (packageConstructors || inspectsEveryBody)
          seedPackageConstructor(*constructor, *info);
      }
      return;
    }
    // Program-wide storage is lowered once from the semantic initialization
    // plan after declaration seeding. Its order is not the combined AST
    // visitation order, and class statics share the module body with globals.
  }

  // The references that an object keeps in its fields, bases and parts.
  std::size_t storedReferences(HirClassInstanceId id, std::size_t depth = 0) {
    if (depth == 16)
      return 0;
    std::vector<SemanticType> parts;
    for (const auto &base : output.program.classes[id - 1].bases)
      parts.push_back(base.type);
    for (const auto &field : output.program.classes[id - 1].fields)
      parts.push_back(field.info.type);
    std::size_t count = 0;
    for (const SemanticType &part : parts)
      if (part.kind == SemanticType::Reference)
        ++count;
      else if (part.kind == SemanticType::Class)
        if (const auto nested = enqueueClass(part))
          count += storedReferences(*nested, depth + 1);
    return count;
  }

  // An application may construct what its package never does.
  // The declaration alone needs these types.
  template <typename Declared> void seedSignature(const Declared &info) {
    if constexpr (requires { info.returnType; })
      seedConcreteDeclarationType(info.returnType);
    for (const SemanticType &parameter : info.parameterTypes)
      seedConcreteDeclarationType(parameter);
  }

  void seedPackageConstructor(const ConstructorDecl &declaration,
                              const ConstructorInfo &info,
                              bool edited = false) {
    const ClassTypeInfo *owner = baseModel->findClassType(info.owner);
    if (!lowersSyntax() &&
        std::any_of(info.parameterTypes.begin(), info.parameterTypes.end(),
                    [&](const SemanticType &type) {
                      return baseModel->containsProceduralSyntax(type);
                    }))
      return;
    if (!owner || !owner->genericParameters.empty() || !declaration.body() ||
        info.compilerPrivate || info.parameterPack ||
        !info.genericParameters.empty())
      return;
    if (!inspectsEveryBody && !edited &&
        (info.kind != ConstructorKind::Ordinary || info.borrowParameter ||
         !info.borrowParameters.empty() || info.completeBorrow))
      return;
    // A class for one form of argument, as `Box<int>`, is named by it.
    const SemanticType type =
        SemanticType::classType(info.owner, owner->genericArgumentPatterns);
    const auto instance = enqueueClass(type);
    if (!instance || (!inspectsEveryBody && !edited &&
                      output.program.classes[*instance - 1].polymorphic))
      return;
    // Package and edited bodies can be checked before any construction
    // reaches them. Use the same declared suppliers as a source call.
    ResolvedConstructionInfo construction{.constructor = info.id,
                                          .declaration = &declaration,
                                          .constructedType = type,
                                          .parameterTypes =
                                              info.parameterTypes};
    auto referents =
        info.declaredReferentParameters(info.parameterTypes.size());
    if (info.borrowParameter) {
      construction.borrowOrigin = BorrowOriginKind::Argument;
      construction.borrowArgument = *info.borrowParameter;
      construction.borrowAccess = info.borrowAccess;
      // As in a source call: one stored reference names its first supplier.
      if (!inspectsEveryBody || storedReferences(*instance) != 1)
        construction.borrowArguments = info.borrowParameters;
    } else if (info.completeBorrow &&
               !info.completeBorrow->dependencies.empty()) {
      construction.borrowOrigin = BorrowOriginKind::Argument;
      construction.borrowArgument =
          info.completeBorrow->dependencies.front().parameter;
      construction.borrowFields = info.completeBorrow->dependencies;
    } else if (!referents.empty()) {
      construction.borrowOrigin = BorrowOriginKind::Argument;
      construction.borrowArgument = referents.front();
      construction.borrowAccess = AccessMode::ReadOnly;
      if (referents.size() > 1)
        construction.borrowArguments = std::move(referents);
    }
    (void)enqueueConstructor(construction);
  }

  void lowerEmbeddingPlan() {
    const std::optional<SemanticEmbeddingPlan> &semanticPlan =
        baseModel->embeddingPlan();
    if (!semanticPlan) {
      output.program.embeddingPlan_.reset();
      return;
    }
    HirEmbeddingPlan plan{.abiVersion = semanticPlan->abiVersion};
    plan.exports.reserve(semanticPlan->exports.size());
    for (const SemanticEmbeddingExport &selected : semanticPlan->exports) {
      const FunctionInfo *function = baseModel->findFunction(selected.function);
      const std::optional<std::size_t> existing =
          function == nullptr
              ? std::nullopt
              : instanceIndex.findFunction(function->id, {}, {}, {}, {});
      if (function == nullptr || !existing) {
        lifecycleValid = false;
        continue;
      }
      plan.exports.push_back({.semanticFunction = selected.function,
                              .function = *existing,
                              .qualifiedName = selected.qualifiedName,
                              .symbol = selected.symbol,
                              .returnType = selected.returnType,
                              .parameterTypes = selected.parameterTypes,
                              .requestSource = selected.requestSource});
    }
    if (plan.exports.size() != semanticPlan->exports.size()) {
      lifecycleValid = false;
    }
    output.program.embeddingPlan_ = std::move(plan);
  }

  void lowerThreadLocalInitializationPlan() {
    for (const ProgramInitializationStep &step :
         baseModel->threadLocalInitializationPlan().steps) {
      const auto *declaration = step.declaration;
      const auto *binding = declaration == nullptr
                                ? nullptr
                                : baseModel->findBinding(*declaration);
      if (declaration == nullptr || binding == nullptr || step.symbol == 0) {
        lifecycleValid = false;
        continue;
      }
      HirThreadLocalStorage storage{.symbol = step.symbol,
                                    .sourceUnit = step.sourceUnit,
                                    .type = binding->type,
                                    .traits = binding->traits,
                                    .access = binding->access,
                                    .source = declaration,
                                    .requiresActiveCleanup =
                                        step.requiresActiveCleanup,
                                    .ensureFailure = step.ensureFailure};
      seedConcreteDeclarationType(storage.type);
      std::optional<HirValueId> initializer;
      if (declaration->initializer()) {
        initializer = lowerExpression(declaration->initializer(), *baseModel,
                                      {}, {}, storage.initializer);
      } else {
        Literal zero{std::uint64_t{0}};
        if (storage.type.kind == SemanticType::Bool)
          zero = false;
        else if (storage.type.kind == SemanticType::Char)
          zero = CharacterLiteral{};
        else if (storage.type.kind == SemanticType::Float)
          zero = BinaryFloat{.bits = 0, .format = BinaryFloatFormat::Binary32};
        else if (storage.type.kind == SemanticType::Double)
          zero = BinaryFloat{.bits = 0, .format = BinaryFloatFormat::Binary64};
        initializer = nextValueId++;
        storage.initializer.values.push_back(
            {.id = *initializer,
             .kind = HirValueKind::Literal,
             .info = makeExpressionInfo(storage.type),
             .literal = std::move(zero)});
      }
      if (!initializer) {
        lifecycleValid = false;
        continue;
      }
      if (step.role == ProgramInitializationStepRole::DataOnly) {
        // Semantics selected the literal's own type and the implicit
        // conversions (and grouping) that reach the declared type. The datum
        // is the literal's value after them, spelled in the storage type.
        const auto *value = storage.initializer.findValue(*initializer);
        std::vector<const HirValue *> conversions;
        std::unordered_set<HirValueId> visited;
        while (value != nullptr && visited.insert(value->id).second &&
               (value->kind == HirValueKind::Conversion ||
                value->kind == HirValueKind::Grouping) &&
               value->operands.size() == 1) {
          conversions.push_back(value);
          value = storage.initializer.findValue(value->operands.front());
        }
        std::optional<ConstantValue> datum;
        if (value != nullptr && value->kind == HirValueKind::Literal &&
            value->literal && !step.requiresActiveCleanup)
          datum = evaluateConstantLiteral(
                      *value->literal, constantIntegerDomain(value->info.type))
                      .value;
        for (auto it = conversions.rbegin(); datum && it != conversions.rend();
             ++it)
          datum = dataConstantInType(*datum, (*it)->info.type);
        if (datum)
          datum = dataConstantInType(*datum, storage.type);
        if (auto literal = datum ? dataConstantLiteral(*datum, storage.type)
                                 : std::nullopt)
          storage.dataInitializer = std::move(*literal);
        else
          lifecycleValid = false;
      }
      const auto result = appendStatement({.kind = HirStatementKind::Return,
                                           .source = declaration,
                                           .value = initializer},
                                          storage.initializer);
      storage.initializer.roots.push_back(result);
      finalizeLifetimes(storage.initializer, *baseModel);
      ensurePlaceDomain(storage.initializer);
      if (declaration->initializer())
        appendInitializerSourceDebug(*baseModel, *declaration,
                                     storage.initializer, {*initializer});
      finishInitializerSourceDebug(storage.initializer);
      output.program.threadLocalStorage_.push_back(std::move(storage));
    }
  }

  // Borrowed constants retain the identity of the checked program datum.
  // Stage just that data and any other storage named by its addresses.
  void stageConstantProgramStorage(SymbolId symbol) {
    auto &plan = output.program.programInitialization;
    if (plan.findStepForSymbol(symbol))
      return;
    const auto step = baseModel->findConstantProgramStorage(symbol);
    if (!step)
      return;
    HirClassInstanceId owner = 0;
    if (step->ownerClass) {
      owner =
          enqueueClass(SemanticType::classType(step->ownerClass)).value_or(0);
      if (!owner)
        return;
    }
    const HirBindingId binding =
        lowerBinding(*step->declaration, *baseModel, output.program.moduleBody);
    loweredProgramStorage.insert_or_assign(
        step->declaration, LoweredProgramStorage{.binding = binding});
    plan.steps.push_back({.sourceUnit = step->sourceUnit,
                          .kind = step->kind,
                          .role = ProgramInitializationStepRole::DataOnly,
                          .source = step->declaration,
                          .symbol = symbol,
                          .ownerClass = owner,
                          .binding = binding});
    if (const auto *info = baseModel->findBinding(*step->declaration);
        info && info->constant)
      for (const auto dependency : constantAddressDependencies(*info->constant))
        stageConstantProgramStorage(dependency);
  }

  void lowerProgramInitializationPlan() {
    const ProgramInitializationPlan &semanticPlan =
        baseModel->programInitializationPlan();
    output.program.programInitialization.unitOrder = semanticPlan.unitOrder;
    output.program.programInitialization.steps.reserve(
        semanticPlan.steps.size());
    for (const ProgramInitializationStep &step : semanticPlan.steps) {
      const VariableDecl *declaration = step.declaration;
      const BindingInfo *info = declaration == nullptr
                                    ? nullptr
                                    : baseModel->findBinding(*declaration);
      HirClassInstanceId ownerClass = 0;
      if (step.kind == ProgramStorageKind::StaticField) {
        ownerClass =
            enqueueClass(SemanticType::classType(step.ownerClass)).value_or(0);
      }
      if (step.id == 0 || declaration == nullptr || info == nullptr ||
          step.symbol == 0 ||
          (step.kind == ProgramStorageKind::StaticField && ownerClass == 0)) {
        lifecycleValid = false;
        continue;
      }
      const HirBindingId binding =
          lowerBinding(*declaration, *info, output.program.moduleBody);
      std::optional<HirValueId> initializer;
      HirStatementId statement = 0;
      if (step.role == ProgramInitializationStepRole::Initializer) {
        initializer = lowerExpression(declaration->initializer(), *baseModel,
                                      {}, {}, output.program.moduleBody);
        statement = appendStatement({.kind = HirStatementKind::Variable,
                                     .source = declaration,
                                     .binding = binding,
                                     .value = initializer},
                                    output.program.moduleBody);
        output.program.moduleBody.roots.push_back(statement);
        if (initializer)
          appendInitializerSourceDebug(*baseModel, *declaration,
                                       output.program.moduleBody,
                                       {*initializer});
      }
      const LoweredProgramStorage lowered{.binding = binding,
                                          .initializer = initializer,
                                          .statement = statement};
      loweredProgramStorage.insert_or_assign(declaration, lowered);
      output.program.programInitialization.steps.push_back(
          {.id = step.id,
           .sourceUnit = step.sourceUnit,
           .kind = step.kind,
           .role = step.role,
           .source = declaration,
           .symbol = step.symbol,
           .ownerClass = ownerClass,
           .requiresActiveCleanup = step.requiresActiveCleanup,
           .binding = binding,
           .initializer = initializer,
           .statement = statement,
           .dataConstant = step.dataConstant});
    }
    if (output.program.programInitialization.steps.size() !=
        semanticPlan.steps.size()) {
      lifecycleValid = false;
    }
    finishInitializerSourceDebug(output.program.moduleBody);
  }

  [[nodiscard]] const ConstructorInfo *
  findHostedConstructor(const SemanticType &type, ConstructorId id) const {
    const ClassTypeInfo *classType = baseModel->findClassType(type.classId);
    const ClassLifecycleInfo *lifecycle =
        classType == nullptr || classType->declaration == nullptr
            ? nullptr
            : baseModel->findClassLifecycle(*classType->declaration);
    if (lifecycle == nullptr) {
      return nullptr;
    }
    const auto found = std::find_if(
        lifecycle->constructors.begin(), lifecycle->constructors.end(),
        [id](const ConstructorInfo &constructor) {
          return constructor.id == id &&
                 constructor.kind == ConstructorKind::Ordinary &&
                 constructor.access == AccessModifier::Public &&
                 constructor.declaration != nullptr;
        });
    return found == lifecycle->constructors.end() ? nullptr : &*found;
  }

  [[nodiscard]] HirConstructorInstanceId
  enqueueHostedConstructor(const SemanticType &type, ConstructorId id,
                           const SourceSpan &site) {
    const ConstructorInfo *constructor = findHostedConstructor(type, id);
    if (constructor == nullptr) {
      return 0;
    }
    return enqueueConstructor(
        {.constructor = constructor->id,
         .declaration = constructor->declaration,
         .constructedType = type,
         // Owner arguments belong to constructedType. These constructors
         // have no constructor-local generic arguments, exactly as when
         // ordinary source code selects the same declarations.
         .parameterTypes = constructor->parameterTypes,
         .generatedDefault = constructor->declaration->specifier() &&
                             constructor->declaration->specifier()->kind ==
                                 SpecialMemberSpecifierKind::Defaulted &&
                             constructor->parameterTypes.empty()},
        site);
  }

  void lowerHostedProgramEntryPlan() {
    const std::optional<HostedProgramEntryPlan> &semanticPlan =
        baseModel->hostedProgramEntryPlan();
    if (!semanticPlan) {
      output.program.hostedProgramEntry.reset();
      return;
    }
    const FunctionInfo *entryInfo =
        baseModel->findFunction(semanticPlan->entry);
    const std::optional<std::size_t> entryInstance =
        entryInfo == nullptr
            ? std::nullopt
            : instanceIndex.findFunction(entryInfo->id, {}, {}, {}, {});
    HirHostedProgramEntryPlan lowered{
        .semanticEntry = semanticPlan->entry,
        .semanticAppendFunction = semanticPlan->appendFunction,
        .semanticVectorConstructor = semanticPlan->vectorConstructor,
        .semanticStringConstructor = semanticPlan->stringConstructor,
        .entry = entryInstance.value_or(0),
        .kind = semanticPlan->kind,
        .sourceUnit = semanticPlan->sourceUnit,
        .mainAnchor = semanticPlan->mainAnchor,
        .validateCount = semanticPlan->validateCount,
        .convertCount = semanticPlan->convertCount};
    if (semanticPlan->kind == ProgramEntryKind::NoArguments) {
      if (lowered.entry == 0 || semanticPlan->appendFunction != 0 ||
          semanticPlan->vectorConstructor != 0 ||
          semanticPlan->stringConstructor != 0 ||
          !semanticPlan->validateCount.empty() ||
          !semanticPlan->convertCount.empty()) {
        lifecycleValid = false;
      }
      output.program.hostedProgramEntry = std::move(lowered);
      return;
    }
    if (semanticPlan->kind != ProgramEntryKind::OwnedArguments ||
        entryInfo == nullptr || entryInfo->parameterTypes.size() != 2 ||
        entryInfo->parameterTypes[1].kind != SemanticType::Class ||
        entryInfo->parameterTypes[1].arguments.size() != 1 ||
        lowered.entry == 0) {
      lifecycleValid = false;
      output.program.hostedProgramEntry = std::move(lowered);
      return;
    }
    const SemanticType &vectorType = entryInfo->parameterTypes[1];
    const SemanticType &stringType = vectorType.arguments.front();
    const HirFunctionInstance *entry =
        output.program.findFunctionInstance(lowered.entry);
    lowered.appendFunction =
        entry != nullptr && entry->entryArgumentAppendTarget
            ? *entry->entryArgumentAppendTarget
            : 0;
    lowered.vectorConstructor = enqueueHostedConstructor(
        vectorType, semanticPlan->vectorConstructor, semanticPlan->mainAnchor);
    lowered.stringConstructor = enqueueHostedConstructor(
        stringType, semanticPlan->stringConstructor, semanticPlan->mainAnchor);
    const HirFunctionInstance *append =
        output.program.findFunctionInstance(lowered.appendFunction);
    if (semanticPlan->appendFunction == 0 ||
        semanticPlan->vectorConstructor == 0 ||
        semanticPlan->stringConstructor == 0 || lowered.appendFunction == 0 ||
        lowered.vectorConstructor == 0 || lowered.stringConstructor == 0 ||
        append == nullptr ||
        append->declaration != semanticPlan->appendFunction ||
        semanticPlan->validateCount.empty() ||
        semanticPlan->convertCount.empty()) {
      lifecycleValid = false;
    }
    output.program.hostedProgramEntry = std::move(lowered);
  }

  void processPendingInstances() {
    while (!discoveryLimitReached &&
           !errorLimitReached(output.diagnostics, errorLimit) &&
           (processedClasses < output.program.classes.size() ||
            processedFunctions < output.program.functions.size() ||
            scannedVirtualContractFunctions < output.program.functions.size() ||
            processedConstructors < output.program.constructors.size() ||
            processedDestructors < output.program.destructors.size())) {
      while (!discoveryLimitReached &&
             !errorLimitReached(output.diagnostics, errorLimit) &&
             processedClasses < output.program.classes.size()) {
        DiscoveryScope scope(
            discoveryDepth, discoverySite, discoveryOrigin,
            classDiscoveryDepths[processedClasses],
            output.program.classes[processedClasses].instantiationSite);
        processClass(processedClasses++);
      }
      enqueueVirtualContractRoots();
      while (!discoveryLimitReached &&
             !errorLimitReached(output.diagnostics, errorLimit) &&
             processedFunctions < output.program.functions.size()) {
        DiscoveryScope scope(
            discoveryDepth, discoverySite, discoveryOrigin,
            functionDiscoveryDepths[processedFunctions],
            output.program.functions[processedFunctions].instantiationSite);
        processFunction(processedFunctions++);
      }
      while (!discoveryLimitReached &&
             !errorLimitReached(output.diagnostics, errorLimit) &&
             processedConstructors < output.program.constructors.size()) {
        // Function bodies and earlier constructors can discover concrete
        // generic owners. Their field/default catalogs must be complete
        // before the next constructor selects its initialization schedule.
        while (!discoveryLimitReached &&
               !errorLimitReached(output.diagnostics, errorLimit) &&
               processedClasses < output.program.classes.size()) {
          DiscoveryScope scope(
              discoveryDepth, discoverySite, discoveryOrigin,
              classDiscoveryDepths[processedClasses],
              output.program.classes[processedClasses].instantiationSite);
          processClass(processedClasses++);
        }
        if (discoveryLimitReached ||
            errorLimitReached(output.diagnostics, errorLimit)) {
          break;
        }
        DiscoveryScope scope(discoveryDepth, discoverySite, discoveryOrigin,
                             constructorDiscoveryDepths[processedConstructors],
                             output.program.constructors[processedConstructors]
                                 .instantiationSite);
        processConstructor(processedConstructors++);
      }
      while (!discoveryLimitReached &&
             !errorLimitReached(output.diagnostics, errorLimit) &&
             processedDestructors < output.program.destructors.size()) {
        DiscoveryScope scope(
            discoveryDepth, discoverySite, discoveryOrigin,
            destructorDiscoveryDepths[processedDestructors],
            output.program
                .classes
                    [output.program.destructors[processedDestructors].owner - 1]
                .instantiationSite);
        processDestructor(processedDestructors++);
      }
    }
    if (!discoveryLimitReached &&
        !errorLimitReached(output.diagnostics, errorLimit))
      publishVirtualDispatch();
  }

  // Selection was completed by semantic inherited-member resolution. This
  // step only substitutes its owner and binds already-discovered identities.
  void publishVirtualDispatch() {
    std::unordered_map<HirClassInstanceId,
                       std::unordered_map<FunctionId, HirFunctionInstanceId>>
        functions;
    for (const auto &function : output.program.functions)
      if (function.owner && function.virtualMethod) {
        const auto [entry, inserted] = functions[*function.owner].emplace(
            function.declaration, function.id);
        if (!inserted)
          entry->second = 0;
      }
    for (auto &owner : output.program.classes) {
      owner.virtualDispatch.clear();
      const auto *declaration = baseModel->findClassType(owner.declaration);
      if (!declaration) {
        lifecycleValid = false;
        continue;
      }
      const auto substitution = classSubstitution(
          *declaration, owner.typeArguments, owner.valueArguments);
      const auto pathTo = [&](const auto &self, HirClassInstanceId current,
                              const auto &matches,
                              std::vector<HirClassInstanceId> &path,
                              std::unordered_set<HirClassInstanceId> &seen)
          -> const HirClassInstance * {
        if (current == 0 || current > output.program.classes.size() ||
            !seen.insert(current).second)
          return nullptr;
        const auto &candidate = output.program.classes[current - 1];
        if (matches(candidate))
          return &candidate;
        for (const auto &base : candidate.bases) {
          path.push_back(base.instance);
          if (const auto *found =
                  self(self, base.instance, matches, path, seen))
            return found;
          path.pop_back();
        }
        return nullptr;
      };
      const auto concreteFunction = [&](FunctionId id,
                                        HirClassInstanceId selectedOwner) {
        const auto found = functions.find(selectedOwner);
        if (found == functions.end())
          return HirFunctionInstanceId{0};
        const auto selected = found->second.find(id);
        return selected == found->second.end() ? HirFunctionInstanceId{0}
                                               : selected->second;
      };
      for (const auto &selected : declaration->virtualDispatch) {
        const auto *root = baseModel->findFunction(selected.root);
        const auto targetType = substitute(selected.targetOwner, substitution);
        HirVirtualDispatch row;
        std::unordered_set<HirClassInstanceId> seen;
        const auto *rootOwner =
            root ? pathTo(
                       pathTo, owner.id,
                       [&](const auto &candidate) {
                         return candidate.declaration == root->ownerClass;
                       },
                       row.rootPath, seen)
                 : nullptr;
        seen.clear();
        const auto *targetOwner = pathTo(
            pathTo, owner.id,
            [&](const auto &candidate) { return candidate.type == targetType; },
            row.targetPath, seen);
        if (!rootOwner || !targetOwner) {
          lifecycleValid = false;
          continue;
        }
        row.rootOwner = rootOwner->id;
        row.targetOwner = targetOwner->id;
        row.root = concreteFunction(selected.root, row.rootOwner);
        row.target = concreteFunction(selected.target, row.targetOwner);
        if (!row.root || !row.target) {
          lifecycleValid = false;
          continue;
        }
        owner.virtualDispatch.push_back(std::move(row));
      }
    }
  }

  [[nodiscard]] const HirClassInstance *
  findClassInHierarchy(HirClassInstanceId instance, ClassId declaration,
                       std::unordered_set<HirClassInstanceId> &seen) const {
    if (instance == 0 || instance > output.program.classes.size() ||
        !seen.insert(instance).second) {
      return nullptr;
    }
    const HirClassInstance &candidate = output.program.classes[instance - 1];
    if (candidate.declaration == declaration) {
      return &candidate;
    }
    const HirClassInstance *found = nullptr;
    for (const HirBaseInstance &base : candidate.bases) {
      const HirClassInstance *match =
          findClassInHierarchy(base.instance, declaration, seen);
      if (match == nullptr) {
        continue;
      }
      if (found != nullptr && found->id != match->id) {
        return nullptr;
      }
      found = match;
    }
    return found;
  }

  // A concrete override carries its pure virtual roots even when source only
  // calls the override through a concrete value. Materialize those exact root
  // instances now so MIR has one complete virtual failure contract instead of
  // relying on a separate base-typed call to discover the interface member.
  void enqueueVirtualContractRoots() {
    const std::size_t functionCount = output.program.functions.size();
    // Function rows and their virtual roots are immutable after insertion.
    // Later diagnostic discovery may append rows, but must not reattribute
    // an already discovered executable contract to the diagnostic phase.
    const std::size_t first = scannedVirtualContractFunctions;
    scannedVirtualContractFunctions = functionCount;
    for (std::size_t index = first; index < functionCount; ++index) {
      const HirFunctionInstance override = output.program.functions[index];
      if (!override.owner || !override.virtualMethod || override.pureVirtual ||
          !override.overrideMethod || override.virtualRoots.empty()) {
        continue;
      }
      const DemandScope demandScope(*this, DemandKind::Function, override.id);
      for (const FunctionId rootId : override.virtualRoots) {
        const FunctionInfo *root = baseModel->findFunction(rootId);
        const ClassTypeInfo *rootOwner =
            root == nullptr ? nullptr
                            : baseModel->findClassType(root->ownerClass);
        if (root == nullptr || rootOwner == nullptr || !root->virtualMethod ||
            !root->pureVirtual || root->overrideMethod ||
            !root->genericParameters.empty()) {
          continue;
        }
        std::unordered_set<HirClassInstanceId> seen;
        const HirClassInstance *owner =
            findClassInHierarchy(*override.owner, root->ownerClass, seen);
        if (owner == nullptr) {
          continue;
        }
        const std::vector<SemanticType> ownerTypes = owner->typeArguments;
        const std::vector<CompileTimeValue> ownerValues = owner->valueArguments;
        const GenericSubstitution substitution =
            classSubstitution(*rootOwner, ownerTypes, ownerValues);
        std::vector<SemanticType> parameterTypes;
        parameterTypes.reserve(root->parameterTypes.size());
        for (const SemanticType &parameter : root->parameterTypes) {
          parameterTypes.push_back(substitute(parameter, substitution));
        }
        (void)enqueueFunction(*root, ownerTypes, ownerValues, {}, {},
                              substitute(root->returnType, substitution),
                              std::move(parameterTypes),
                              override.instantiationSite);
      }
    }
  }

  // One written lambda has a type, and a HIR lambda, per instance that writes
  // it, so only the type selects the target. The current body's own lambdas
  // come first; any other was lowered by the body that wrote it.
  [[nodiscard]] std::optional<HirLambdaId>
  lambdaTargetFor(const SemanticType &type) const {
    for (const auto *targets : {&lambdaTargets, &programLambdaTargets}) {
      const auto found = targets->find(type.lambdaId);
      if (found == targets->end())
        continue;
      for (const auto &[written, id] : found->second)
        if (written == type)
          return id;
    }
    return std::nullopt;
  }

  [[nodiscard]] static bool containsLambdaType(const SemanticType &type) {
    return type.kind == SemanticType::Lambda ||
           std::any_of(type.arguments.begin(), type.arguments.end(),
                       containsLambdaType);
  }

  void enqueueVirtualMembers(
      const StmtList &members, const GenericSubstitution &substitution,
      const std::vector<SemanticType> &classTypeArguments,
      const std::vector<CompileTimeValue> &classValueArguments) {
    for (const StmtPtr &member : members) {
      if (const auto *conditional = stmtAs<ConditionalStmt>(member.get())) {
        if (const StmtList *branch = conditional->activeBranch(target)) {
          enqueueVirtualMembers(*branch, substitution, classTypeArguments,
                                classValueArguments);
        }
        continue;
      }
      const auto *function = stmtAs<FunctionDecl>(member.get());
      const FunctionInfo *info =
          function == nullptr ? nullptr : baseModel->findFunction(*function);
      if (info == nullptr || !info->virtualMethod || info->ownerClass == 0 ||
          !info->genericParameters.empty()) {
        continue;
      }
      std::vector<SemanticType> parameterTypes;
      parameterTypes.reserve(info->parameterTypes.size());
      for (const SemanticType &parameter : info->parameterTypes) {
        parameterTypes.push_back(substitute(parameter, substitution));
      }
      (void)enqueueFunction(*info, classTypeArguments, classValueArguments, {},
                            {}, substitute(info->returnType, substitution),
                            std::move(parameterTypes));
    }
  }

  void processClass(std::size_t index) {
    const DemandScope demandScope(*this, DemandKind::Class, index + 1);
    lambdaTargets.clear();
    const HirClassInstance snapshot = output.program.classes[index];
    const ClassTypeInfo *declaration =
        baseModel->findClassType(snapshot.declaration);
    if (declaration == nullptr) {
      return;
    }
    const GenericSubstitution substitution = classSubstitution(
        *declaration, snapshot.typeArguments, snapshot.valueArguments);
    std::vector<HirBaseInstance> bases;
    bases.reserve(declaration->bases.size());
    for (const ClassBaseTypeInfo &base : declaration->bases) {
      const SemanticType type = substitute(base.type, substitution);
      const std::optional<HirClassInstanceId> instance = enqueueClass(type);
      bases.push_back({.instance = instance.value_or(0),
                       .type = type,
                       .interface = base.interface});
    }
    output.program.classes[index].bases = std::move(bases);
    enqueueVirtualMembers(declaration->declaration->members(), substitution,
                          snapshot.typeArguments, snapshot.valueArguments);
    SemanticInstanceAnalysis analysis;
    const SemanticModel *model = baseModel;
    // An empty concrete pack is still an instance. Its recorded field and
    // alias bindings must come from concrete reanalysis, not the open primary.
    if (!declaration->genericParameters.empty() ||
        !snapshot.typeArguments.empty() || !snapshot.valueArguments.empty()) {
      analysis = instanceProvider->analyzeClassFieldInitializers(
          snapshot.declaration, snapshot.typeArguments,
          snapshot.valueArguments);
      lifecycleValid =
          lifecycleValid && analysis.model.verifySourceDebug().empty();
      retainInstanceSymbols(analysis.model);
      appendInstanceDiagnostics(std::move(analysis.diagnostics),
                                snapshot.instantiationSite, discoveryOrigin);
      model = &analysis.model;
    }
    if (const auto *concreteLifecycle =
            model->findClassLifecycle(*declaration->declaration)) {
      auto &instance = output.program.classes[index];
      instance.defaultConstructor = concreteLifecycle->defaultConstructor;
      instance.copyConstructor = concreteLifecycle->copyConstructor;
      instance.moveConstructor = concreteLifecycle->moveConstructor;
      instance.copyAssignment = concreteLifecycle->copyAssignment;
      instance.moveAssignment = concreteLifecycle->moveAssignment;
    }
    std::vector<HirClassTypeAlias> aliases;
    for (const TypeAliasDecl *source : declaration->typeAliases) {
      const TypeAliasInfo *alias = model->findTypeAlias(*source);
      if (alias == nullptr) {
        lifecycleValid = false;
        continue;
      }
      aliases.push_back(
          {.declaration = alias->id, .source = source, .type = alias->type});
      // Naming an alias is not a layout or construction use. Preserve its
      // exact type catalog without discovering executable class bodies;
      // actual fields/calls/signatures enqueue their concrete types below.
      seedEnumIdentities(alias->type);
    }
    output.program.classes[index].typeAliases = std::move(aliases);
    const auto *home = packageGraph
                           ? packageGraph->findUnit(declaration->sourceUnit)
                           : nullptr;
    const bool checkedLibrary =
        home &&
        output.program.sourceDebugProfile_ == SourceDebugProfile::None &&
        (home->verifiedPackageBodies ||
         packageGraph->isCompilerTrusted(home->id)) &&
        executableRootsOnly;
    std::vector<HirClassField> fields;
    HirBody fieldInitializers;
    std::unordered_set<HirBindingId> fieldBindings;
    fields.reserve(declaration->fields.size());
    for (const ClassFieldTypeInfo &field : declaration->fields) {
      SemanticType type = substitute(field.type, substitution);
      BindingInfo info{.type = type,
                       .access = field.declaration != nullptr &&
                                         field.declaration->isMutable()
                                     ? AccessMode::Mutable
                                     : AccessMode::ReadOnly,
                       .traits = instanceProvider->traitsFor(type)};
      if (field.declaration != nullptr) {
        if (const BindingInfo *recorded =
                model->findBinding(*field.declaration)) {
          info.symbol = recorded->symbol;
          info.constant = recorded->constant;
          info.threadLocal = recorded->threadLocal;
          info.type = recorded->type;
          info.traits = recorded->traits;
          type = recorded->type;
        }
      }
      (void)enqueueClass(type);
      const HirBindingId binding =
          field.declaration == nullptr
              ? 0
              : lowerBinding(*field.declaration, info, fieldInitializers);
      fieldBindings.insert(binding);
      // Each constructor runs its own copy of a default initializer. The
      // class's copy is only checked, and a library's has been.
      const std::optional<HirValueId> initializer =
          field.declaration == nullptr || checkedLibrary
              ? std::nullopt
              : lowerExpression(
                    model->resolvedFieldInitializer(*field.declaration), *model,
                    snapshot.typeArguments, snapshot.valueArguments,
                    fieldInitializers);
      if (field.declaration != nullptr) {
        HirStatement statement{.kind = HirStatementKind::Variable,
                               .source = field.declaration,
                               .binding = binding,
                               .value = initializer};
        fieldInitializers.roots.push_back(
            appendStatement(std::move(statement), fieldInitializers));
      }
      fields.push_back({.declaration = field.declaration,
                        .binding = binding,
                        .initializer = initializer,
                        .info = info,
                        .requiresActiveCleanup =
                            instanceProvider->requiresActiveCleanupFor(type),
                        .staticText = field.staticText});
      if (field.declaration && initializer)
        appendInitializerSourceDebug(*model, *field.declaration,
                                     fieldInitializers, {*initializer});
    }
    output.program.classes[index].fields = std::move(fields);
    if (!checkedLibrary)
      finalizeLifetimes(fieldInitializers, *model, fieldBindings);
    ensurePlaceDomain(fieldInitializers);
    finishInitializerSourceDebug(fieldInitializers);
    output.program.classes[index].fieldInitializers =
        std::move(fieldInitializers);
    std::vector<HirClassField> staticFields;
    HirBody staticFieldInitializers;
    std::unordered_set<HirBindingId> staticFieldBindings;
    staticFields.reserve(declaration->staticFields.size());
    for (const ClassFieldTypeInfo &field : declaration->staticFields) {
      const SemanticType type = substitute(field.type, substitution);
      (void)enqueueClass(type);
      const BindingInfo *recorded = field.declaration != nullptr
                                        ? model->findBinding(*field.declaration)
                                        : nullptr;
      BindingInfo info{.type = type,
                       .access = field.declaration != nullptr &&
                                         field.declaration->isMutable()
                                     ? AccessMode::Mutable
                                     : AccessMode::ReadOnly,
                       .traits = instanceProvider->traitsFor(type),
                       .staticStorage = true};
      if (field.declaration != nullptr) {
        if (recorded) {
          info.symbol = recorded->symbol;
          info.constant = recorded->constant;
        }
      }
      LoweredProgramStorage lowered;
      info.threadLocal =
          field.declaration != nullptr && field.declaration->isThreadLocal();
      if (field.declaration != nullptr && !info.threadLocal) {
        const bool stagedClass =
            constantClosure && declaration->genericParameters.empty();
        if (stagedClass && info.constant)
          stageConstantProgramStorage(info.symbol);
        const auto found = loweredProgramStorage.find(field.declaration);
        if (found == loweredProgramStorage.end()) {
          // A staged class retains only its planned readonly program storage.
          // The body cannot run or borrow unrelated static initializers.
          if (stagedClass)
            continue;
          // Generic class statics are intentionally outside the whole-program
          // semantic plan until a concrete qualified-static identity exists.
          // Preserve their previous per-instance body representation.
          lowered.binding =
              lowerBinding(*field.declaration, info, staticFieldInitializers);
          lowered.initializer = lowerExpression(
              field.declaration->initializer(), *model, snapshot.typeArguments,
              snapshot.valueArguments, staticFieldInitializers);
          lowered.statement =
              appendStatement({.kind = HirStatementKind::Variable,
                               .source = field.declaration,
                               .binding = lowered.binding,
                               .value = lowered.initializer},
                              staticFieldInitializers);
          staticFieldInitializers.roots.push_back(lowered.statement);
          if (lowered.initializer)
            appendInitializerSourceDebug(*model, *field.declaration,
                                         staticFieldInitializers,
                                         {*lowered.initializer});
          if (declaration->genericParameters.empty()) {
            lifecycleValid = false;
          }
        } else {
          lowered = found->second;
          // The program's plan owns this storage. Its record also knows what
          // the initializer borrows, which the type alone does not tell.
          if (recorded)
            info = *recorded;
        }
      }
      staticFields.push_back(
          {.declaration = field.declaration,
           .binding = lowered.binding,
           .initializer = lowered.initializer,
           .info = info,
           .requiresActiveCleanup =
               instanceProvider->requiresActiveCleanupFor(type)});
      staticFieldBindings.insert(lowered.binding);
    }
    output.program.classes[index].staticFields = std::move(staticFields);
    finalizeLifetimes(staticFieldInitializers, *model, staticFieldBindings);
    ensurePlaceDomain(staticFieldInitializers);
    finishInitializerSourceDebug(staticFieldInitializers);
    output.program.classes[index].staticFieldInitializers =
        std::move(staticFieldInitializers);
    completeBody(MirBodyKind::FieldInitializers, index + 1);
    completeBody(MirBodyKind::StaticFieldInitializers, index + 1);
    output.program.classes[index].destructor = enqueueDestructor(snapshot.id);
  }

  // Keeps a library-internal location once its diagnostic is re-anchored
  // where other code required the instance.
  static constexpr const char *libraryInstanceNote =
      "Reported inside this library instance.";

  // Whether an error remains that `overlook` does not cover.
  bool appendInstanceDiagnostics(std::vector<Diagnostic> diagnostics,
                                 const std::optional<SourceSpan> &site,
                                 const RequestOrigin &provenance) {
    const auto &origin = provenance.first;
    bool failed = false;
    for (Diagnostic &diagnostic : diagnostics) {
      const auto &request = origin ? origin : site;
      // A failed library assertion is an explicit contract at the library
      // boundary. Other errors describe the instance selected by the caller.
      const auto &libraryRequest =
          diagnostic.code == "GTI-S2079" && provenance.libraryCall
              ? provenance.libraryCall
              : origin;
      const bool missingDefinition =
          diagnostic.code ==
          diagnosticDescriptor(DiagnosticId::MissingFunctionDefinition).code;
      bool reanchored = false;
      if (missingDefinition && request && diagnostic.primary != *request) {
        diagnostic.related.push_back(
            {diagnostic.primary,
             "This selected call requires the missing definition."});
        diagnostic.primary = *request;
      } else if (libraryRequest &&
                 diagnostic.severity == DiagnosticSeverity::Error &&
                 trustedSources.contains(diagnostic.primary.source) &&
                 !trustedSources.contains(libraryRequest->source)) {
        // Library internals are not the user's to fix: report where other
        // code first required this instance and keep the library location.
        // A warning there, such as a raw-pointer audit finding, describes the
        // library's own code and keeps its location; the audit policy then
        // reports or drops it by that location.
        diagnostic.related.insert(diagnostic.related.begin(),
                                  {diagnostic.primary, libraryInstanceNote});
        diagnostic.primary = *libraryRequest;
        if (provenance.libraryCall &&
            *provenance.libraryCall != diagnostic.primary &&
            provenance.libraryCall != site) {
          diagnostic.related.push_back(
              {*provenance.libraryCall, "Application call into this library."});
        }
        reanchored = true;
      }
      if (site && (!missingDefinition || diagnostic.primary != *site)) {
        diagnostic.related.push_back(
            {*site, "Concrete generic instance requested here."});
      }
      if (origin && site && *origin != *site && diagnostic.primary != *origin) {
        diagnostic.related.push_back(
            {*origin, "First required by this non-generic use."});
      }
      if (overlook && overlook(diagnostic))
        continue;
      failed |= diagnostic.severity == DiagnosticSeverity::Error;
      if (!reanchored || !mergeLibraryReport(diagnostic))
        output.diagnostics.push_back(std::move(diagnostic));
    }
    return failed;
  }

  // Re-anchoring moves each internal failure of a library request to the site
  // that required it. Reports that then differ only in their library
  // locations are one error, which keeps each location.
  [[nodiscard]] bool mergeLibraryReport(const Diagnostic &diagnostic) {
    const auto libraryNote = [](const RelatedDiagnostic &related) {
      return related.message == libraryInstanceNote;
    };
    const auto withoutLibraryNotes = [&](Diagnostic report) {
      std::erase_if(report.related, libraryNote);
      return report;
    };
    const Diagnostic shared = withoutLibraryNotes(diagnostic);
    for (Diagnostic &existing : output.diagnostics) {
      if (existing.primary != diagnostic.primary ||
          existing.code != diagnostic.code ||
          withoutLibraryNotes(existing) != shared)
        continue;
      const auto notes = std::find_if_not(existing.related.begin(),
                                          existing.related.end(), libraryNote);
      if (std::find(existing.related.begin(), notes,
                    diagnostic.related.front()) == notes)
        existing.related.insert(notes, diagnostic.related.front());
      return true;
    }
    return false;
  }

  void retainInstanceSymbols(const SemanticModel &model) {
    output.program.nativeObjectLayout_ |=
        proceduralClosure ? model.nativeObjectLayoutMarked()
                          : model.requiresNativeObjectLayout();
    const auto &symbols = model.database().symbols();
    output.program.concreteSymbols.insert(output.program.concreteSymbols.end(),
                                          symbols.begin(), symbols.end());
    std::ranges::move(
        model.madeSyntax(),
        std::back_inserter(output.program.sourceStatementOwners_));
  }

  [[nodiscard]] SemanticInstanceAnalysis *
  ensureFunctionAnalysis(HirFunctionInstanceId id) {
    if (id == 0 || id > output.program.functions.size()) {
      return nullptr;
    }
    if (const auto found = functionAnalyses.find(id);
        found != functionAnalyses.end()) {
      return found->second.get();
    }
    const HirFunctionInstance &snapshot = output.program.functions[id - 1];
    const FunctionInfo *declaration =
        baseModel->findFunction(snapshot.declaration);
    if (declaration == nullptr || !requirePrimaryBody(*declaration)) {
      return nullptr;
    }
    std::vector<SemanticType> classArguments;
    std::vector<CompileTimeValue> classValueArguments;
    if (snapshot.owner && *snapshot.owner <= output.program.classes.size()) {
      const HirClassInstance &owner =
          output.program.classes[*snapshot.owner - 1];
      classArguments = owner.typeArguments;
      classValueArguments = owner.valueArguments;
    }
    const ClassTypeInfo *genericOwner =
        declaration->ownerClass == 0
            ? nullptr
            : baseModel->findClassType(declaration->ownerClass);
    const bool concreteInstance =
        !declaration->genericParameters.empty() ||
        (genericOwner != nullptr && !genericOwner->genericParameters.empty()) ||
        !classArguments.empty() || !classValueArguments.empty() ||
        !snapshot.typeArguments.empty() || !snapshot.valueArguments.empty();
    if (!concreteInstance) {
      return nullptr;
    }
    const PhaseTimeScope timeScope("hir-instance-analysis",
                                   declaration->qualifiedName);
    auto analysis = std::make_unique<SemanticInstanceAnalysis>(
        instanceProvider->analyzeFunctionInstance(
            declaration->id, classArguments, classValueArguments,
            snapshot.typeArguments, snapshot.valueArguments));
    lifecycleValid =
        lifecycleValid && analysis->model.verifySourceDebug().empty();
    retainInstanceSymbols(analysis->model);
    if (appendInstanceDiagnostics(std::move(analysis->diagnostics),
                                  snapshot.instantiationSite,
                                  functionDiscoveryDepths[id - 1].origin))
      failedFunctionAnalyses.insert(id);
    SemanticInstanceAnalysis *result = analysis.get();
    functionAnalyses.emplace(id, std::move(analysis));
    return result;
  }

  [[nodiscard]] SemanticInstanceAnalysis *
  ensureConstructorAnalysis(HirConstructorInstanceId id) {
    if (id == 0 || id > output.program.constructors.size()) {
      return nullptr;
    }
    if (const auto found = constructorAnalyses.find(id);
        found != constructorAnalyses.end()) {
      return found->second.get();
    }
    const HirConstructorInstance &snapshot =
        output.program.constructors[id - 1];
    if (snapshot.generatedDefault)
      return nullptr;
    if (snapshot.owner == 0 || snapshot.owner > output.program.classes.size()) {
      return nullptr;
    }
    const HirClassInstance &owner = output.program.classes[snapshot.owner - 1];
    const PhaseTimeScope timeScope("hir-instance-analysis", "constructor");
    auto analysis = std::make_unique<SemanticInstanceAnalysis>(
        instanceProvider->analyzeConstructorInstance(
            snapshot.declaration, owner.typeArguments, owner.valueArguments,
            snapshot.typeArguments, snapshot.valueArguments));
    lifecycleValid =
        lifecycleValid && analysis->model.verifySourceDebug().empty();
    retainInstanceSymbols(analysis->model);
    appendInstanceDiagnostics(std::move(analysis->diagnostics),
                              snapshot.instantiationSite,
                              constructorDiscoveryDepths[id - 1].origin);
    SemanticInstanceAnalysis *result = analysis.get();
    constructorAnalyses.emplace(id, std::move(analysis));
    return result;
  }

  // Who calls an instance needs no more of it than its default arguments. The
  // rest of it can be omitted.
  template <typename Analyses, typename Analyze, typename Ensure>
  const SemanticModel &defaultsOf(
      const Analyses &complete, std::size_t id,
      std::unordered_map<std::size_t, std::unique_ptr<SemanticInstanceAnalysis>>
          &alone,
      Analyze analyze, Ensure ensure) {
    if (const auto found = complete.find(id); found != complete.end())
      return found->second->model;
    if (const auto found = alone.find(id); found != alone.end())
      return found->second->model;
    // The whole instance reports what is wrong with them.
    if (auto defaults = analyze(); defaults && defaults->diagnostics.empty()) {
      lifecycleValid =
          lifecycleValid && defaults->model.verifySourceDebug().empty();
      retainInstanceSymbols(defaults->model);
      return alone
          .emplace(id, std::make_unique<SemanticInstanceAnalysis>(
                           *std::move(defaults)))
          .first->second->model;
    }
    const SemanticInstanceAnalysis *whole = ensure();
    return whole ? whole->model : *baseModel;
  }

  const SemanticModel &functionDefaults(HirFunctionInstanceId id) {
    const HirFunctionInstance &snapshot = output.program.functions[id - 1];
    return defaultsOf(
        functionAnalyses, id, functionDefaultAnalyses,
        [&]() -> std::optional<SemanticInstanceAnalysis> {
          static const std::vector<SemanticType> noTypes;
          static const std::vector<CompileTimeValue> noValues;
          const auto *owner = snapshot.owner
                                  ? &output.program.classes[*snapshot.owner - 1]
                                  : nullptr;
          return instanceProvider->analyzeFunctionDefaults(
              snapshot.declaration, owner ? owner->typeArguments : noTypes,
              owner ? owner->valueArguments : noValues, snapshot.typeArguments,
              snapshot.valueArguments);
        },
        [&] { return ensureFunctionAnalysis(id); });
  }

  const SemanticModel &constructorDefaults(HirConstructorInstanceId id) {
    if (id == 0 || id > output.program.constructors.size())
      return *baseModel;
    const HirConstructorInstance &snapshot =
        output.program.constructors[id - 1];
    return defaultsOf(
        constructorAnalyses, id, constructorDefaultAnalyses,
        [&]() -> std::optional<SemanticInstanceAnalysis> {
          if (snapshot.generatedDefault || snapshot.owner == 0)
            return std::nullopt;
          const auto &owner = output.program.classes[snapshot.owner - 1];
          return instanceProvider->analyzeConstructorDefaults(
              snapshot.declaration, owner.typeArguments, owner.valueArguments,
              snapshot.typeArguments, snapshot.valueArguments);
        },
        [&] { return ensureConstructorAnalysis(id); });
  }

  // Whether `type` names only compiler-trusted classes and enums (see
  // `HirLoweringScope::omitLibraryOnlyBodies`). Mirrors the instance-reuse
  // eligibility of semantic analysis: no lambda, function item, open
  // parameter or symbolic value can appear.
  [[nodiscard]] bool trustedOnlyType(const SemanticType &type) const {
    if (type.genericParameterId != 0 || type.functionId != 0 ||
        type.lambdaId != 0 || type.arrayLengthParameterId != 0)
      return false;
    switch (type.kind) {
    case SemanticType::Unknown:
    case SemanticType::TypeParameter:
    case SemanticType::TypeName:
    case SemanticType::FunctionItem:
    case SemanticType::Lambda:
      return false;
    case SemanticType::TypePack:
      if (!type.concretePack)
        return false;
      break;
    case SemanticType::Class: {
      const ClassTypeInfo *info = baseModel->findClassType(type.classId);
      if (info == nullptr || !trustedUnits.contains(info->sourceUnit))
        return false;
      break;
    }
    case SemanticType::Enum: {
      const EnumTypeInfo *info = baseModel->findEnumType(type.enumId);
      if (info == nullptr || !trustedUnits.contains(info->sourceUnit))
        return false;
      break;
    }
    default:
      break;
    }
    if (!trustedOnlyValues(type.valueArguments))
      return false;
    return std::all_of(type.arguments.begin(), type.arguments.end(),
                       [&](const SemanticType &argument) {
                         return trustedOnlyType(argument);
                       });
  }

  [[nodiscard]] static bool
  trustedOnlyValues(const std::vector<CompileTimeValue> &values) {
    return std::all_of(values.begin(), values.end(), [](const auto &value) {
      return value.kind == CompileTimeValue::UInt64 && !value.expression;
    });
  }

  // Whether an instance of a declaration from `unit` with these arguments is
  // library-only, so its body is omitted under `omitLibraryOnlyBodies`.
  [[nodiscard]] bool
  omitInstanceBody(SourceUnitId unit,
                   const std::vector<SemanticType> &classTypeArguments,
                   const std::vector<CompileTimeValue> &classValueArguments,
                   const std::vector<SemanticType> &typeArguments,
                   const std::vector<CompileTimeValue> &valueArguments) const {
    if (!omitLibraryOnlyBodies || !trustedUnits.contains(unit))
      return false;
    if (!trustedOnlyValues(classValueArguments) ||
        !trustedOnlyValues(valueArguments))
      return false;
    for (const auto *types : {&classTypeArguments, &typeArguments})
      for (const SemanticType &type : *types)
        if (!trustedOnlyType(type))
          return false;
    return true;
  }

  // Concrete discovery needs the selected primary body's facts. Bounded
  // analysis may have deferred that body: the provider completes it in the
  // base model when it can (late demand), and otherwise HIR stays invalid and
  // reports it as a semantic request for a fresh analysis. Late demand only
  // appends records and fills the selected function's own facts; HIR holds
  // base records through node-stable lookups, never across a provider call by
  // vector position.
  bool requirePrimaryBody(const FunctionInfo &function) {
    const FunctionDecl *body = function.bodyDeclaration();
    if (body == nullptr || body->body() == nullptr ||
        baseModel->hasAnalyzedFunctionBody(*body))
      return true;
    if (instanceProvider->analyzeDemandedPrimaryBody(*body) &&
        baseModel->hasAnalyzedFunctionBody(*body))
      return true;
    auto &requests = output.requiredSemanticBodies;
    if (std::find(requests.begin(), requests.end(), body) == requests.end())
      requests.push_back(body);
    return false;
  }

  // A callee outside the completed constant closure keeps a canonical
  // declaration body: one binding per parameter, with the instance's exact
  // concrete type, and no statements. Neither its semantic body facts nor a
  // concrete reanalysis are needed, because evaluation never enters it.
  // The functions HIR publishes an ownerless text contract for (see the
  // matching validation in hir_model.cpp).
  static bool textContract(const HirFunctionInstance &function) {
    return std::ranges::any_of(function.parameterTypes,
                               [](const SemanticType &type) {
                                 return type.kind == SemanticType::StringView ||
                                        type.kind == SemanticType::CString;
                               }) ||
           !function.publishedTextFields.empty();
  }

  template <typename Declaration>
  [[nodiscard]] static bool editedSince(const CheckedPackageEntries &entries,
                                        const Declaration &declaration) {
    return entries.edited.contains(
        {declaration.name().source.text(), declaration.name().position});
  }

  // A function edited since the previous build may be reached only from
  // functions that are bound to that build.
  void seedEditedFunctions(const StmtList &declarations,
                           const CheckedPackageEntries &entries) {
    for (const StmtPtr &statement : declarations) {
      if (const auto *space = stmtAs<NamespaceDecl>(statement.get())) {
        seedEditedFunctions(space->declarations(), entries);
      } else if (const auto *conditional =
                     stmtAs<ConditionalStmt>(statement.get())) {
        if (const auto *branch = conditional->activeBranch(target))
          seedEditedFunctions(*branch, entries);
      } else if (const auto *owner = stmtAs<ClassDecl>(statement.get())) {
        if (owner->genericParameters().empty() &&
            owner->genericArgumentPatterns().empty() &&
            !owner->isExactSpecialization())
          seedEditedFunctions(owner->members(), entries);
      } else if (const auto *function = stmtAs<FunctionDecl>(statement.get())) {
        const FunctionInfo *info = baseModel->findFunction(*function);
        if (info && editedSince(entries, *function)) {
          const DemandScope root(*this, DemandRoot::Kind::EditedDeclaration,
                                 statement->extent());
          seedSignature(*info);
          if (function->isConsteval() || !info->genericParameters.empty())
            continue;
          (void)enqueueFunction(*info, {}, {}, {}, {}, info->returnType,
                                info->parameterTypes);
        }
      } else if (const auto *constructor =
                     stmtAs<ConstructorDecl>(statement.get())) {
        const ConstructorInfo *info = baseModel->findConstructor(*constructor);
        if (info && editedSince(entries, *constructor)) {
          {
            const DemandScope root(*this, DemandRoot::Kind::EditedDeclaration,
                                   statement->extent());
            seedSignature(*info);
          }
          // Only what constructs an object demands its constructor.
          const DemandScope root(*this, DemandRoot::Kind::Requested);
          seedPackageConstructor(*constructor, *info, true);
        }
      } else if (const auto *destructor =
                     stmtAs<DestructorDecl>(statement.get())) {
        const DestructorInfo *info = baseModel->findDestructor(*destructor);
        if (info && editedSince(entries, *destructor)) {
          const DemandScope root(*this, DemandRoot::Kind::Requested);
          (void)enqueueClass(SemanticType::classType(info->owner));
        }
      }
    }
  }

  // A name can lead to another declaration than it did. The caller compares
  // the identities of what was lowered, and finds the rest another way.
  void seedRequestedInstances(const Program &source,
                              const CheckedPackageEntries &entries) {
    if (!entries.requested || entries.requested->rows.empty())
      return;
    requested.emplace(entries.requested,
                      DeclarationNames(*baseModel, source, target));
    for (const auto &row : entries.requested->rows)
      requested->rows.push_back(&row);
    seedRequested();
  }

  // One that names a lambda has to wait until the lambda's creator is lowered,
  // which can be such an instance too.
  void seedRequestedClosures() {
    while (requested && !requested->rows.empty() &&
           (requested->lambdas != output.program.lambdas.size() ||
            declareLambdas())) {
      auto &keys = instanceKeys();
      for (; requested->lambdas != output.program.lambdas.size();
           ++requested->lambdas) {
        const auto &lambda = output.program.lambdas[requested->lambdas];
        if (auto identity = keys.lambdaIdentity(lambda.id); !identity.empty())
          requested->closures.try_emplace(std::move(identity), lambda.type);
      }
      seedRequested();
      processPendingInstances();
    }
  }

  // Give the lambdas of functions that nothing redoes the types that they had.
  // The caller compares what they are called and their contracts.
  bool declareLambdas() {
    const auto &known = packageGraph->checkedLambdas();
    if (!known)
      return false;
    const auto before = output.program.lambdas.size();
    for (const auto &row : known->declared) {
      if (requested->closures.contains(row->identity))
        continue;
      const auto read = [&](InstanceRequestTable::Index at) {
        return readInstanceRequest(known->results, at, requested->names,
                                   requested->closures);
      };
      const auto call = read(row->call);
      if (!call || call->types.size() != row->modes.size() ||
          call->parameterTypes.size() != row->inferred.size() ||
          call->types.size() != row->written.ownerless.size())
        continue;
      std::vector<SemanticType> types;
      std::vector<CompileTimeValue> values;
      if (row->given.size() > call->types.size()) {
        const auto around = read(row->given.back());
        if (!around)
          continue;
        types = around->types;
        values = around->values;
      }
      if (types.size() < row->classTypes || values.size() < row->classValues)
        continue;
      const auto type = types.begin() + std::ptrdiff_t(row->classTypes);
      const auto value = values.begin() + std::ptrdiff_t(row->classValues);
      LambdaInfo info{
          .inferredParameters = row->inferred,
          .type = SemanticType::lambdaType(
              0, call->returnType, call->parameterTypes, call->types,
              {types.begin(), type}, {type, types.end()},
              {values.begin(), value}, {value, values.end()}),
          .returnType = call->returnType,
          .parameterTypes = call->parameterTypes,
          .capability = row->capability,
          .returnBorrowOrigin = row->returnBorrowOrigin,
          .returnBorrowParameter = row->returnBorrowParameter,
          .returnBorrowAccess = row->returnBorrowAccess,
          .written = std::make_shared<const WrittenLambda>(row->written),
          .kept = row,
          .rawAccessFree = row->rawAccessFree,
          .capturedText = row->capturedText};
      for (std::size_t at = 0; at < call->types.size(); ++at)
        info.captures.push_back({.type = call->types[at],
                                 .mode = row->modes[at],
                                 .ownerlessText = row->written.ownerless[at]});
      if (auto declared = instanceProvider->declareLambda(std::move(info));
          declared.info)
        lowerDeclaredLambda(*declared.info, std::move(declared.parameters));
    }
    return output.program.lambdas.size() != before;
  }

  void lowerDeclaredLambda(const LambdaInfo &info,
                           std::vector<BindingInfo> bindings) {
    const DemandScope root(*this, DemandRoot::Kind::Requested);
    const HirLambdaId id = output.program.lambdas.size() + 1;
    programLambdaTargets[info.id].emplace_back(info.type, id);
    output.program.lambdas.push_back({.id = id});
    (void)demand(DemandKind::Lambda, id);
    const DemandScope scope(*this, DemandKind::Lambda, id);
    (void)enqueueClass(info.returnType);
    HirBody body;
    std::vector<HirBindingId> parameters;
    for (auto &binding : bindings) {
      (void)enqueueClass(binding.type);
      parameters.push_back(nextBindingId++);
      body.bindings.push_back(
          {.id = parameters.back(), .info = std::move(binding)});
    }
    std::vector<bool> cleanup;
    for (const auto &capture : info.captures) {
      (void)enqueueClass(capture.type);
      cleanup.push_back(
          instanceProvider->requiresActiveCleanupFor(capture.type));
    }
    if (!bindApplicationLambda(id, *info.kept))
      lifecycleValid = false;
    output.program.lambdas[id - 1] = {
        .id = id,
        .declaration = info.id,
        .type = info.type,
        .returnType = info.returnType,
        .parameterTypes = info.parameterTypes,
        .parameterBindings = std::move(parameters),
        .captures = info.captures,
        .capability = info.capability,
        .captureRequiresActiveCleanup = std::move(cleanup),
        .traits = info.traits,
        .lifecycleBoundBorrowCarrier =
            instanceProvider->lifecycleBoundBorrowCarrierFor(info.type),
        .returnBorrowOrigin = info.returnBorrowOrigin,
        .returnBorrowParameter = info.returnBorrowParameter,
        .returnBorrowAccess = info.returnBorrowAccess,
        .body = std::move(body),
        .bodyOmitted = true,
        .code = info.kept->code};
    output.program.lambdaChecks_.emplace(
        id, std::make_shared<const LambdaInfo>(info));
    completeBody(MirBodyKind::Lambda, id);
  }

  void seedRequested() {
    const DemandScope root(*this, DemandRoot::Kind::Requested);
    std::erase_if(requested->rows, [&](const auto *row) {
      const Stmt *body = requested->names.at(row->place);
      // Only a generated constructor is written nowhere.
      const bool generated = row->place.first.empty();
      auto instance =
          body || generated
              ? readInstanceRequest(requested->table->table, row->request,
                                    requested->names, requested->closures)
              : std::nullopt;
      if (!instance)
        return !body && !generated;
      if (generated) {
        (void)enqueueConstructor(
            {.constructedType = instance->owner, .generatedDefault = true});
        return true;
      }
      if (const auto *function = stmtAs<FunctionDecl>(body))
        instance->source = function;
      else if (const auto *constructor = stmtAs<ConstructorDecl>(body))
        instance->source = constructor;
      else if (const auto *destructor = stmtAs<DestructorDecl>(body))
        instance->source = destructor;
      enqueueInstance(*instance);
      return true;
    });
  }

  // The recorded contract of an instance has what its body added. Its body is
  // not checked here, but whatever makes the same contract is what it added:
  // mostly nothing, or what the body of the declaration adds.
  void matchBodyFacts(HirFunctionInstance &function,
                      const FunctionInfo &declaration,
                      const FunctionInfo &concrete, const SourceUnit &unit) {
    setSignature(function, concrete);
    if (std::ranges::none_of(unit.packageEntries, [](const auto &entries) {
          return entries->application;
        }))
      return;
    setBodyFacts(function, concrete);
    const auto contract = applicationContract(instanceKeys(), function);
    if (std::ranges::none_of(unit.packageEntries, [&](const auto &entries) {
          return entries->application && entries->symbols.contains(contract);
        }))
      setBodyFacts(function, declaration);
  }

  void lowerSignatureOnlyFunction(std::size_t index,
                                  const FunctionInfo &declaration) {
    const FunctionDecl *source = declaration.bodyDeclaration() != nullptr
                                     ? declaration.bodyDeclaration()
                                     : declaration.declaration;
    lowerSignatureOnly(output.program.functions[index], source->parameters());
  }

  template <class Instance>
  bool lowerSignatureOnly(Instance &instance,
                          const std::vector<Parameter> &parameters) {
    const std::vector<SemanticType> &concrete = instance.parameterTypes;
    HirBody body;
    std::vector<HirBindingId> parameterBindings;
    std::size_t next = 0;
    for (const Parameter &parameter : parameters) {
      const BindingInfo *info = baseModel->findBinding(parameter);
      BindingInfo binding =
          info == nullptr ? makeBindingInfo(SemanticType::Unknown) : *info;
      if (parameter.pack) {
        binding.type = SemanticType::concreteTypePack(
            binding.type.genericParameterId,
            std::vector<SemanticType>(concrete.begin() + next, concrete.end()));
        next = concrete.size();
      } else if (next < concrete.size()) {
        binding.type = concrete[next++];
      } else {
        lifecycleValid = false;
        return false;
      }
      const HirBindingId id = nextBindingId++;
      body.bindings.push_back(
          {.id = id, .parameter = &parameter, .info = std::move(binding)});
      parameterBindings.push_back(id);
    }
    if (next != concrete.size()) {
      lifecycleValid = false;
      return false;
    }
    instance.body = std::move(body);
    instance.parameterBindings = std::move(parameterBindings);
    return true;
  }

  // The row that says what callers of an entry must observe.
  static std::optional<RegionRelations>
  relationsRow(const CheckedPackageEntries &entries, const std::string &name) {
    const auto row = entries.relations.find(name);
    return row == entries.relations.end() ? std::nullopt
                                          : std::optional(row->second);
  }

  PackageInstanceKeys &instanceKeys() {
    if (!packageKeys)
      packageKeys = std::make_unique<PackageInstanceKeys>(
          *baseModel, output.program,
          std::ranges::any_of(
              packageGraph->sourceUnits(), [](const auto &unit) {
                return std::ranges::any_of(
                    unit.packageEntries,
                    [](const auto &entry) { return entry->application; });
              }));
    return *packageKeys;
  }
  // The body names the lambdas that it creates.
  void completeBody(MirBodyKind kind, std::size_t id) {
    if (packageKeys)
      packageKeys->learn(kind, id);
  }

  // The program storage that a function of the previous build uses.
  bool applicationStorageOf(const CheckedPackageEntries &entries,
                            const std::string &symbol, HirPackageEntry &entry) {
    const auto rows = entries.accesses.find(symbol);
    if (rows == entries.accesses.end())
      return true;
    if (!applicationNames)
      applicationNames.emplace(*baseModel, *packageGraph);
    auto accesses = applicationNames->read(rows->second);
    if (accesses)
      entry.storage = std::move(*accesses);
    return accesses.has_value();
  }

  // The package entry that defines a constructor or destructor instance.
  // `symbol` names the instance within one package's scope.
  template <class Instance, class Symbol>
  std::optional<HirPackageEntry> packageLifecycle(const Instance &instance,
                                                  Symbol symbol) {
    const auto *unit =
        packageGraph ? packageGraph->findUnit(instance.sourceUnit) : nullptr;
    if (!unit)
      return std::nullopt;
    for (const auto &entries : unit->packageEntries) {
      const auto name = symbol(instanceKeys(), entries->scope);
      if (name.empty() || !entries->symbols.contains(name))
        continue;
      if (entries->application && instance.source &&
          editedSince(*entries, *instance.source))
        break;
      return packageEntry(entries, name);
    }
    return std::nullopt;
  }

  std::optional<HirPackageEntry>
  packageEntry(const std::shared_ptr<const CheckedPackageEntries> &entries,
               const std::string &name) {
    HirPackageEntry entry{entries, {}, {}};
    entry.mayRaise = !entries->unfailing.contains(name);
    entry.relations = relationsRow(*entries, name);
    if (const auto retention = entries->retentions.find(name);
        retention != entries->retentions.end()) {
      auto record = entries->application
                        ? applicationStatics.record(*baseModel, *packageGraph,
                                                    retention->second)
                        : std::optional(retention->second);
      if (!record)
        return std::nullopt;
      entry.retention = *std::move(record);
    }
    if (entries->storage.contains(name) ||
        !applicationStorageOf(*entries, name, entry))
      return std::nullopt;
    return entry;
  }

  // Leave a lambda as a declaration that the application's previous build
  // checked in the same function. The driver compares what it is called.
  bool bindApplicationLambda(HirLambdaId id, const CheckedLambda &kept) {
    if (packageGraph)
      for (const auto &unit : packageGraph->sourceUnits())
        for (const auto &entries : unit.packageEntries)
          if (entries->application) {
            if (!entries->symbols.contains(kept.contract))
              return false;
            auto entry = packageEntry(entries, kept.contract);
            if (entry)
              output.program.packageLambdas_.emplace(id, *std::move(entry));
            return entry.has_value();
          }
    return false;
  }

  // Leave a constructor or destructor instance as a declaration if a package
  // defines it, as processFunction does for a function.
  bool bindPackageConstructor(std::size_t index) {
    auto &instance = output.program.constructors[index];
    auto entry =
        packageLifecycle(instance, [&](auto &keys, const std::string &scope) {
          return keys.constructor(scope, instance.id);
        });
    static const std::vector<Parameter> none;
    if (!entry ||
        !lowerSignatureOnly(
            instance, instance.source ? instance.source->parameters() : none))
      return false;
    instance.bodyOmitted = true;
    output.program.packageConstructors_.emplace(instance.id, *std::move(entry));
    return true;
  }

  bool bindPackageDestructor(std::size_t index) {
    auto &instance = output.program.destructors[index];
    auto entry =
        packageLifecycle(instance, [&](auto &keys, const std::string &scope) {
          return keys.destructor(scope, instance.id);
        });
    if (!entry)
      return false;
    instance.bodyOmitted = true;
    output.program.packageDestructors_.emplace(instance.id, *std::move(entry));
    return true;
  }

  // Whether the package says what callers read from this body, in a row of
  // the file that holds it.
  [[nodiscard]] bool checkedInPackage(const SourceUnit &unit,
                                      const FunctionInfo &function,
                                      const FunctionDecl *body) const {
    if (!body)
      return false;
    const auto *home =
        function.definition == body
            ? packageGraph->findUnit(
                  packageGraph->sourceUnitForPath(body->name().source.text()))
            : &unit;
    return home && home->checkedFunctions &&
           home->checkedFunctions->contains(body->name().position);
  }

  // Whether the declaration of a function states all that its body adds: this
  // build checked the body, or the last one did and it added nothing.
  [[nodiscard]] bool bodyFactsKnown(const FunctionDecl &body) const {
    if (baseModel->hasAnalyzedFunctionBody(body))
      return true;
    const auto *unit = packageGraph->findUnit(
        packageGraph->sourceUnitForPath(body.name().source.text()));
    return unit && unit->recordedChecks && !body.name().generated &&
           body.name().expansion == 0 &&
           unit->recordedChecks->contains(body.name().position);
  }

  // What a function promises about the callables it receives, and how its body
  // uses them unless the program omits it.
  std::vector<HirCallableParameter>
  callableParametersOf(const HirFunctionInstance &snapshot,
                       const FunctionInfo &declaration,
                       const std::vector<SemanticType> &classArguments,
                       const std::vector<CompileTimeValue> &classValueArguments,
                       const SemanticModel *model, HirBody *body) {
    std::vector<HirCallableParameter> callableParameters;
    callableParameters.reserve(declaration.callableParameters.size());
    for (const CallableParameterContract &parameter :
         declaration.instantiatedCallableParameters(snapshot.parameterTypes)) {
      if (parameter.parameterIndex >= snapshot.parameterTypes.size() ||
          (parameter.boundary == CallableBoundary::Owned &&
           (!parameter.ownedTransport ||
            parameter.ownedTransport->kind !=
                CallableOwnedTransportKind::ThreadTask) &&
           !containsLambdaType(
               snapshot.parameterTypes[parameter.parameterIndex]))) {
        continue;
      }
      HirCallableParameter lowered{
          .parameterIndex = parameter.parameterIndex,
          .callableType = snapshot.parameterTypes[parameter.parameterIndex],
          .access = parameter.access,
          .boundary = parameter.boundary,
          .ownedTransport = parameter.ownedTransport};
      if (lowered.ownedTransport) {
        if (lowered.ownedTransport->kind == CallableOwnedTransportKind::Value) {
          lowered.ownedTransport->destinationType = lowered.callableType;
        } else if (lowered.ownedTransport->kind !=
                   CallableOwnedTransportKind::ThreadTask) {
          lowered.ownedTransport->destinationType = snapshot.returnType;
        } else if (declaration.ownerClass != 0) {
          const ClassTypeInfo *owner =
              baseModel->findClassType(declaration.ownerClass);
          if (owner != nullptr) {
            lowered.ownedTransport->destinationType = substitute(
                lowered.ownedTransport->destinationType,
                classSubstitution(*owner, classArguments, classValueArguments));
          }
        }
      }
      if (!body) {
        // Its calls are part of the body that this program omits.
        callableParameters.emplace_back(std::move(lowered));
        continue;
      }
      lowered.signatures.reserve(parameter.signatures.size());
      for (const CallableSignatureRequirement &signature :
           parameter.signatures) {
        HirCallableSignature concrete{
            .source = signature.source,
            .returnType = signature.returnType,
            .parameterTypes = signature.parameterTypes,
            .requiredCapability = signature.capability};
        if (signature.source != nullptr) {
          if (const ResolvedLambdaCallInfo *resolved =
                  model->findLambdaCall(*signature.source)) {
            concrete.returnType = resolved->returnType;
            concrete.parameterTypes = resolved->parameterTypes;
            concrete.selectedCapability = resolved->capability;
          } else if (const ResolvedOperatorInfo *resolved =
                         model->findOperator(*signature.source)) {
            concrete.returnType = resolved->returnType;
            concrete.parameterTypes = resolved->parameterTypes;
            concrete.selectedCapability = resolved->capability;
          } else if (const ResolvedCallInfo *resolved =
                         model->findCall(*signature.source);
                     resolved != nullptr &&
                     (resolved->nativeCalleeType ||
                      model->typeOf(*signature.source->callee())
                          .hasFunctionItemShape())) {
            concrete.returnType = resolved->returnType;
            concrete.parameterTypes = resolved->parameterTypes;
            concrete.selectedCapability = CallableInvocationCapability::Read;
          }
          const auto value =
              std::find_if(body->values.begin(), body->values.end(),
                           [&](const HirValue &candidate) {
                             return candidate.source == signature.source;
                           });
          if (value != body->values.end()) {
            concrete.functionTarget = value->functionTarget;
            if (value->writtenUse && concrete.functionTarget &&
                lowered.callableType.kind == SemanticType::FunctionItem)
              value->writtenUse->functionItemParameter = true;
            concrete.lambdaTarget = value->lambdaTarget;
            if (value->nativeCalleeType)
              concrete.nativeCalleeType = *value->nativeCalleeType;
          }
        }
        lowered.signatures.emplace_back(std::move(concrete));
      }
      lowered.forwardings.reserve(parameter.forwardings.size());
      for (const CallableForwardingRequirement &forwarding :
           parameter.forwardings) {
        HirCallableForwarding concrete{.source = forwarding.source,
                                       .parameterIndex =
                                           forwarding.parameterIndex};
        if (forwarding.source != nullptr) {
          const auto value =
              std::find_if(body->values.begin(), body->values.end(),
                           [&](const HirValue &candidate) {
                             return candidate.source == forwarding.source;
                           });
          if (value != body->values.end()) {
            concrete.functionTarget = value->functionTarget;
          }
        }
        const bool duplicate = std::any_of(
            lowered.forwardings.begin(), lowered.forwardings.end(),
            [&](const HirCallableForwarding &existing) {
              return existing.parameterIndex == concrete.parameterIndex &&
                     existing.functionTarget == concrete.functionTarget;
            });
        if (!duplicate) {
          lowered.forwardings.emplace_back(std::move(concrete));
        }
      }
      callableParameters.emplace_back(std::move(lowered));
    }
    std::sort(callableParameters.begin(), callableParameters.end(),
              [](const HirCallableParameter &left,
                 const HirCallableParameter &right) {
                return left.parameterIndex < right.parameterIndex;
              });
    return callableParameters;
  }

  // What an instance's signature says that its result borrows.
  static void setSignature(HirFunctionInstance &function,
                           const FunctionInfo &concrete) {
    function.returnBorrowOrigin = concrete.returnBorrowOrigin;
    function.explicitReturnBorrowOrigin = concrete.explicitReturnBorrowOrigin;
    function.returnBorrowParameter = concrete.returnBorrowParameter;
    function.returnBorrowParameters = concrete.returnBorrowParameters;
    function.returnBorrowFields = concrete.returnBorrowFields;
    function.completeReturnBorrow = concrete.completeReturnBorrow;
    function.returnBorrowAccess = concrete.returnBorrowAccess;
    function.returnBorrowPlace = concrete.returnBorrowPlace;
  }

  // What checking an instance's body adds to its signature.
  static void setBodyFacts(HirFunctionInstance &function,
                           const FunctionInfo &concrete) {
    function.publishedTextFields = concrete.publishedTextFields;
    function.dependentTextReturn = concrete.dependentTextReturn;
    function.restoresReferenceResult = concrete.restoresReferenceResult;
    function.restoredBorrowFields = concrete.restoredBorrowFields;
    function.ownedPointeeProjection = concrete.ownedPointeeProjection;
  }

  void processFunction(std::size_t index) {
    const DemandScope demandScope(*this, DemandKind::Function, index + 1);
    if (const auto owner = output.program.functions[index].owner)
      (void)demand(DemandKind::Class, *owner);
    struct Count {
      bool restored = false;
      ~Count() {
        if (!restored)
          countWork(WorkKind::HirFunction);
      }
    } count;
    const HirFunctionInstance snapshot = output.program.functions[index];
    if (std::find(constantUnavailableFunctions.begin(),
                  constantUnavailableFunctions.end(),
                  snapshot.id) != constantUnavailableFunctions.end()) {
      if (const FunctionInfo *declaration =
              baseModel->findFunction(snapshot.declaration);
          declaration != nullptr && declaration->declaration != nullptr)
        lowerSignatureOnlyFunction(index, *declaration);
      else
        lifecycleValid = false;
      return;
    }
    const FunctionInfo *declaration =
        baseModel->findFunction(snapshot.declaration);
    if (declaration == nullptr || declaration->declaration == nullptr) {
      return;
    }
    if (packageGraph &&
        (!packageSources || !packageSources->contains(snapshot.source)) &&
        (!packageSourcePlaces || packageSourcePlaces->empty() ||
         !snapshot.source ||
         !packageSourcePlaces->contains({snapshot.source->name().source.text(),
                                         snapshot.source->name().position}))) {
      const auto *unit = packageGraph->findUnit(snapshot.sourceUnit);
      const bool checked =
          unit && (packageGraph->isCompilerTrusted(unit->id) ||
                   !unit->verifiedPackageBodies ||
                   (snapshot.source &&
                    baseModel->hasAnalyzedFunctionBody(*snapshot.source)) ||
                   checkedInPackage(*unit, *declaration, snapshot.source));
      // The last build of the application can have checked what the package's
      // own build says nothing about.
      if (checked ||
          (unit && snapshot.source && bodyFactsKnown(*snapshot.source))) {
        // The declaration says it of open types. Its callers rely on what it
        // says of the instance's own.
        const auto *owner = snapshot.owner
                                ? &output.program.classes[*snapshot.owner - 1]
                                : nullptr;
        if (!unit->packageEntries.empty() &&
            (!snapshot.typeArguments.empty() ||
             !snapshot.valueArguments.empty() ||
             (owner && (!owner->typeArguments.empty() ||
                        !owner->valueArguments.empty())))) {
          static const std::vector<SemanticType> noTypes;
          static const std::vector<CompileTimeValue> noValues;
          if (const auto concrete = instanceProvider->functionInstanceSignature(
                  declaration->id, owner ? owner->typeArguments : noTypes,
                  owner ? owner->valueArguments : noValues,
                  snapshot.typeArguments, snapshot.valueArguments))
            matchBodyFacts(output.program.functions[index], *declaration,
                           *concrete, *unit);
        }
        // What the last build compiled itself is what the code that is kept
        // calls. A package's copy does not promise as much: that it cannot
        // fail, or which part of a variable it uses.
        const bool own =
            std::ranges::any_of(unit->packageEntries, [&](const auto &entries) {
              return entries->application && !entries->symbols.empty() &&
                     entries->symbols.contains(
                         applicationContract(instanceKeys(), snapshot));
            });
        for (const auto &entries : unit->packageEntries) {
          if ((own || !checked) && !entries->application)
            continue;
          const auto symbol =
              entries->application
                  ? applicationContract(instanceKeys(), snapshot)
                  : instanceKeys().symbol(entries->scope, snapshot.id);
          if (symbol.empty() || !entries->symbols.contains(symbol))
            continue;
          auto relations = relationsRow(*entries, symbol);
          if (entries->application && snapshot.source &&
              editedSince(*entries, *snapshot.source))
            break;
          // A text contract is published with the proof the full lowering
          // attaches. Bind only when the declaration's facts are complete and
          // that proof describes this exact instance.
          std::optional<SemanticOwnerlessTextContractProof> textProof;
          if (const auto &row = output.program.functions[index];
              entries->application && textContract(row)) {
            // The record's contract names the text fields.
            textProof = baseModel->recordedTextContractProof(
                *declaration->declaration, row.parameterTypes,
                row.publishedTextFields);
            if (!textProof)
              break;
          } else if (!entries->application &&
                     (textContract(row) ||
                      !declaration->publishedTextFields.empty())) {
            if (!snapshot.source || !bodyFactsKnown(*snapshot.source))
              break;
            textProof = baseModel->ownerlessTextContractProof(
                *declaration->declaration);
            std::vector<SemanticType> proofParameters;
            if (textProof)
              for (SemanticType parameter : textProof->parameters())
                SemanticType::appendExpandedArgument(proofParameters,
                                                     std::move(parameter));
            if (!textProof ||
                proofParameters !=
                    output.program.functions[index].parameterTypes)
              break;
          }
          HirPackageEntry entry{entries, {}, {}};
          entry.relations = std::move(relations);
          entry.mayRaise = !entries->unfailing.contains(symbol);
          if (const auto retention = entries->retentions.find(symbol);
              retention != entries->retentions.end()) {
            auto record =
                entries->application
                    ? applicationStatics.record(*baseModel, *packageGraph,
                                                retention->second)
                    : std::optional(retention->second);
            if (!record)
              continue;
            entry.retention = *std::move(record);
          }
          if (!applicationStorageOf(*entries, symbol, entry))
            continue;
          if (auto effects = entries->storage.find(symbol);
              effects != entries->storage.end()) {
            // A missing or ambiguous storage root requires the original source
            // body.
            if (!packageRoots) {
              packageRoots.emplace();
              for (const auto &s : baseModel->database().symbols()) {
                if (s.kind != SymbolKind::GlobalVariable)
                  continue;
                auto name = packageStorageKey(*packageGraph, s);
                if (name.empty())
                  continue;
                auto [it, inserted] = packageRoots->emplace(name, s.id);
                if (!inserted)
                  it->second = 0;
              }
            }
            for (const auto &[key, write] : effects->second) {
              if (key == packageAnyStorage) {
                entry.storage.emplace_back();
                continue;
              }
              auto found = packageRoots->find(key);
              if (found == packageRoots->end() || !found->second)
                break;
              entry.storageNames.emplace(found->second, key);
              entry.storage.push_back(
                  {found->second,
                   write ? AccessMode::Mutable : AccessMode::ReadOnly});
            }
            if (entry.storage.size() != effects->second.size())
              continue;
          }
          lowerSignatureOnlyFunction(index, *declaration);
          auto &f = output.program.functions[index];
          f.bodyOmitted = true;
          if (entries->application) {
            static const std::vector<SemanticType> noTypes;
            static const std::vector<CompileTimeValue> noValues;
            const auto *owner =
                f.owner ? &output.program.classes[*f.owner - 1] : nullptr;
            f.callableParameters = callableParametersOf(
                f, *declaration, owner ? owner->typeArguments : noTypes,
                owner ? owner->valueArguments : noValues, baseModel, nullptr);
            if (const auto once = entries->once.find(symbol);
                once != entries->once.end())
              for (auto &parameter : f.callableParameters)
                parameter.once =
                    once->second.contains(parameter.parameterIndex);
          }
          if (textProof && !entries->application) {
            f.publishedTextFields = declaration->publishedTextFields;
            f.dependentTextReturn = declaration->dependentTextReturn;
          }
          if (textProof)
            f.ownerlessTextContractProof = std::move(textProof);
          output.program.packageEntries_.emplace(f.id, std::move(entry));
          return;
        }
      }
    }
    std::vector<SemanticType> classArguments;
    std::vector<CompileTimeValue> classValueArguments;
    if (snapshot.owner) {
      const HirClassInstance &owner =
          output.program.classes[*snapshot.owner - 1];
      classArguments = owner.typeArguments;
      classValueArguments = owner.valueArguments;
    }
    // An omitted body needs no primary facts of its own; a concrete instance
    // analysis below still requires them before it runs.
    const bool omitBody = omitInstanceBody(
        declaration->sourceUnit, classArguments, classValueArguments,
        snapshot.typeArguments, snapshot.valueArguments);
    if (!omitBody && !requirePrimaryBody(*declaration))
      return;
    const SemanticType enclosingReceiverType = currentReceiverType;
    const AccessMode enclosingReceiverAccess = currentReceiverAccess;
    const std::string enclosingSourceFunctionName = currentSourceFunctionName;
    currentSourceFunctionName = declaration->qualifiedName;
    if (snapshot.owner) {
      currentReceiverType = output.program.classes[*snapshot.owner - 1].type;
      currentReceiverAccess =
          receiverAllowsMutation(declaration->declaration->receiverMutability())
              ? AccessMode::Mutable
              : AccessMode::ReadOnly;
    }

    // Generic declarations are only enqueued after selection. An empty type
    // argument vector can therefore mean a concrete zero-element pack, not an
    // unresolved declaration; reanalyze it so the pack binding retains that
    // exact concrete-empty identity.
    const ClassTypeInfo *genericOwner =
        declaration->ownerClass == 0
            ? nullptr
            : baseModel->findClassType(declaration->ownerClass);
    const bool concreteInstance =
        !declaration->genericParameters.empty() ||
        (genericOwner != nullptr && !genericOwner->genericParameters.empty()) ||
        !classArguments.empty() || !classValueArguments.empty() ||
        !snapshot.typeArguments.empty() || !snapshot.valueArguments.empty();
    const SemanticModel *model = baseModel;
    if (concreteInstance) {
      SemanticInstanceAnalysis *analysis = ensureFunctionAnalysis(snapshot.id);
      // A concrete body whose reanalysis reported an error has no meaning to
      // lower. Its failed expressions keep no instance record, so lowering
      // would read the primary body's facts through the delta and admit
      // instances still naming this instance's own generic parameters.
      if (analysis == nullptr || failedFunctionAnalyses.contains(snapshot.id)) {
        lifecycleValid = false;
        currentReceiverType = enclosingReceiverType;
        currentReceiverAccess = enclosingReceiverAccess;
        currentSourceFunctionName = enclosingSourceFunctionName;
        return;
      }
      model = &analysis->model;
    }

    if (const FunctionInfo *concrete =
            model->findFunction(*declaration->declaration)) {
      auto &function = output.program.functions[index];
      setSignature(function, *concrete);
      setBodyFacts(function, *concrete);
      function.ownerlessTextContractProof =
          model->ownerlessTextContractProof(*concrete->declaration);
    }

    if (omitBody) {
      ++output.omittedInstanceBodies;
      // A signature-only instance: the facts recorded above and the
      // parameter bindings are what MIR declares and checks callers against.
      // Binding lowering can enqueue instances, so nothing holds a reference
      // into the instance vectors across it.
      HirBody signature;
      std::vector<HirBindingId> parameterBindings;
      for (const Parameter &parameter :
           declaration->bodyDeclaration()->parameters())
        parameterBindings.push_back(lowerBinding(parameter, *model, signature));
      output.program.functions[index].bodyOmitted = true;
      output.program.functions[index].body = std::move(signature);
      output.program.functions[index].parameterBindings =
          std::move(parameterBindings);
      currentReceiverType = enclosingReceiverType;
      currentReceiverAccess = enclosingReceiverAccess;
      currentSourceFunctionName = enclosingSourceFunctionName;
      return;
    }

    lambdaTargets.clear();
    HirBody body;
    const FunctionDecl *bodyDeclaration = declaration->bodyDeclaration();
    std::vector<HirBindingId> parameterBindings;
    parameterBindings.reserve(bodyDeclaration->parameters().size());
    for (const Parameter &parameter : bodyDeclaration->parameters()) {
      parameterBindings.push_back(lowerBinding(parameter, *model, body));
    }
    const BlockStmt *block = editedDeclaration == bodyDeclaration
                                 ? replacementBody
                                 : bodyDeclaration->body().get();
    if (auto reflected = model->reflectedBody(*bodyDeclaration)) {
      block = reflected.get();
      output.program.sourceStatementOwners_.push_back(std::move(reflected));
    }
    // A restored lowered body has no recorded discovery edges. The trace
    // request must observe lowering of this body even with reuse configured.
    if (!output.demands && reuse && block &&
        block == bodyDeclaration->body().get() && !constantExpression &&
        !constantClosure && !editedDeclaration &&
        snapshot.source == bodyDeclaration && !snapshot.owner) {
      count.restored = reuse->restoreHir(
          snapshot, *model, body, nextValueId, nextStatementId,
          {.snapshot = placeSnapshotId, .body = nextPlaceBodyId});
      if (count.restored) {
        ++nextPlaceBodyId;
        for (const auto &value : body.values)
          output.program.sourceValueIds[value.source].push_back(value.id);
        nextValueId += body.values.size();
        nextStatementId += body.statements.size();
      }
    }
    if (constantExpression &&
        snapshot.declaration == constantExpressionFunction) {
      // The compiler-owned staged entry has one return. The expression has
      // already been analyzed at its original source site.
      stagingOuterExpression = true;
      const auto result =
          lowerExpression(*constantExpression, *model, {}, {}, body);
      stagingOuterExpression = false;
      if (!result)
        lifecycleValid = false;
      body.roots.push_back(appendStatement(
          {.kind = HirStatementKind::Return,
           .source = bodyDeclaration->body()->statements().front().get(),
           .value = result},
          body));
    } else if (block && !count.restored) {
      body.roots = lowerStatements(block->statements(), *model, classArguments,
                                   classValueArguments, body);
    }
    if (!count.restored)
      finalizeLifetimes(body, *model);
    ensurePlaceDomain(body);
    auto callableParameters =
        callableParametersOf(snapshot, *declaration, classArguments,
                             classValueArguments, model, &body);
    if (bodyDeclaration->body())
      captureSourceDebug(SourceDebugBodyKind::Function, bodyDeclaration, *model,
                         body);
    // No more values are appended to this body. Release geometric growth
    // capacity before the completed HIR coexists with its MIR.
    body.values.shrink_to_fit();
    output.program.functions[index].body = std::move(body);
    output.program.functions[index].parameterBindings =
        std::move(parameterBindings);
    output.program.functions[index].callableParameters =
        std::move(callableParameters);
    completeBody(MirBodyKind::Function, index + 1);
    currentReceiverType = enclosingReceiverType;
    currentReceiverAccess = enclosingReceiverAccess;
    currentSourceFunctionName = enclosingSourceFunctionName;
  }

  void processConstructor(std::size_t index) {
    const DemandScope demandScope(*this, DemandKind::Constructor, index + 1);
    (void)demand(DemandKind::Class, output.program.constructors[index].owner);
    if (const auto unavailable =
            constantUnavailableConstructors.find(index + 1);
        unavailable != constantUnavailableConstructors.end()) {
      lowerSignatureOnly(output.program.constructors[index],
                         unavailable->second->parameters());
      return;
    }
    if (bindPackageConstructor(index))
      return;
    const HirConstructorInstance snapshot = output.program.constructors[index];
    const HirClassInstance owner = output.program.classes[snapshot.owner - 1];
    const std::vector<SemanticType> &classArguments = owner.typeArguments;
    const std::vector<CompileTimeValue> &classValueArguments =
        owner.valueArguments;
    const SemanticType enclosingReceiverType = currentReceiverType;
    const AccessMode enclosingReceiverAccess = currentReceiverAccess;
    const std::string enclosingSourceFunctionName = currentSourceFunctionName;
    const ClassTypeInfo *ownerInfo =
        baseModel->findClassType(owner.declaration);
    currentSourceFunctionName =
        (ownerInfo == nullptr ? std::string{} : ownerInfo->qualifiedName) +
        "::" +
        (snapshot.generatedDefault ? owner.source->name().lexeme
                                   : snapshot.source->name().lexeme);
    currentReceiverType = owner.type;
    currentReceiverAccess = AccessMode::Mutable;
    SemanticInstanceAnalysis *analysis =
        snapshot.generatedDefault ? nullptr
                                  : ensureConstructorAnalysis(snapshot.id);
    if (analysis == nullptr && !snapshot.generatedDefault) {
      lifecycleValid = false;
      currentReceiverType = enclosingReceiverType;
      currentReceiverAccess = enclosingReceiverAccess;
      currentSourceFunctionName = enclosingSourceFunctionName;
      return;
    }
    // A generated default constructor's initializers are verified against
    // its owner's fields (verifyHirProgramPlans), so it is always lowered.
    if (!snapshot.generatedDefault && ownerInfo != nullptr &&
        omitInstanceBody(ownerInfo->sourceUnit, classArguments,
                         classValueArguments, snapshot.typeArguments,
                         snapshot.valueArguments)) {
      ++output.omittedInstanceBodies;
      // A signature-only instance, as for functions: its complete borrow
      // summary and parameter bindings, without initializers or body.
      HirBody signature;
      std::vector<HirBindingId> parameterBindings;
      for (const Parameter &parameter : snapshot.source->parameters())
        parameterBindings.push_back(
            lowerBinding(parameter, analysis->model, signature));
      HirConstructorInstance &omitted = output.program.constructors[index];
      omitted.bodyOmitted = true;
      if (const auto *concrete =
              analysis->model.findConstructor(*snapshot.source))
        omitted.completeBorrow = concrete->completeBorrow;
      omitted.body = std::move(signature);
      omitted.parameterBindings = std::move(parameterBindings);
      currentReceiverType = enclosingReceiverType;
      currentReceiverAccess = enclosingReceiverAccess;
      currentSourceFunctionName = enclosingSourceFunctionName;
      return;
    }

    lambdaTargets.clear();
    HirBody body;
    std::vector<HirBindingId> parameterBindings;
    if (!snapshot.generatedDefault) {
      if (const auto *concrete =
              analysis->model.findConstructor(*snapshot.source))
        output.program.constructors[index].completeBorrow =
            concrete->completeBorrow;
      parameterBindings.reserve(snapshot.source->parameters().size());
      for (const Parameter &parameter : snapshot.source->parameters()) {
        parameterBindings.push_back(
            lowerBinding(parameter, analysis->model, body));
      }
    }
    std::vector<HirConstructorInitializer> initializers;
    std::vector<HirValueId> initializerValues;
    bool hasExplicitBase = false;
    if (!snapshot.generatedDefault) {
      for (const ConstructorInitializer &initializer :
           snapshot.source->initializers()) {
        HirConstructorInitializer lowered{.source = &initializer,
                                          .explicitArgumentCount =
                                              initializer.arguments.size()};
        const ResolvedConstructorInitializerInfo *resolved =
            analysis->model.findConstructorInitializer(initializer);
        if (resolved != nullptr) {
          lowered.kind = resolved->kind;
          lowered.targetType = resolved->targetType;
          lowered.field = resolved->field;
          lowered.storesReference = resolved->storesReference;
          lowered.borrowAccess = resolved->borrowAccess;
          lowered.generatedDefault = resolved->generatedDefault;
          lowered.ownedParameter = resolved->ownedParameter;
          if (resolved->kind == ConstructorInitializerTargetKind::Base) {
            hasExplicitBase = true;
            lowered.base = enqueueClass(resolved->targetType);
            const HirConstructorInstanceId target =
                enqueueConstructor(ResolvedConstructionInfo{
                    .constructor = resolved->constructor,
                    .declaration = resolved->declaration,
                    .constructedType = resolved->targetType,
                    .parameterTypes = resolved->parameterTypes,
                    .defaultArguments = resolved->defaultArguments,
                    .borrowOrigin = resolved->borrowOrigin,
                    .borrowArgument = resolved->borrowArgument,
                    .borrowAccess = resolved->borrowAccess,
                    .borrowArguments = resolved->borrowArguments,
                    .generatedDefault = resolved->generatedDefault});
            if (target != 0) {
              lowered.constructorTarget = target;
            }
          }
        }
        for (const ExprPtr &argument : initializer.arguments) {
          if (const std::optional<HirValueId> value =
                  lowerExpression(argument, analysis->model, classArguments,
                                  classValueArguments, body)) {
            // A forwarded pack supplies one base parameter per lane: each
            // lane is an exact element place of the grouped formal.
            const HirValue *expansion = body.findValue(*value);
            if (expansion != nullptr &&
                expansion->kind == HirValueKind::PackExpansion &&
                resolved != nullptr &&
                resolved->kind == ConstructorInitializerTargetKind::Base) {
              const SemanticType packType = expansion->info.type;
              const SymbolId packSymbol = expansion->symbol;
              // The lanes project the grouped formal itself, as a fold's
              // element places do; the expansion is not evaluated.
              HirValue pack = *expansion;
              pack.id = nextValueId++;
              pack.kind = HirValueKind::Variable;
              pack.source = nullptr;
              pack.operands.clear();
              pack.packExpansionElements.clear();
              pack.info.category = ValueCategory::Place;
              const HirValueId packValue = pack.id;
              body.values.push_back(std::move(pack));
              for (std::size_t index = 0; index < packType.arguments.size();
                   ++index) {
                const SemanticType &element = packType.arguments[index];
                const HirValueId projected = nextValueId++;
                body.values.push_back(
                    {.id = projected,
                     .kind = HirValueKind::PackElement,
                     .info = {.type = element,
                              .category = ValueCategory::Place,
                              .access = AccessMode::ReadOnly,
                              .traits = instanceProvider->traitsFor(element)},
                     .symbol = packSymbol,
                     .operands = {packValue},
                     .packElement = index});
                lowered.arguments.push_back(projected);
                initializerValues.push_back(projected);
              }
              lowered.explicitArgumentCount += packType.arguments.size();
              lowered.explicitArgumentCount -= 1;
              continue;
            }
            lowered.arguments.push_back(*value);
            initializerValues.push_back(*value);
          }
        }
        if (resolved != nullptr &&
            resolved->kind == ConstructorInitializerTargetKind::Base &&
            !resolved->defaultArguments.empty() && lowered.constructorTarget) {
          const HirConstructorInstanceId target = *lowered.constructorTarget;
          const HirConstructorInstance &targetInstance =
              output.program.constructors[target - 1];
          std::vector<SemanticType> targetClassArguments;
          std::vector<CompileTimeValue> targetClassValueArguments;
          if (targetInstance.owner != 0 &&
              targetInstance.owner <= output.program.classes.size()) {
            const HirClassInstance &targetOwner =
                output.program.classes[targetInstance.owner - 1];
            targetClassArguments = targetOwner.typeArguments;
            targetClassValueArguments = targetOwner.valueArguments;
          }
          const SemanticModel &defaultModel = constructorDefaults(target);
          for (const Expr *defaultArgument : resolved->defaultArguments) {
            if (const std::optional<HirValueId> value = lowerDefaultArgument(
                    defaultArgument, defaultModel, targetClassArguments,
                    targetClassValueArguments, body,
                    sourceLocationAt(initializer.target.name.last()))) {
              lowered.arguments.push_back(*value);
              initializerValues.push_back(*value);
            }
          }
        }
        initializers.push_back(std::move(lowered));
      }
    }
    if (!hasExplicitBase) {
      const auto base = std::find_if(owner.bases.begin(), owner.bases.end(),
                                     [](const HirBaseInstance &candidate) {
                                       return !candidate.interface;
                                     });
      if (base != owner.bases.end()) {
        std::vector<HirValueId> implicitBaseValues;
        HirConstructorInitializer lowered{
            .kind = ConstructorInitializerTargetKind::Base,
            .targetType = base->type,
            .base = base->instance == 0
                        ? std::nullopt
                        : std::optional<HirClassInstanceId>(base->instance)};
        const ClassTypeInfo *baseType =
            baseModel->findClassType(base->type.classId);
        const ClassLifecycleInfo *lifecycle =
            baseType == nullptr || baseType->declaration == nullptr
                ? nullptr
                : baseModel->findClassLifecycle(*baseType->declaration);
        if (lifecycle != nullptr) {
          const auto declared = std::find_if(
              lifecycle->constructors.begin(), lifecycle->constructors.end(),
              [](const ConstructorInfo &candidate) {
                return candidate.requiredParameterCount == 0;
              });
          const bool generated =
              lifecycle->defaultConstructor == SpecialMemberStatus::Generated;
          lowered.generatedDefault = generated;
          std::vector<SemanticType> parameterTypes;
          std::vector<const Expr *> defaultArguments;
          if (!generated && declared->declaration != nullptr) {
            const GenericSubstitution substitution = classSubstitution(
                *baseType, base->type.arguments, base->type.valueArguments);
            parameterTypes.reserve(declared->parameterTypes.size());
            for (const SemanticType &parameter : declared->parameterTypes) {
              parameterTypes.push_back(substitute(parameter, substitution));
            }
            defaultArguments =
                omittedDefaultArguments(declared->declaration->parameters(), 0);
          }
          const HirConstructorInstanceId target =
              enqueueConstructor(ResolvedConstructionInfo{
                  .constructor = generated ? 0 : declared->id,
                  .declaration = generated ? nullptr : declared->declaration,
                  .constructedType = base->type,
                  .parameterTypes = parameterTypes,
                  .defaultArguments = defaultArguments,
                  .generatedDefault = generated});
          if (target != 0) {
            lowered.constructorTarget = target;
            const SemanticModel &defaultModel = constructorDefaults(target);
            for (const Expr *defaultArgument : defaultArguments) {
              if (const std::optional<HirValueId> value = lowerDefaultArgument(
                      defaultArgument, defaultModel, base->type.arguments,
                      base->type.valueArguments, body,
                      sourceLocationAt(snapshot.generatedDefault
                                           ? owner.source->name()
                                           : snapshot.source->name()))) {
                lowered.arguments.push_back(*value);
                implicitBaseValues.push_back(*value);
              }
            }
          }
        }
        initializers.insert(initializers.begin(), std::move(lowered));
        initializerValues.insert(initializerValues.begin(),
                                 implicitBaseValues.begin(),
                                 implicitBaseValues.end());
      }
    }
    // A source constructor owns the complete selected initialization order.
    // Declaration defaults are expressions, not already-live entry state:
    // select them only for fields not overridden by this constructor, and
    // lower them into the same body as explicit initializers so failure can
    // unwind previously completed fields and constructor parameters.
    SemanticInstanceAnalysis fieldAnalysis;
    const SemanticModel *fieldModel = baseModel;
    const auto *fieldOwner = baseModel->findClassType(owner.declaration);
    if ((fieldOwner && !fieldOwner->genericParameters.empty()) ||
        !classArguments.empty() || !classValueArguments.empty()) {
      const PhaseTimeScope timeScope("hir-instance-analysis", "fields");
      fieldAnalysis = instanceProvider->analyzeClassFieldInitializers(
          owner.declaration, classArguments, classValueArguments);
      lifecycleValid =
          lifecycleValid && fieldAnalysis.model.verifySourceDebug().empty();
      retainInstanceSymbols(fieldAnalysis.model);
      // processPendingInstances completes this owner through processClass
      // before any constructor. That class-owned pass already publishes these
      // substitution diagnostics. Reanalysis supplies constructor-local field
      // expression identities only; publishing again would repeat the same
      // class error for every constructor. Constructor-body diagnostics remain
      // owned by ensureConstructorAnalysis above.
      fieldModel = &fieldAnalysis.model;
    }
    for (const HirClassField &field : owner.fields) {
      if (field.declaration == nullptr ||
          !fieldModel->resolvedFieldInitializer(*field.declaration) ||
          std::any_of(initializers.begin(), initializers.end(),
                      [&](const HirConstructorInitializer &initializer) {
                        return initializer.kind ==
                                   ConstructorInitializerTargetKind::Field &&
                               initializer.field == field.info.symbol;
                      }))
        continue;
      const auto value = lowerExpression(
          fieldModel->resolvedFieldInitializer(*field.declaration), *fieldModel,
          classArguments, classValueArguments, body);
      if (!value) {
        lifecycleValid = false;
        continue;
      }
      initializers.push_back({.targetType = field.info.type,
                              .field = field.info.symbol,
                              .arguments = {*value},
                              .explicitArgumentCount = 1});
      appendInitializerSourceDebug(*fieldModel, *field.declaration, body,
                                   {*value});
    }
    const auto fieldOrder = [&](const HirConstructorInitializer &initializer) {
      if (initializer.kind == ConstructorInitializerTargetKind::Base)
        return std::size_t{0};
      const auto found =
          std::find_if(owner.fields.begin(), owner.fields.end(),
                       [&](const HirClassField &field) {
                         return field.info.symbol == initializer.field;
                       });
      return std::size_t(found - owner.fields.begin()) + 1;
    };
    std::stable_sort(initializers.begin(), initializers.end(),
                     [&](const auto &left, const auto &right) {
                       return fieldOrder(left) < fieldOrder(right);
                     });
    initializerValues.clear();
    for (const auto &initializer : initializers)
      initializerValues.insert(initializerValues.end(),
                               initializer.arguments.begin(),
                               initializer.arguments.end());
    const SemanticModel &bodyModel =
        analysis == nullptr ? *fieldModel : analysis->model;
    if (!snapshot.generatedDefault)
      body.roots =
          lowerStatements(snapshot.source->body()->statements(), bodyModel,
                          classArguments, classValueArguments, body);
    finalizeLifetimes(body, bodyModel, {}, initializers);
    ensurePlaceDomain(body);
    output.program.constructors[index].initializerValues =
        std::move(initializerValues);
    output.program.constructors[index].parameterBindings =
        std::move(parameterBindings);
    output.program.constructors[index].initializers = std::move(initializers);
    if (!snapshot.generatedDefault)
      captureSourceDebug(SourceDebugBodyKind::Constructor, snapshot.source,
                         bodyModel, body);
    finishInitializerSourceDebug(body);
    output.program.constructors[index].body = std::move(body);
    completeBody(MirBodyKind::Constructor, index + 1);
    currentReceiverType = enclosingReceiverType;
    currentReceiverAccess = enclosingReceiverAccess;
    currentSourceFunctionName = enclosingSourceFunctionName;
  }

  void processDestructor(std::size_t index) {
    const DemandScope demandScope(*this, DemandKind::Destructor, index + 1);
    if (output.demands)
      (void)demand(DemandKind::Class, output.program.destructors[index].owner);
    if (bindPackageDestructor(index))
      return;
    const HirDestructorInstance snapshot = output.program.destructors[index];
    const HirClassInstance &owner = output.program.classes[snapshot.owner - 1];
    const SemanticType enclosingReceiverType = currentReceiverType;
    const AccessMode enclosingReceiverAccess = currentReceiverAccess;
    const std::string enclosingSourceFunctionName = currentSourceFunctionName;
    const ClassTypeInfo *ownerInfo =
        baseModel->findClassType(owner.declaration);
    currentSourceFunctionName =
        (ownerInfo == nullptr ? std::string{} : ownerInfo->qualifiedName) +
        "::~" + snapshot.source->name().lexeme;
    currentReceiverType = owner.type;
    currentReceiverAccess = AccessMode::Mutable;
    SemanticInstanceAnalysis analysis;
    const SemanticModel *model = baseModel;
    if ((ownerInfo != nullptr && !ownerInfo->genericParameters.empty()) ||
        !owner.typeArguments.empty() || !owner.valueArguments.empty() ||
        baseModel->omitsDestructorBody(*snapshot.source)) {
      const PhaseTimeScope timeScope("hir-instance-analysis", "destructor");
      analysis = instanceProvider->analyzeDestructorInstance(
          owner.declaration, owner.typeArguments, owner.valueArguments);
      lifecycleValid =
          lifecycleValid && analysis.model.verifySourceDebug().empty();
      retainInstanceSymbols(analysis.model);
      appendInstanceDiagnostics(std::move(analysis.diagnostics), std::nullopt,
                                discoveryOrigin);
      model = &analysis.model;
    }
    if (ownerInfo != nullptr &&
        omitInstanceBody(ownerInfo->sourceUnit, owner.typeArguments,
                         owner.valueArguments, {}, {})) {
      ++output.omittedInstanceBodies;
      output.program.destructors[index].bodyOmitted = true;
      currentReceiverType = enclosingReceiverType;
      currentReceiverAccess = enclosingReceiverAccess;
      currentSourceFunctionName = enclosingSourceFunctionName;
      return;
    }

    lambdaTargets.clear();
    HirBody body;
    body.roots =
        lowerStatements(snapshot.source->body()->statements(), *model,
                        owner.typeArguments, owner.valueArguments, body);
    finalizeLifetimes(body, *model);
    ensurePlaceDomain(body);
    captureSourceDebug(SourceDebugBodyKind::Destructor, snapshot.source, *model,
                       body);
    output.program.destructors[index].body = std::move(body);
    completeBody(MirBodyKind::Destructor, index + 1);
    currentReceiverType = enclosingReceiverType;
    currentReceiverAccess = enclosingReceiverAccess;
    currentSourceFunctionName = enclosingSourceFunctionName;
  }

  [[nodiscard]] HirValueId lowerImplicitReceiver(HirBody &body) {
    ensurePlaceDomain(body);
    const HirValueId id = nextValueId++;
    body.values.push_back(
        {.id = id,
         .kind = HirValueKind::This,
         .info = {.type = currentReceiverType,
                  .category = ValueCategory::Place,
                  .access = currentReceiverAccess,
                  .traits = instanceProvider->traitsFor(currentReceiverType)},
         .place = PlaceKey{.domain = body.placeDomain, .receiver = true}});
    return id;
  }

  [[nodiscard]] HirBindingId lowerBinding(const VariableDecl &declaration,
                                          const SemanticModel &model,
                                          HirBody &body) {
    const BindingInfo *info = model.findBinding(declaration);
    return lowerBinding(
        declaration,
        info == nullptr ? makeBindingInfo(SemanticType::Unknown) : *info, body);
  }

  [[nodiscard]] HirBindingId lowerBinding(const VariableDecl &declaration,
                                          const BindingInfo &info,
                                          HirBody &body) {
    const HirBindingId id = nextBindingId++;
    body.bindings.push_back({.id = id, .variable = &declaration, .info = info});
    (void)enqueueClass(info.type, tokenSpan(declaration.name()));
    return id;
  }

  [[nodiscard]] HirBindingId
  lowerStructuredSource(const StructuredBindingDecl &declaration,
                        const BindingInfo &info, HirBody &body) {
    const HirBindingId id = nextBindingId++;
    body.bindings.push_back(
        {.id = id, .structuredSource = &declaration, .info = info});
    (void)enqueueClass(info.type);
    return id;
  }

  [[nodiscard]] HirValueId lowerStructuredIndex(std::uint64_t index,
                                                HirBody &body) {
    const HirValueId id = nextValueId++;
    body.values.push_back({.id = id,
                           .kind = HirValueKind::Literal,
                           .info = makeExpressionInfo(SemanticType::UInt64),
                           .literal = Literal{index}});
    return id;
  }

  [[nodiscard]] HirBindingId lowerBinding(const Parameter &parameter,
                                          const SemanticModel &model,
                                          HirBody &body) {
    const BindingInfo *info = model.findBinding(parameter);
    const HirBindingId id = nextBindingId++;
    body.bindings.push_back(
        {.id = id,
         .parameter = &parameter,
         .info =
             info == nullptr ? makeBindingInfo(SemanticType::Unknown) : *info});
    if (info != nullptr) {
      (void)enqueueClass(info->type, tokenSpan(parameter.sourceAnchor()));
    }
    return id;
  }

  [[nodiscard]] HirBindingId lowerSwitchSubject(const SwitchStmt &statement,
                                                const BindingInfo &info,
                                                HirBody &body) {
    const HirBindingId id = nextBindingId++;
    body.bindings.push_back(
        {.id = id, .switchSubject = &statement, .info = info});
    (void)enqueueClass(info.type);
    return id;
  }

  [[nodiscard]] HirBindingId lowerPayloadBinding(const Token &name,
                                                 const BindingInfo &info,
                                                 HirBody &body) {
    const HirBindingId id = nextBindingId++;
    body.bindings.push_back({.id = id, .payloadPattern = &name, .info = info});
    (void)enqueueClass(info.type);
    return id;
  }

  void captureSourceDebug(SourceDebugBodyKind kind, const void *source,
                          const SemanticModel &model, HirBody &body) {
    ensurePlaceDomain(body);
    if (output.program.sourceDebugProfile_ == SourceDebugProfile::None)
      return;
    const auto *accepted = model.findSourceDebugBody(kind, source);
    if (model.sourceDebugProfile() != output.program.sourceDebugProfile_ ||
        accepted == nullptr || !isValidSourceDebugRecord(accepted->facts) ||
        accepted->facts.collection !=
            SourceDebugCollection::CollectedLexicalV1 ||
        accepted->facts.tables == nullptr) {
      lifecycleValid = false;
      return;
    }
    ensurePlaceDomain(body);
    const auto &facts = *accepted->facts.tables;
    body.sourceDebug.collection = SourceDebugCollection::CollectedLexicalV1;
    if (!body.sourceDebug.tables)
      body.sourceDebug.tables = std::make_unique<HirSourceDebugTables>();
    auto &tables = *body.sourceDebug.tables;
    tables.domain = body.placeDomain;
    tables.acceptedSource_ = facts;
    for (const auto &local : facts.locals) {
      const auto binding = std::find_if(
          body.bindings.begin(), body.bindings.end(),
          [&](const auto &candidate) {
            return (local.variable && candidate.variable == local.variable) ||
                   (local.parameter && candidate.parameter == local.parameter);
          });
      if (binding != body.bindings.end() &&
          (binding->info.symbol != local.symbol ||
           binding->info.type != local.type)) {
        lifecycleValid = false;
        return;
      }
      tables.locals.push_back(
          {.id = local.id,
           .scope = local.scope,
           .binding = binding == body.bindings.end() ? 0 : binding->id,
           .symbol = local.symbol,
           .type = local.type,
           .name = local.name,
           .declaration = local.declaration,
           .parameter = local.parameter != nullptr,
           .receiver = local.receiver});
    }
    for (const auto &statement : body.statements)
      if (const auto scope = facts.statements.find(statement.source);
          scope != facts.statements.end())
        tables.statements.push_back(
            {statement.id, scope->second,
             statement.source->extent().value_or(SourceSpan{})});
    for (const auto &value : body.values)
      if (const auto scope = facts.expressions.find(value.source);
          scope != facts.expressions.end())
        tables.values.push_back({value.id, scope->second,
                                 value.source->writtenOrigin()
                                     ? *value.source->writtenOrigin()
                                     : SourceSpan{}});
  }

  void appendInitializerSourceDebug(const SemanticModel &model,
                                    const VariableDecl &declaration,
                                    HirBody &body,
                                    std::vector<HirValueId> roots) {
    ensurePlaceDomain(body);
    if (output.program.sourceDebugProfile_ == SourceDebugProfile::None)
      return;
    const auto *accepted = model.findSourceDebugBody(
        SourceDebugBodyKind::Initializer, &declaration);
    if (model.sourceDebugProfile() != output.program.sourceDebugProfile_ ||
        !accepted || !isValidSourceDebugRecord(accepted->facts) ||
        accepted->facts.collection !=
            SourceDebugCollection::CollectedLexicalV1 ||
        !accepted->facts.tables || roots.empty()) {
      lifecycleValid = false;
      return;
    }
    ensurePlaceDomain(body);
    body.sourceDebug.collection = SourceDebugCollection::CollectedLexicalV1;
    if (!body.sourceDebug.tables)
      body.sourceDebug.tables = std::make_unique<HirSourceDebugTables>();
    auto &tables = *body.sourceDebug.tables;
    tables.domain = body.placeDomain;
    auto &region = tables.initializers.emplace_back();
    region.id = tables.initializers.size();
    region.declaration = &declaration;
    region.roots = std::move(roots);
    region.acceptedSource_ = *accepted->facts.tables;
  }

  void finishInitializerSourceDebug(HirBody &body) {
    ensurePlaceDomain(body);
    if (!body.sourceDebug.tables)
      return;
    auto &regions = body.sourceDebug.tables->initializers;
    if (regions.empty())
      return;
    std::vector<std::vector<HirValueId>> roots;
    for (const auto &region : regions)
      roots.push_back(region.roots);
    const auto reachable = hirInitializerReachabilityBatch(body, roots);
    for (std::size_t i = 0; i < regions.size(); ++i) {
      auto &region = regions[i];
      const auto &facts = region.sourceFacts();
      lifecycleValid &= reachable[i].complete;
      for (const auto &local : facts.locals) {
        const auto binding = std::find_if(
            body.bindings.begin(), body.bindings.end(), [&](const auto &row) {
              return reachable[i].bindings.contains(row.id) &&
                     row.variable == local.variable;
            });
        if (binding != body.bindings.end() &&
            (binding->info.symbol != local.symbol ||
             binding->info.type != local.type))
          lifecycleValid = false;
        region.locals.push_back(
            {.id = local.id,
             .scope = local.scope,
             .binding = binding == body.bindings.end() ? 0 : binding->id,
             .symbol = local.symbol,
             .type = local.type,
             .name = local.name,
             .declaration = local.declaration});
      }
      for (const auto &statement : body.statements)
        if (reachable[i].statements.contains(statement.id))
          if (const auto scope = facts.statements.find(statement.source);
              scope != facts.statements.end())
            region.statements.push_back(
                {statement.id, scope->second,
                 statement.source->extent().value_or(SourceSpan{})});
      for (const auto &value : body.values)
        if (reachable[i].values.contains(value.id))
          if (const auto scope = facts.expressions.find(value.source);
              scope != facts.expressions.end())
            region.values.push_back({value.id, scope->second,
                                     value.source->writtenOrigin()
                                         ? *value.source->writtenOrigin()
                                         : SourceSpan{}});
    }
  }

  void finishSourceDebugInventory() {
    const bool collected =
        output.program.sourceDebugProfile_ == SourceDebugProfile::LexicalV1;
    const auto region = [&](HirBody &body) {
      ensurePlaceDomain(body);
      if (!collected || body.sourceDebug.tables)
        return;
      body.sourceDebug.collection = SourceDebugCollection::CollectedLexicalV1;
      body.sourceDebug.tables = std::make_unique<HirSourceDebugTables>();
      body.sourceDebug.tables->domain = body.placeDomain;
    };
    // A body that another object defines has no source facts here, either.
    const auto generated = [&](HirBody &body, bool sourceBody) {
      ensurePlaceDomain(body);
      if (collected && !sourceBody && !body.sourceDebug.tables)
        body.sourceDebug.collection = SourceDebugCollection::NotApplicable;
    };
    region(output.program.moduleBody);
    for (auto &storage : output.program.threadLocalStorage_)
      region(storage.initializer);
    for (auto &instance : output.program.classes) {
      region(instance.fieldInitializers);
      region(instance.staticFieldInitializers);
    }
    for (auto &function : output.program.functions)
      generated(function.body, !function.bodyOmitted && function.source &&
                                   function.source->body());
    for (auto &constructor : output.program.constructors)
      generated(constructor.body,
                !constructor.bodyOmitted && !constructor.generatedDefault &&
                    constructor.source && constructor.source->body());
    for (auto &destructor : output.program.destructors)
      generated(destructor.body, !destructor.bodyOmitted && destructor.source &&
                                     destructor.source->body());
  }

  void ensurePlaceDomain(HirBody &body) {
    if (body.placeDomain == PlaceDomain{}) {
      body.placeDomain = {.snapshot = placeSnapshotId,
                          .body = nextPlaceBodyId++};
    }
  }

  [[nodiscard]] static PlaceKey qualifyPlace(PlaceKey place,
                                             PlaceDomain domain) {
    place.domain = domain;
    return place;
  }

  [[nodiscard]] static PlaceKey
  qualifyBorrowPlace(const BorrowOriginPlace &place, PlaceDomain domain) {
    return {
        .domain = domain, .root = place.root, .projections = place.projections};
  }

  [[nodiscard]] static OwnershipEvent
  qualifyOwnershipEvent(OwnershipEvent event, PlaceDomain domain) {
    event.place.domain = domain;
    return event;
  }

  [[nodiscard]] HirDropType dropTypeFor(const SemanticType &type) {
    HirDropType result{.type = type,
                       .requiresActiveCleanup =
                           instanceProvider->requiresActiveCleanupFor(type)};
    if (type.kind != SemanticType::Class) {
      if (type.kind == SemanticType::Lambda) {
        result.lambdaInstance = lambdaTargetFor(type);
      }
      return result;
    }
    result.classInstance = enqueueClass(type);
    if (result.classInstance) {
      result.destructor = enqueueDestructor(*result.classInstance);
    }
    return result;
  }

  [[nodiscard]] static bool fixedClassArrayType(const SemanticType &type) {
    return type.kind == SemanticType::Array && type.arguments.size() == 1 &&
           type.arguments.front().kind == SemanticType::Class &&
           type.arrayLengthParameterId == 0 && type.arrayLength != 0;
  }

  // A fixed-array chain of exact concrete extents whose leaf element is a
  // class: T[N], T[N][M], and deeper. Every level must carry an exact
  // non-zero extent.
  [[nodiscard]] static bool fixedClassLeafArrayType(const SemanticType &type) {
    const SemanticType *level = &type;
    while (level->kind == SemanticType::Array && level->arguments.size() == 1 &&
           level->arrayLengthParameterId == 0 && level->arrayLength != 0) {
      level = &level->arguments.front();
    }
    return level != &type && level->kind == SemanticType::Class;
  }

  [[nodiscard]] bool
  materializesFixedArrayOwnership(const HirValue &value,
                                  const HirBody &body) const {
    if (value.info.category != ValueCategory::Value ||
        value.info.traits.drop != DropKind::Lexical) {
      return false;
    }
    if (value.kind == HirValueKind::ArrayInitializer &&
        fixedClassLeafArrayType(value.info.type) &&
        value.operands.size() == value.info.type.arrayLength) {
      return true;
    }
    if (value.info.type.kind != SemanticType::Class) {
      return false;
    }
    std::size_t consumers = 0;
    const HirValue *consumer = nullptr;
    for (const HirValue &candidate : body.values) {
      for (const HirValueId operand : candidate.operands) {
        if (operand == value.id) {
          ++consumers;
          consumer = &candidate;
        }
      }
    }
    return consumers == 1 && consumer != nullptr &&
           consumer->kind == HirValueKind::ArrayInitializer &&
           fixedClassArrayType(consumer->info.type) &&
           consumer->info.type.arguments.front() == value.info.type &&
           consumer->operands.size() == consumer->info.type.arrayLength;
  }

  [[nodiscard]] bool materializesDropValue(const HirValue &value,
                                           const HirBody &body) const {
    if (value.retainedReceiverProjection) {
      return false;
    }
    if (value.info.category != ValueCategory::Value ||
        value.info.type == SemanticType::Unknown ||
        value.info.type.kind == SemanticType::Reference ||
        value.info.traits.drop != DropKind::Lexical) {
      return false;
    }
    if (!instanceProvider->requiresActiveCleanupFor(value.info.type) &&
        !materializesFixedArrayOwnership(value, body) &&
        !collectionResults.contains(value.id)) {
      return false;
    }
    switch (value.kind) {
    case HirValueKind::ArrayInitializer:
    case HirValueKind::Binary:
    case HirValueKind::Call:
    case HirValueKind::Conditional:
    case HirValueKind::ScopedResult:
    case HirValueKind::Move:
    case HirValueKind::NativeCallback:
    case HirValueKind::FunctionItem:
    case HirValueKind::Conversion:
    case HirValueKind::DirectInitializer:
    case HirValueKind::Propagation:
    case HirValueKind::Await:
    case HirValueKind::AsyncCurrentWaker:
    case HirValueKind::Grouping:
    case HirValueKind::Lambda:
    case HirValueKind::Literal:
    case HirValueKind::Logical:
    case HirValueKind::PackFold:
    case HirValueKind::PackExpansion:
    case HirValueKind::PayloadConstruction:
    case HirValueKind::Postfix:
    case HirValueKind::Unary:
      return true;
    case HirValueKind::MemberAccess:
    case HirValueKind::Index:
      return value.functionTarget.has_value();
    case HirValueKind::Assignment:
    case HirValueKind::DereferenceSet:
    case HirValueKind::PlaceSet:
    case HirValueKind::IndexSet:
    case HirValueKind::LayoutQuery:
    case HirValueKind::PayloadExtraction:
    case HirValueKind::PackElement:
    case HirValueKind::QualifiedName:
    case HirValueKind::This:
    case HirValueKind::MemberSet:
    case HirValueKind::Variable:
      return false;
    }
    return false;
  }

  // Lookups over one completed body's values while its full expressions are
  // assigned. Scanning the body for each value made finalization quadratic in
  // the body's length. Each lookup returns what the scan it replaces found.
  struct FullExpressionLookup {
    explicit FullExpressionLookup(const HirBody &body) {
      for (std::size_t index = 0; index < body.values.size(); ++index) {
        // The first value with an identity, as HirBody::findValue finds it.
        positions.try_emplace(body.values[index].id, index);
        // The last value with a source, as HirBody::valueForSource finds it.
        if (body.values[index].source != nullptr) {
          sourceValues[body.values[index].source] = index;
        }
      }
      for (const HirDirectInitialization &alias : body.directInitializations) {
        aliases[alias.source] = alias.value;
      }
      for (const HirBody::SourceAlias &alias : body.sourceAliases) {
        aliases[alias.source] = alias.value;
      }
      for (const HirContextualConstruction &construction :
           body.contextualConstructions) {
        contextual[construction.source] = construction.value;
      }
    }

    [[nodiscard]] HirValue *find(HirBody &body, HirValueId id) const {
      const auto found = positions.find(id);
      return found == positions.end() ? nullptr : &body.values[found->second];
    }

    [[nodiscard]] const HirValue *forSource(const HirBody &body,
                                            const Expr &source) const {
      if (const auto found = sourceValues.find(&source);
          found != sourceValues.end()) {
        return &body.values[found->second];
      }
      const auto alias = aliases.find(&source);
      if (alias == aliases.end()) {
        return nullptr;
      }
      const auto found = positions.find(alias->second);
      return found == positions.end() ? nullptr : &body.values[found->second];
    }

    // A declaration initializer's full expression ends with the contextual
    // construction that consumes its value.
    [[nodiscard]] const HirValue *forRoot(const HirBody &body,
                                          const Expr &source) const {
      const auto construction = contextual.find(&source);
      if (construction == contextual.end()) {
        return forSource(body, source);
      }
      const auto found = positions.find(construction->second);
      return found == positions.end() ? nullptr : &body.values[found->second];
    }

    std::unordered_map<HirValueId, std::size_t> positions;
    std::unordered_map<const Expr *, std::size_t> sourceValues;
    std::unordered_map<const Expr *, HirValueId> aliases;
    std::unordered_map<const Expr *, HirValueId> contextual;
  };

  void assignFullExpression(HirBody &body, const FullExpressionLookup &lookup,
                            HirValueId valueId,
                            HirFullExpressionId fullExpression,
                            std::unordered_set<HirValueId> &visited) {
    if (valueId == 0 || !visited.insert(valueId).second) {
      return;
    }
    HirValue *const found = lookup.find(body, valueId);
    if (found == nullptr) {
      return;
    }
    if (found->fullExpression != 0 && found->fullExpression != fullExpression) {
      lifecycleValid = false;
      return;
    }
    found->fullExpression = fullExpression;
    for (const HirValueId operand : found->operands) {
      assignFullExpression(body, lookup, operand, fullExpression, visited);
    }
    for (const HirValueId input : found->sequencedInputs) {
      assignFullExpression(body, lookup, input, fullExpression, visited);
    }
    if (found->receiver) {
      assignFullExpression(body, lookup, *found->receiver, fullExpression,
                           visited);
    }
  }

  void appendFullExpression(HirBody &body, std::vector<HirValueId> roots,
                            HirStatementId statement = 0,
                            std::size_t constructorInitializer = 0) {
    std::erase(roots, HirValueId{0});
    if (roots.empty()) {
      return;
    }
    const HirFullExpressionId id = body.fullExpressions.size() + 1;
    body.fullExpressions.push_back(
        {.id = id,
         .statement = statement,
         .constructorInitializer = constructorInitializer,
         .roots = std::move(roots)});
  }

  [[nodiscard]] std::vector<HirValueId> mapFullExpressionRoots(
      const HirBody &body, const FullExpressionLookup &lookup,
      const SemanticFullExpression &expression, const SemanticModel &model) {
    std::vector<HirValueId> roots;
    if (expression.roots.empty() && expression.statement != nullptr) {
      for (const auto &construction : body.emptyReturnConstructions)
        if (construction.source == expression.statement)
          roots.push_back(construction.value);
      return roots;
    }
    roots.reserve(expression.roots.size());
    for (const Expr *source : expression.roots) {
      if (const auto *statement = stmtAs<ExpressionStmt>(expression.statement))
        if (const auto proof = model.immediateVoidCompletionProof(*statement);
            proof && proof->expression() == source)
          continue;
      const HirValue *found =
          source == nullptr ? nullptr : lookup.forRoot(body, *source);
      if (found == nullptr) {
        lifecycleValid = false;
        continue;
      }
      roots.push_back(found->id);
    }
    return roots;
  }

  void finalizeLifetimes(
      HirBody &body, const SemanticModel &model,
      const std::unordered_set<HirBindingId> &nonLexicalBindings = {},
      const std::vector<HirConstructorInitializer> &initializers = {}) {
    body.fullExpressions.clear();
    body.dropObligations.clear();
    for (HirBinding &binding : body.bindings) {
      binding.dropObligation.reset();
    }
    for (HirValue &value : body.values) {
      value.fullExpression = 0;
      value.dropObligation.reset();
      if (value.kind == HirValueKind::Call && value.functionTarget) {
        const HirFunctionInstance *callee =
            output.program.findFunctionInstance(*value.functionTarget);
        if (callee != nullptr) {
          value.neverReturns = callee->neverReturns ||
                               value.noNormalBorrowResultProof != nullptr;
          value.tracksCaller = callee->tracksCaller;
        }
      }
      if (value.tracksCaller) {
        const auto proof = value.source == nullptr
                               ? std::nullopt
                               : model.callerLocationProof(*value.source);
        if (!proof) {
          lifecycleValid = false;
        } else {
          value.callerLocation = proof->origin();
          value.callerLocationProof = proof;
        }
      }
    }

    struct PendingFullExpression {
      const SemanticFullExpression *expression = nullptr;
      HirStatementId statement = 0;
      std::size_t constructorInitializer = 0;
    };
    const FullExpressionLookup lookup(body);
    std::vector<PendingFullExpression> pendingFullExpressions;
    for (std::size_t index = 0; index < initializers.size(); ++index) {
      const HirConstructorInitializer &initializer = initializers[index];
      if (initializer.source == nullptr) {
        if (!initializer.arguments.empty()) {
          pendingFullExpressions.push_back(
              {.constructorInitializer = index + 1});
        }
        continue;
      }
      const auto &expressions = model.fullExpressionsFor(*initializer.source);
      // An explicit initializer without source arguments, such as `: Base()`,
      // has no semantic full expression, yet the constructor's omitted
      // default arguments still evaluate here. Like an implicit base, they
      // form one full expression so owning defaults receive prepared
      // parameter obligations.
      if (expressions.empty()) {
        if (!initializer.arguments.empty()) {
          pendingFullExpressions.push_back(
              {.constructorInitializer = index + 1});
        }
        continue;
      }
      for (const SemanticFullExpression &expression : expressions) {
        pendingFullExpressions.push_back(
            {.expression = &expression, .constructorInitializer = index + 1});
      }
    }
    for (const HirStatement &statement : body.statements) {
      if (statement.source == nullptr) {
        continue;
      }
      // The block enclosing a header init statement shares its statement's
      // source; the statement itself owns the source's full expressions.
      if (statement.kind == HirStatementKind::Block &&
          headerInitializer(statement.source) != nullptr) {
        continue;
      }
      const auto *invocation = stmtAs<ExpressionStmt>(statement.source);
      const bool statementOnlyMacro =
          invocation && invocation->expression() &&
          statement.kind == HirStatementKind::Block && !statement.value &&
          model.findMacroExpansion(*invocation) != nullptr &&
          model.typeOf(*invocation->expression()) == SemanticType::Void &&
          lookup.forRoot(body, *invocation->expression()) == nullptr;
      for (const SemanticFullExpression &expression :
           model.fullExpressionsFor(*statement.source)) {
        // A checked statement-only expansion has no executable invocation
        // value. Its evaluated children retain their own ordinary expression
        // roots and cleanup; only this exact syntactic outer root is absent.
        if (statementOnlyMacro && expression.roots.size() == 1 &&
            expression.roots.front() == invocation->expression().get())
          continue;
        pendingFullExpressions.push_back(
            {.expression = &expression, .statement = statement.id});
      }
    }
    std::stable_sort(
        pendingFullExpressions.begin(), pendingFullExpressions.end(),
        [](const PendingFullExpression &left,
           const PendingFullExpression &right) {
          if (left.constructorInitializer != 0 ||
              right.constructorInitializer != 0) {
            if (left.constructorInitializer == 0)
              return false;
            if (right.constructorInitializer == 0)
              return true;
            return left.constructorInitializer < right.constructorInitializer;
          }
          return left.expression->order < right.expression->order;
        });
    for (const PendingFullExpression &pending : pendingFullExpressions) {
      const std::vector<HirValueId> roots =
          pending.constructorInitializer != 0 &&
                  pending.constructorInitializer <= initializers.size()
              ? initializers[pending.constructorInitializer - 1].arguments
              : mapFullExpressionRoots(body, lookup, *pending.expression,
                                       model);
      appendFullExpression(body, roots, pending.statement,
                           pending.constructorInitializer);
    }

    auto expressionKey =
        expressionCache ? expressionCache->key(body) : std::string{};
    if (expressionKey.empty() || !expressionCache->apply(expressionKey, body)) {
      for (const auto &expression : body.fullExpressions) {
        std::unordered_set<HirValueId> visited;
        for (auto root : expression.roots)
          assignFullExpression(body, lookup, root, expression.id, visited);
      }
      if (lifecycleValid && !expressionKey.empty())
        expressionCache->remember(std::move(expressionKey), body);
    }
    // A `?` exit's generated waits are not operands of the propagation: each
    // is its own full expression of the propagation's statement, evaluated
    // only on the residual path after that statement's temporaries end.
    for (std::size_t index = 0; index < body.values.size(); ++index) {
      if (!body.values[index].propagation ||
          body.values[index].propagation->exitWaits.empty())
        continue;
      const HirFullExpressionId owner = body.values[index].fullExpression;
      if (owner == 0 || owner > body.fullExpressions.size() ||
          body.fullExpressions[owner - 1].statement == 0) {
        lifecycleValid = false;
        continue;
      }
      const HirStatementId statement =
          body.fullExpressions[owner - 1].statement;
      const std::vector<HirValueId> waits =
          body.values[index].propagation->exitWaits;
      for (const HirValueId wait : waits) {
        appendFullExpression(body, {wait}, statement);
        std::unordered_set<HirValueId> visited;
        assignFullExpression(body, lookup, wait, body.fullExpressions.size(),
                             visited);
      }
    }

    // Initializer bodies contain both externally owned storage and ordinary
    // lexical locals inside result regions. Exempt only the exact storage
    // bindings; a body-wide exemption would leak those locals or mistake them
    // for completed field subobjects during MIR rollback staging.
    for (HirBinding &binding : body.bindings) {
      if (nonLexicalBindings.contains(binding.id))
        continue;
      if (binding.parameter != nullptr &&
          binding.info.type.kind == SemanticType::TypePack &&
          binding.info.type.concretePack) {
        for (std::size_t element = 0;
             element < binding.info.type.arguments.size(); ++element) {
          const SemanticType &type = binding.info.type.arguments[element];
          if (instanceProvider->traitsFor(type).drop != DropKind::Lexical)
            continue;
          const HirDropObligationId id = body.dropObligations.size() + 1;
          body.dropObligations.push_back(
              {.id = id,
               .constructionOrder = id,
               .kind = HirDropObligationKind::Binding,
               .binding = binding.id,
               .packElement = element,
               .dropType = dropTypeFor(type),
               .initiallyActive = true});
        }
        continue;
      }
      if (binding.info.type.kind == SemanticType::Reference ||
          binding.info.threadLocal || binding.info.staticStorage ||
          binding.info.traits.drop != DropKind::Lexical) {
        continue;
      }
      const HirDropObligationId id = body.dropObligations.size() + 1;
      body.dropObligations.push_back(
          {.id = id,
           .constructionOrder = id,
           .kind = HirDropObligationKind::Binding,
           .binding = binding.id,
           .dropType = dropTypeFor(binding.info.type),
           .initiallyActive = binding.parameter != nullptr});
      binding.dropObligation = id;
    }

    std::unordered_set<HirValueId> temporaryBorrowValues;
    std::unordered_set<HirValueId> borrowedMoveValues;
    for (const HirValue &call : body.values) {
      if (!call.callPlan) {
        continue;
      }
      if (call.callPlan->receiver) {
        const HirCallReceiver &receiver = *call.callPlan->receiver;
        const HirValue *source = body.findValue(receiver.value);
        if (receiver.kind == HirCallInputKind::ReadTemporaryBorrow ||
            receiver.kind == HirCallInputKind::MutableTemporaryBorrow ||
            (receiver.kind == HirCallInputKind::Value && source != nullptr &&
             source->info.type.kind == SemanticType::Class &&
             source->info.category == ValueCategory::Value &&
             source->info.traits.containsBorrowedState)) {
          temporaryBorrowValues.insert(receiver.value);
        }
      }
      for (const HirCallArgument &argument : call.callPlan->arguments) {
        if (argument.kind == HirCallInputKind::ReadTemporaryBorrow) {
          temporaryBorrowValues.insert(argument.value);
        } else if (argument.kind == HirCallInputKind::MoveBorrowedTemporary) {
          borrowedMoveValues.insert(argument.value);
        }
      }
    }
    for (HirValue &value : body.values) {
      // A result region publishes a real object from one of its return paths.
      // Even a passive class/closure needs an explicit lifetime identity for
      // definite initialization, subsequent movement and prepared arguments.
      // Trivial cleanup remains trivial; the obligation is not a destructor.
      const bool scopedObject = value.kind == HirValueKind::ScopedResult &&
                                (value.info.type.kind == SemanticType::Class ||
                                 value.info.type.kind == SemanticType::Lambda);
      if (value.fullExpression == 0 ||
          (!materializesDropValue(value, body) && !scopedObject &&
           !temporaryBorrowValues.contains(value.id) &&
           !borrowedMoveValues.contains(value.id))) {
        continue;
      }
      const HirDropObligationId id = body.dropObligations.size() + 1;
      body.dropObligations.push_back(
          {.id = id,
           .constructionOrder = id,
           .kind = HirDropObligationKind::Value,
           .value = value.id,
           .fullExpression = value.fullExpression,
           .dropType = dropTypeFor(value.info.type)});
      value.dropObligation = id;
    }
  }

  [[nodiscard]] HirStatementId appendStatement(HirStatement statement,
                                               HirBody &body) {
    statement.id = nextStatementId++;
    const HirStatementId id = statement.id;
    body.statements.push_back(std::move(statement));
    return id;
  }

  [[nodiscard]] std::optional<HirValueId> lowerReturnExpression(
      const ExprPtr &expression, const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    const std::optional<HirValueId> source = lowerExpression(
        expression, model, classArguments, classValueArguments, body);
    if (!source || !expression) {
      return source;
    }
    const ImplicitReturnMoveInfo *implicitMove =
        model.findImplicitReturnMove(*expression);
    if (implicitMove == nullptr) {
      return source;
    }

    const auto found = std::find_if(
        body.values.begin(), body.values.end(),
        [&](const HirValue &value) { return value.id == *source; });
    if (found == body.values.end() || !found->ownership ||
        found->ownership->kind != OwnershipEventKind::Move) {
      lifecycleValid = false;
      return source;
    }

    ExpressionInfo info = found->info;
    info.category = ValueCategory::Value;
    info.access = AccessMode::ReadOnly;
    const OwnershipEvent ownership = *found->ownership;
    found->ownership.reset();

    HirValue move{.id = nextValueId++,
                  .kind = HirValueKind::Move,
                  .source = expression.get(),
                  .info = std::move(info),
                  .operands = {*source},
                  .intrinsic = IntrinsicKind::Move,
                  .borrowOrigin = implicitMove->borrowOrigin,
                  .borrowArgument = 0,
                  .borrowAccess = implicitMove->borrowAccess,
                  .place = ownership.place,
                  .ownership = ownership};
    move.borrowDependencies = found->borrowDependencies;
    const HirValueId moveId = move.id;
    body.values.push_back(std::move(move));
    output.program.sourceValueIds[expression.get()].push_back(moveId);
    return moveId;
  }

  [[nodiscard]] std::vector<HirStatementId>
  lowerStatements(const StmtList &statements, const SemanticModel &model,
                  const std::vector<SemanticType> &classArguments,
                  const std::vector<CompileTimeValue> &classValueArguments,
                  HirBody &body) {
    std::vector<HirStatementId> result;
    for (const StmtPtr &statement : statements) {
      if (const auto *pattern = stmtAs<StructuredBindingDecl>(statement.get());
          pattern && pattern->isRangeProjection()) {
        if (const auto *info = model.findStructuredBinding(*pattern)) {
          // Concrete semantic deltas die with the lowerer. HIR/MIR plans and
          // debug records still reference these declaration/expression roots.
          for (const auto &projection : info->rangeProjections)
            output.program.sourceStatementOwners_.push_back(projection);
          auto projections =
              lowerStatements(info->rangeProjections, model, classArguments,
                              classValueArguments, body);
          result.insert(result.end(), projections.begin(), projections.end());
        }
        continue;
      }
      if (const std::optional<HirStatementId> lowered =
              lowerStatement(statement.get(), model, classArguments,
                             classValueArguments, body)) {
        result.push_back(*lowered);
      }
    }
    return result;
  }

  [[nodiscard]] std::optional<HirStatementId>
  lowerStatement(const Stmt *statement, const SemanticModel &model,
                 const std::vector<SemanticType> &classArguments,
                 const std::vector<CompileTimeValue> &classValueArguments,
                 HirBody &body) {
    // Macro expansions lower inline, so statement and expression nesting is
    // bounded by CompileLimits::macroDepth rather than by written syntax.
    if (nativeStackNearlyExhausted())
      return onFreshNativeStack([&] {
        return lowerStatement(statement, model, classArguments,
                              classValueArguments, body);
      });
    return lowerStatementImpl(statement, model, classArguments,
                              classValueArguments, body);
  }

  [[nodiscard]] std::optional<HirStatementId>
  lowerStatementImpl(const Stmt *statement, const SemanticModel &model,
                     const std::vector<SemanticType> &classArguments,
                     const std::vector<CompileTimeValue> &classValueArguments,
                     HirBody &body) {
    if (statement == nullptr) {
      return std::nullopt;
    }
    // Semantics scoped a header init statement exactly like the first
    // statement of a block enclosing the whole statement. HIR publishes that
    // block, so cleanup, loans and exits use the ordinary block contract.
    const bool headerInitialized =
        std::exchange(initializedHeader, nullptr) == statement;
    if (const StmtPtr *initializer = headerInitializer(statement);
        initializer != nullptr && !headerInitialized) {
      std::vector<HirStatementId> statements;
      if (const auto lowered =
              lowerStatement(initializer->get(), model, classArguments,
                             classValueArguments, body))
        statements.push_back(*lowered);
      initializedHeader = statement;
      if (const auto lowered = lowerStatement(statement, model, classArguments,
                                              classValueArguments, body))
        statements.push_back(*lowered);
      return appendStatement({.kind = HirStatementKind::Block,
                              .source = statement,
                              .statements = std::move(statements)},
                             body);
    }
    if (const auto *block = stmtAs<BlockStmt>(statement)) {
      return appendStatement({.kind = HirStatementKind::Block,
                              .source = statement,
                              .unsafeBlock = block->isUnsafe(),
                              .statements = lowerStatements(
                                  block->statements(), model, classArguments,
                                  classValueArguments, body)},
                             body);
    }
    if (const auto *conditional = stmtAs<ConditionalStmt>(statement)) {
      std::vector<HirStatementId> statements;
      if (const StmtList *branch = conditional->activeBranch(target)) {
        statements = lowerStatements(*branch, model, classArguments,
                                     classValueArguments, body);
      }
      return appendStatement({.kind = HirStatementKind::CompileTimeBranch,
                              .source = statement,
                              .statements = std::move(statements)},
                             body);
    }
    if (stmtAs<CompileErrorDirective>(statement) != nullptr) {
      return std::nullopt;
    }
    if (stmtAs<StaticAssertDecl>(statement) != nullptr) {
      return std::nullopt;
    }
    if (const auto *expression = stmtAs<ExpressionStmt>(statement)) {
      if (const auto proof = model.immediateVoidCompletionProof(*expression)) {
        if (proof->expression() != expression->expression().get())
          lifecycleValid = false;
        body.immediateVoidCompletions.push_back(
            {.source = expression, .completionProof = proof});
        return appendStatement(
            {.kind = HirStatementKind::Expression, .source = statement}, body);
      }
      if (auto expansion = model.shareMacroExpansion(*expression)) {
        // A void template with no local return needs no result join. Preserve
        // the existing statement-only lowering and its exact loan endpoints.
        if (retainedSourceStatements.insert(expansion.get()).second)
          output.program.sourceStatementOwners_.push_back(expansion);
        std::vector<HirStatementId> statements;
        if (const auto child =
                lowerStatement(expansion.get(), model, classArguments,
                               classValueArguments, body))
          statements.push_back(*child);
        return appendStatement({.kind = HirStatementKind::Block,
                                .source = statement,
                                .statements = std::move(statements)},
                               body);
      }
      return appendStatement(
          {.kind = HirStatementKind::Expression,
           .source = statement,
           .value = lowerExpression(expression->expression(), model,
                                    classArguments, classValueArguments, body)},
          body);
    }
    if (const auto *forStatement = stmtAs<ForStmt>(statement)) {
      return appendStatement(
          {.kind = HirStatementKind::For,
           .source = statement,
           .condition =
               lowerExpression(forStatement->condition(), model, classArguments,
                               classValueArguments, body),
           .increment =
               lowerExpression(forStatement->increment(), model, classArguments,
                               classValueArguments, body),
           .initializer =
               lowerStatement(forStatement->initializer().get(), model,
                              classArguments, classValueArguments, body),
           .body = lowerStatement(forStatement->body().get(), model,
                                  classArguments, classValueArguments, body)},
          body);
    }
    if (const auto *rangeFor = stmtAs<RangeForStmt>(statement)) {
      const ResolvedRangeIterationInfo *resolved =
          model.findRangeIteration(*rangeFor);
      if (resolved != nullptr && resolved->consumingLowering)
        rangeFor = resolved->consumingLowering.get();
      const std::optional<HirStatementId> loweredBody =
          lowerStatement(rangeFor->lowered().get(), model, classArguments,
                         classValueArguments, body);
      const auto bindingFor = [&](const VariableDecl *declaration) {
        if (declaration == nullptr)
          return HirBindingId{0};
        const auto found =
            std::find_if(body.bindings.begin(), body.bindings.end(),
                         [&](const HirBinding &binding) {
                           return binding.variable == declaration;
                         });
        return found == body.bindings.end() ? HirBindingId{0} : found->id;
      };
      const auto valueFor = [&](const ExprPtr &expression) {
        if (!expression) {
          return HirValueId{0};
        }
        const HirValue *found = body.valueForSource(*expression);
        return found == nullptr ? HirValueId{0} : found->id;
      };
      const auto statementFor = [&](const Stmt *source) {
        if (source == nullptr)
          return HirStatementId{0};
        const auto found =
            std::find_if(body.statements.begin(), body.statements.end(),
                         [&](const HirStatement &candidate) {
                           return candidate.source == source;
                         });
        return found == body.statements.end() ? HirStatementId{0} : found->id;
      };
      HirRangeIteration range;
      if (resolved != nullptr) {
        range.consumingLowering = resolved->consumingLowering;
        range.strategy = resolved->strategy;
        range.rangeType = resolved->rangeType;
        range.iteratorType = resolved->iteratorType;
        range.sentinelType = resolved->sentinelType;
        range.elementType = resolved->elementType;
        range.elementAccess = resolved->elementAccess;
        range.beginFunction = resolved->beginFunction;
        range.endFunction = resolved->endFunction;
        range.compareFunction = resolved->compareFunction;
        range.dereferenceFunction = resolved->dereferenceFunction;
        range.incrementFunction = resolved->incrementFunction;
        range.arrayLength = resolved->arrayLength;
        range.ownsRangeTemporary = resolved->ownsRangeTemporary;
        range.nonBorrowingEndpoint = resolved->nonBorrowingEndpoint;
        range.materializesElementValue = resolved->materializesElementValue;
        range.elementBorrowsCursorRegions =
            resolved->elementBorrowsCursorRegions;
        range.disjointElements = resolved->disjointElements;
      }
      range.owner = bindingFor(rangeFor->ownerBinding());
      range.rangeCarrier = bindingFor(rangeFor->rangeBinding());
      range.iterator = bindingFor(rangeFor->iteratorBinding());
      range.sentinel = bindingFor(rangeFor->sentinelBinding());
      range.element = bindingFor(rangeFor->elementBinding());
      range.elementOwner = bindingFor(rangeFor->elementOwnerBinding());
      range.elementOwnerStatement =
          statementFor(rangeFor->elementOwnerBinding());
      range.source = rangeFor->ownerBinding() == nullptr
                         ? 0
                         : valueFor(rangeFor->ownerBinding()->initializer());
      range.begin = rangeFor->iteratorBinding() == nullptr
                        ? 0
                        : valueFor(rangeFor->iteratorBinding()->initializer());
      range.end = rangeFor->sentinelBinding() == nullptr
                      ? 0
                      : valueFor(rangeFor->sentinelBinding()->initializer());
      const auto *accessBinding = rangeFor->elementOwnerBinding() == nullptr
                                      ? rangeFor->elementBinding()
                                      : rangeFor->elementOwnerBinding();
      range.elementAccessValue =
          accessBinding == nullptr ? 0 : valueFor(accessBinding->initializer());
      range.coreLoop = statementFor(rangeFor->coreLoop());
      if (rangeFor->coreLoop() != nullptr) {
        range.comparison = valueFor(rangeFor->coreLoop()->condition());
        range.increment = valueFor(rangeFor->coreLoop()->increment());
      }
      return appendStatement(
          {.kind = HirStatementKind::RangeFor,
           .source = statement,
           .body = loweredBody,
           .rangeIteration =
               std::make_shared<const HirRangeIteration>(std::move(range))},
          body);
    }
    if (const auto *loop = stmtAs<ConstexprForStmt>(statement)) {
      // Each expanded element is an ordinary block; the sequence expression
      // itself is compile-time only and never executes.
      std::vector<HirStatementId> statements;
      if (const ConstexprForExpansion *expansion =
              model.findConstexprForExpansion(*loop)) {
        for (const ConstexprForIteration &iteration : expansion->iterations) {
          if (const std::optional<HirStatementId> lowered =
                  lowerStatement(iteration.block.get(), model, classArguments,
                                 classValueArguments, body)) {
            statements.push_back(*lowered);
          }
        }
      } else {
        // Deferred in the symbolic primary; concrete reanalysis expands it.
        lifecycleValid = false;
      }
      return appendStatement({.kind = HirStatementKind::CompileTimeBranch,
                              .source = statement,
                              .statements = std::move(statements)},
                             body);
    }
    if (const auto *ifStatement = stmtAs<IfStmt>(statement)) {
      if (ifStatement->isConstexpr()) {
        std::vector<HirStatementId> statements;
        if (const std::optional<bool> selected =
                model.findConstexprBranch(*ifStatement)) {
          const StmtPtr &branch =
              *selected ? ifStatement->thenBranch() : ifStatement->elseBranch();
          if (const std::optional<HirStatementId> lowered =
                  lowerStatement(branch.get(), model, classArguments,
                                 classValueArguments, body)) {
            statements.push_back(*lowered);
          }
        } else {
          // A symbolic primary is not an executable body. Concrete semantic
          // reanalysis must choose the branch before HIR can publish it.
          lifecycleValid = false;
        }
        return appendStatement({.kind = HirStatementKind::CompileTimeBranch,
                                .source = statement,
                                .statements = std::move(statements)},
                               body);
      }
      return appendStatement(
          {.kind = HirStatementKind::If,
           .source = statement,
           .condition =
               lowerExpression(ifStatement->condition(), model, classArguments,
                               classValueArguments, body),
           .body = lowerStatement(ifStatement->thenBranch().get(), model,
                                  classArguments, classValueArguments, body),
           .elseBranch =
               lowerStatement(ifStatement->elseBranch().get(), model,
                              classArguments, classValueArguments, body)},
          body);
    }
    if (const auto *loopControl = stmtAs<LoopControlStmt>(statement)) {
      return appendStatement(
          {.kind = loopControl->keyword().kind == TokenKind::BREAK
                       ? HirStatementKind::Break
                       : HirStatementKind::Continue,
           .source = statement},
          body);
    }
    if (const auto *returnStatement = stmtAs<ReturnStmt>(statement)) {
      std::optional<HirValueId> returned;
      if (const auto proof =
              model.emptyReturnConstructionProof(*returnStatement)) {
        if (proof->immediateRequired()) {
          if (!proof->immediateValue()) {
            lifecycleValid = false;
          } else {
            const SemanticType &type = proof->construction().constructedType;
            (void)enqueueClass(type);
            const HirValueId id = nextValueId++;
            body.values.push_back(
                {.id = id,
                 .kind = HirValueKind::Literal,
                 .info = {.type = type,
                          .category = ValueCategory::Value,
                          .access = AccessMode::ReadOnly,
                          .traits = instanceProvider->traitsFor(type)},
                 .constant = *proof->immediateValue(),
                 .programConstantSubstitution = true});
            body.emptyReturnConstructions.push_back(
                {.source = returnStatement,
                 .value = id,
                 .constructionProof = proof});
            returned = id;
          }
        } else {
          returned = lowerContextualConstructionAt(
              nullptr, returnStatement, proof->construction(), model,
              classArguments, classValueArguments, body);
        }
      } else {
        returned =
            lowerReturnExpression(returnStatement->value(), model,
                                  classArguments, classValueArguments, body);
      }
      return appendStatement({.kind = HirStatementKind::Return,
                              .source = statement,
                              .value = returned,
                              .resultRegion = activeResultRegion},
                             body);
    }
    if (const auto *switchStatement = stmtAs<SwitchStmt>(statement)) {
      const std::optional<HirValueId> subject =
          lowerExpression(switchStatement->expression(), model, classArguments,
                          classValueArguments, body);
      // Semantics decided that this switch consumes its subject. The hidden
      // owner precedes every arm binding, so failure drains and scope order
      // see it exactly where a local declared before the switch would be.
      const BindingInfo *consumedOwner =
          model.findConsumedSwitchSubject(*switchStatement);
      std::optional<HirBindingId> consumedSubject;
      if (consumedOwner != nullptr && subject) {
        consumedSubject =
            lowerSwitchSubject(*switchStatement, *consumedOwner, body);
      }
      std::vector<HirSwitchArm> arms;
      arms.reserve(switchStatement->arms().size());
      for (std::size_t armIndex = 0; armIndex < switchStatement->arms().size();
           ++armIndex) {
        const SwitchArm &arm = switchStatement->arms()[armIndex];
        HirSwitchArm loweredArm;
        loweredArm.labels.reserve(arm.labels.size());
        for (const SwitchLabel &label : arm.labels) {
          const ResolvedPayloadPatternInfo *payloadPattern =
              label.value ? model.findPayloadPattern(*label.value) : nullptr;
          std::optional<HirValueId> value;
          if (payloadPattern == nullptr) {
            value = lowerExpression(label.value, model, classArguments,
                                    classValueArguments, body);
          }
          const SwitchCaseValue *constant =
              label.value ? model.findSwitchCase(*label.value) : nullptr;
          loweredArm.labels.push_back(
              {.source = &label,
               .isDefault = label.isDefault(),
               .value = value,
               .constant = constant == nullptr
                               ? std::nullopt
                               : std::optional<SwitchCaseValue>{*constant}});
          if (payloadPattern != nullptr &&
              payloadPattern->consuming != consumedSubject.has_value()) {
            // Pattern and switch must agree on whether bindings move.
            lifecycleValid = false;
          }
          if (payloadPattern != nullptr && subject) {
            for (const PayloadBindingInfo &payload : payloadPattern->bindings) {
              if (payload.name == nullptr || payload.source == nullptr) {
                continue;
              }
              const HirBindingId binding =
                  lowerPayloadBinding(*payload.name, payload.binding, body);
              const HirValueId extraction = nextValueId++;
              const bool borrowed =
                  isReferencePayloadBinding(payload.extractionKind);
              const SemanticType extractedType =
                  borrowed ? payload.binding.type.arguments.front()
                           : payload.binding.type;
              body.values.push_back(
                  {.id = extraction,
                   .kind = HirValueKind::PayloadExtraction,
                   .source = payload.source,
                   .info = {.type = extractedType,
                            .category = borrowed ? ValueCategory::Place
                                                 : ValueCategory::Value,
                            .access = borrowed
                                          ? payload.binding.type.referenceAccess
                                          : AccessMode::ReadOnly,
                            .traits =
                                instanceProvider->traitsFor(extractedType)},
                   .operands = {*subject},
                   .enumOwner = payloadPattern->owner,
                   .enumVariant = payloadPattern->variantIndex,
                   .payloadIndex = payload.payloadIndex,
                   .payloadExtractionKind = payload.extractionKind});
              output.program.sourceValueIds[payload.source].push_back(
                  extraction);
              loweredArm.payloadBindings.push_back(
                  {.binding = binding, .value = extraction});
            }
          }
        }
        loweredArm.statements = lowerStatements(
            arm.statements, model, classArguments, classValueArguments, body);
        arms.push_back(std::move(loweredArm));
      }
      return appendStatement(
          {.kind = HirStatementKind::Switch,
           .source = statement,
           .binding = consumedSubject,
           .value = subject,
           .switchArms = std::move(arms),
           .exhaustiveSwitch = model.isExhaustiveSwitch(*switchStatement),
           .conditionalPattern = switchStatement->isIfCase()},
          body);
    }
    if (const auto *structured = stmtAs<StructuredBindingDecl>(statement)) {
      const StructuredBindingInfo *info =
          model.findStructuredBinding(*structured);
      const BindingInfo sourceInfo =
          info == nullptr ? makeBindingInfo(SemanticType::Unknown)
                          : info->source;
      const HirBindingId source =
          lowerStructuredSource(*structured, sourceInfo, body);
      const std::optional<HirValueId> value =
          lowerExpression(structured->initializer(), model, classArguments,
                          classValueArguments, body);
      std::vector<HirStructuredBindingElement> bindings;
      if (info != nullptr) {
        bindings.reserve(info->elements.size());
        for (const StructuredBindingElementInfo &element : info->elements) {
          if (element.declaration == nullptr) {
            continue;
          }
          HirStructuredBindingElement lowered{
              .binding =
                  lowerBinding(*element.declaration, element.binding, body),
              .projection =
                  element.projection ==
                          StructuredBindingProjectionKind::ArrayElement
                      ? HirStructuredBindingProjectionKind::ArrayElement
                      : HirStructuredBindingProjectionKind::Field,
              .field = element.field};
          if (element.projection ==
              StructuredBindingProjectionKind::ArrayElement) {
            lowered.index = lowerStructuredIndex(element.index, body);
          }
          bindings.emplace_back(std::move(lowered));
        }
      }
      return appendStatement({.kind = HirStatementKind::StructuredBinding,
                              .source = statement,
                              .binding = source,
                              .value = value,
                              .structuredBindings = std::move(bindings)},
                             body);
    }
    if (const auto *variable = stmtAs<VariableDecl>(statement)) {
      // The module plan owns this initializer and its lifetime.
      if (variable->isStatic() && !variable->isThreadLocal())
        return std::nullopt;
      return appendStatement(
          {.kind = HirStatementKind::Variable,
           .source = statement,
           .binding = lowerBinding(*variable, model, body),
           .value = lowerExpression(variable->initializer(), model,
                                    classArguments, classValueArguments, body)},
          body);
    }
    if (const auto *doWhile = stmtAs<DoWhileStmt>(statement)) {
      const std::optional<HirStatementId> loweredBody =
          lowerStatement(doWhile->body().get(), model, classArguments,
                         classValueArguments, body);
      const std::optional<HirValueId> loweredCondition =
          lowerExpression(doWhile->condition(), model, classArguments,
                          classValueArguments, body);
      return appendStatement({.kind = HirStatementKind::DoWhile,
                              .source = statement,
                              .condition = loweredCondition,
                              .body = loweredBody},
                             body);
    }
    if (const auto *whileStatement = stmtAs<WhileStmt>(statement)) {
      return appendStatement(
          {.kind = HirStatementKind::While,
           .source = statement,
           .condition =
               lowerExpression(whileStatement->condition(), model,
                               classArguments, classValueArguments, body),
           .body = lowerStatement(whileStatement->body().get(), model,
                                  classArguments, classValueArguments, body)},
          body);
    }
    if (stmtAs<EmptyStmt>(statement) != nullptr ||
        stmtAs<UsingDecl>(statement) != nullptr) {
      return appendStatement(
          {.kind = HirStatementKind::Empty, .source = statement}, body);
    }
    return std::nullopt;
  }

  [[nodiscard]] std::vector<SemanticType> receiverClassArguments(
      const ExprPtr &callee, const FunctionInfo &target,
      const SemanticType &dispatchOwner, const SemanticModel &model,
      const std::vector<SemanticType> &currentClassArguments) const {
    if (target.ownerClass == 0) {
      return {};
    }
    if (dispatchOwner.kind == SemanticType::Class &&
        dispatchOwner.classId == target.ownerClass) {
      return dispatchOwner.arguments;
    }
    if (const auto *member = exprAs<Get>(callee.get())) {
      SemanticType receiver = model.typeOf(*member->object());
      if (receiver.kind == SemanticType::RawPointer &&
          receiver.arguments.size() == 1) {
        // Copy before assignment: the pointee lives inside the vector the
        // assignment replaces, so a direct self-assign reads freed storage.
        SemanticType pointee = receiver.arguments.front();
        receiver = std::move(pointee);
      }
      if (receiver.kind == SemanticType::Class &&
          receiver.classId == target.ownerClass) {
        return receiver.arguments;
      }
      if (const ResolvedOperatorInfo *arrow = model.findOperator(*member);
          arrow != nullptr &&
          arrow->returnType.kind == SemanticType::Reference &&
          !arrow->returnType.arguments.empty()) {
        receiver = arrow->returnType.arguments.front();
        if (receiver.kind == SemanticType::Class &&
            receiver.classId == target.ownerClass) {
          return receiver.arguments;
        }
      }
    }
    return currentClassArguments;
  }

  [[nodiscard]] std::vector<CompileTimeValue> receiverClassValueArguments(
      const ExprPtr &callee, const FunctionInfo &target,
      const SemanticType &dispatchOwner, const SemanticModel &model,
      const std::vector<CompileTimeValue> &currentClassArguments) const {
    if (target.ownerClass == 0) {
      return {};
    }
    if (dispatchOwner.kind == SemanticType::Class &&
        dispatchOwner.classId == target.ownerClass) {
      return dispatchOwner.valueArguments;
    }
    if (const auto *member = exprAs<Get>(callee.get())) {
      SemanticType receiver = model.typeOf(*member->object());
      if (receiver.kind == SemanticType::RawPointer &&
          receiver.arguments.size() == 1) {
        SemanticType pointee = receiver.arguments.front();
        receiver = std::move(pointee);
      }
      if (receiver.kind == SemanticType::Class &&
          receiver.classId == target.ownerClass) {
        return receiver.valueArguments;
      }
      if (const ResolvedOperatorInfo *arrow = model.findOperator(*member);
          arrow != nullptr &&
          arrow->returnType.kind == SemanticType::Reference &&
          !arrow->returnType.arguments.empty()) {
        receiver = arrow->returnType.arguments.front();
        if (receiver.kind == SemanticType::Class &&
            receiver.classId == target.ownerClass) {
          return receiver.valueArguments;
        }
      }
    }
    return currentClassArguments;
  }

  [[nodiscard]] HirLambdaId
  lowerLambda(const Lambda &lambda, const SemanticModel &model,
              const std::vector<SemanticType> &classArguments,
              const std::vector<CompileTimeValue> &classValueArguments) {
    const LambdaInfo *info = model.findLambda(lambda);
    if (info == nullptr) {
      return 0;
    }
    const SemanticType type =
        info->specialization ? info->type : model.typeOf(lambda);
    // The concrete semantic delta expires before MIR and debug consumers
    // finish using the specialized parameter and body nodes.
    if (info->specialization)
      output.program.sourceStatementOwners_.push_back(info->specialization);
    auto &written = lambdaTargets[info->id];
    for (const auto &[candidate, id] : written)
      if (candidate == type)
        return demand(DemandKind::Lambda, id);

    const HirLambdaId id = output.program.lambdas.size() + 1;
    written.emplace_back(type, id);
    programLambdaTargets[info->id].emplace_back(type, id);
    output.program.lambdas.push_back({.id = id});
    (void)demand(DemandKind::Lambda, id);
    const DemandScope demandScope(*this, DemandKind::Lambda, id);

    (void)enqueueClass(info->returnType);
    for (const SemanticType &parameterType : info->parameterTypes) {
      (void)enqueueClass(parameterType);
    }
    for (const LambdaCaptureInfo &capture : info->captures) {
      (void)enqueueClass(capture.type);
    }

    HirBody body;
    const std::string enclosingSourceFunctionName = currentSourceFunctionName;
    currentSourceFunctionName =
        enclosingSourceFunctionName.empty()
            ? "<lambda>"
            : enclosingSourceFunctionName + "::<lambda>";
    std::vector<HirBindingId> parameterBindings;
    parameterBindings.reserve(lambda.parameters().size());
    for (const Parameter &parameter : lambda.parameters()) {
      parameterBindings.push_back(lowerBinding(parameter, model, body));
    }
    if (info->kept) {
      currentSourceFunctionName = enclosingSourceFunctionName;
      // Semantics did not check the body, so nothing else can stand for it.
      if (!bindApplicationLambda(id, *info->kept))
        lifecycleValid = false;
    } else {
      const auto enclosingResultRegion = std::exchange(activeResultRegion, 0);
      body.roots = lowerStatements(lambda.body(), model, classArguments,
                                   classValueArguments, body);
      activeResultRegion = enclosingResultRegion;
      currentSourceFunctionName = enclosingSourceFunctionName;
      finalizeLifetimes(body, model);
      ensurePlaceDomain(body);
      captureSourceDebug(SourceDebugBodyKind::Lambda, &lambda, model, body);
    }
    std::vector<bool> captureRequiresActiveCleanup;
    captureRequiresActiveCleanup.reserve(info->captures.size());
    for (const LambdaCaptureInfo &capture : info->captures) {
      captureRequiresActiveCleanup.push_back(
          instanceProvider->requiresActiveCleanupFor(capture.type));
    }
    output.program.lambdas[id - 1] = {
        .id = id,
        .environment = info->environmentType
                           ? lambdaTargetFor(*info->environmentType)
                           : std::nullopt,
        .declaration = info->id,
        .source = &lambda,
        .type = type,
        .returnType = info->returnType,
        .parameterTypes = info->parameterTypes,
        .parameterBindings = std::move(parameterBindings),
        .captures = info->captures,
        .capability = info->capability,
        .captureRequiresActiveCleanup = std::move(captureRequiresActiveCleanup),
        .traits = info->traits,
        .lifecycleBoundBorrowCarrier =
            instanceProvider->lifecycleBoundBorrowCarrierFor(type),
        .returnBorrowOrigin = info->returnBorrowOrigin,
        .returnBorrowParameter = info->returnBorrowParameter,
        .returnBorrowAccess = info->returnBorrowAccess,
        .async = info->async,
        .returnBorrowParameters = info->returnBorrowParameters,
        .body = std::move(body),
        .bodyOmitted = info->kept != nullptr,
    };
    if (info->written)
      output.program.lambdaChecks_.emplace(
          id, std::make_shared<const LambdaInfo>(*info));
    output.program.lambdas[id - 1].code =
        info->kept ? info->kept->code
                   : codeDigest(output.program.lambdas[id - 1].body);
    completeBody(MirBodyKind::Lambda, id);
    if (info->async) {
      HirLambda &lowered = output.program.lambdas[id - 1];
      if (lowered.returnType.kind == SemanticType::Class &&
          lowered.returnType.arguments.size() == 1)
        lowered.asyncResultType = lowered.returnType.arguments.front();
      else
        lifecycleValid = false;
      const auto completion = asyncCompletionTarget();
      output.program.lambdas[id - 1].asyncCompletionTarget = completion;
    }
    return id;
  }

  // Two lambdas with the same digest are most likely the same code. It has no
  // position, and nothing of a lambda in this one.
  static std::uint64_t codeDigest(const HirBody &body) {
    std::string text;
    for (const auto &value : body.values) {
      text += std::to_string(static_cast<unsigned>(value.kind));
      text += ' ';
      if (value.source)
        text += expressionAnchorToken(*value.source).lexeme;
      text += '\n';
    }
    return sourceTextDigest(text);
  }

  // The scheduler's completion hook, bound by trusted declaration identity.
  // A program without the run queue keeps the target absent; code generation
  // then reports it.
  [[nodiscard]] std::optional<HirFunctionInstanceId> asyncCompletionTarget() {
    const FunctionInfo *completion = baseModel->asyncCompletionFunction();
    if (completion == nullptr)
      return std::nullopt;
    const HirFunctionInstanceId target =
        enqueueFunction(*completion, {}, {}, {}, {}, completion->returnType,
                        completion->parameterTypes);
    return target == 0 ? std::nullopt : std::optional{target};
  }

  [[nodiscard]] bool orderedValueParameterType(const SemanticType &type) const {
    switch (type.kind) {
    case SemanticType::Int8:
    case SemanticType::Int16:
    case SemanticType::Int32:
    case SemanticType::Int64:
    case SemanticType::UInt8:
    case SemanticType::UInt16:
    case SemanticType::UInt32:
    case SemanticType::UInt64:
    case SemanticType::Float:
    case SemanticType::Double:
    case SemanticType::Bool:
    case SemanticType::Char:
    case SemanticType::StringView:
    case SemanticType::CString:
    case SemanticType::NullPtr:
    case SemanticType::RawPointer:
      return true;
    case SemanticType::Array: {
      // A concrete, cleanup-free array is an ordinary by-value snapshot, not
      // a decayed pointer or a borrowed pack element. Owning/borrow-carrying
      // arrays still require their explicit lifetime transport representation.
      const SemanticType *leaf = &type;
      while (leaf->kind == SemanticType::Array) {
        if (leaf->arguments.size() != 1 || leaf->arrayLength == 0 ||
            leaf->arrayLengthParameterId != 0)
          return false;
        leaf = &leaf->arguments.front();
      }
      const auto traits = instanceProvider->traitsFor(type);
      return traits.copyable && !traits.containsBorrowedState &&
             !instanceProvider->requiresActiveCleanupFor(type);
    }
    case SemanticType::NativeFunction:
      // A named native callback value is a passive pointer, not a confined
      // GTI callable. Packs retain its exact native signature by value.
      return type.hasNativeFunctionShape();
    case SemanticType::FunctionItem:
      // Exact namespace identities have no environment to transfer or drop.
      return type.hasFunctionItemShape();
    case SemanticType::Enum:
      return !instanceProvider->requiresActiveCleanupFor(type);
    default:
      return false;
    }
  }

  [[nodiscard]] bool
  orderedOwningParameterType(const SemanticType &type) const {
    return type.kind == SemanticType::Class ||
           type.kind == SemanticType::Lambda ||
           (type.kind == SemanticType::Enum &&
            instanceProvider->requiresActiveCleanupFor(type));
  }

  [[nodiscard]] static bool classAssignmentResult(const HirValue &value) {
    switch (value.kind) {
    case HirValueKind::Assignment:
    case HirValueKind::MemberSet:
    case HirValueKind::IndexSet:
    case HirValueKind::DereferenceSet:
    case HirValueKind::PlaceSet:
      return value.info.type.kind == SemanticType::Class &&
             value.info.category == ValueCategory::Value &&
             value.info.traits.copyable &&
             !value.info.traits.containsBorrowedState;
    default:
      return false;
    }
  }

  [[nodiscard]] std::optional<std::vector<HirCallArgument>> orderedArguments(
      const std::vector<HirValueId> &arguments,
      const std::vector<SemanticType> &parameterTypes, const HirBody &body,
      std::size_t explicitArgumentCount =
          std::numeric_limits<std::size_t>::max(),
      std::span<const std::size_t> ephemeralBorrowArguments = {}) const {
    if (arguments.size() != parameterTypes.size()) {
      return std::nullopt;
    }
    const std::unordered_set<std::size_t> ephemeralBorrowSet(
        ephemeralBorrowArguments.begin(), ephemeralBorrowArguments.end());
    if (ephemeralBorrowSet.size() != ephemeralBorrowArguments.size() ||
        std::any_of(ephemeralBorrowSet.begin(), ephemeralBorrowSet.end(),
                    [&](std::size_t index) {
                      return index >= arguments.size() ||
                             index >= explicitArgumentCount;
                    })) {
      return std::nullopt;
    }

    std::vector<HirCallArgument> result;
    result.reserve(arguments.size());
    for (std::size_t index = 0; index < arguments.size(); ++index) {
      HirValueId source = arguments[index];
      const HirValue *input = body.findValue(source);
      const SemanticType &parameter = parameterTypes[index];
      if (input == nullptr || input->kind == HirValueKind::PackExpansion) {
        return std::nullopt;
      }

      HirCallInputKind kind = HirCallInputKind::Value;
      if (ephemeralBorrowSet.contains(index)) {
        while (input != nullptr && input->kind == HirValueKind::Grouping &&
               input->operands.size() == 1) {
          source = input->operands.front();
          input = body.findValue(source);
        }
        // Semantics admitted a fresh class, struct or payload-enum value.
        if (input == nullptr || parameter.kind != SemanticType::Reference ||
            parameter.referenceAccess != AccessMode::ReadOnly ||
            parameter.arguments.size() != 1 ||
            parameter.arguments.front() != input->info.type ||
            !isTemporaryBorrowReferentType(input->info.type) ||
            input->info.category != ValueCategory::Value ||
            (input->info.traits.containsBorrowedState &&
             input->info.type.kind != SemanticType::Class &&
             input->info.type.kind != SemanticType::StringView &&
             (input->kind != HirValueKind::Lambda ||
              input->captureBorrowDependencies.empty()))) {
          return std::nullopt;
        }
        kind = HirCallInputKind::ReadTemporaryBorrow;
      } else if (parameter.kind == SemanticType::Reference) {
        kind = parameter.referenceAccess == AccessMode::Mutable
                   ? HirCallInputKind::MutableBorrow
                   : HirCallInputKind::ReadBorrow;
      } else if (orderedValueParameterType(parameter)) {
        kind = HirCallInputKind::Value;
      } else if (!orderedOwningParameterType(parameter) ||
                 input->info.type != parameter ||
                 (input->info.traits.containsBorrowedState &&
                  parameter.kind != SemanticType::Class &&
                  parameter.kind != SemanticType::Enum &&
                  !(parameter.kind == SemanticType::Lambda &&
                    input->kind == HirValueKind::Lambda &&
                    !input->captureBorrowDependencies.empty()))) {
        return std::nullopt;
      } else if (input->info.category == ValueCategory::Place &&
                 input->info.traits.copyable) {
        kind = HirCallInputKind::CopyValue;
      } else if (classAssignmentResult(*input)) {
        // The result of a built-in class assignment is a copy of its
        // committed destination; passing it by value stages that copy.
        kind = HirCallInputKind::CopyValue;
      } else if (input->info.category == ValueCategory::Value &&
                 input->info.traits.movable &&
                 (!input->info.traits.containsBorrowedState ||
                  input->kind != HirValueKind::Call ||
                  !input->functionTarget)) {
        kind = HirCallInputKind::MoveValue;
      } else if (input->kind == HirValueKind::Call && input->functionTarget &&
                 input->borrowOrigin != BorrowOriginKind::None &&
                 input->info.category == ValueCategory::Value &&
                 input->info.traits.movable &&
                 input->info.traits.containsBorrowedState) {
        kind = HirCallInputKind::MoveBorrowedTemporary;
      } else {
        return std::nullopt;
      }

      result.push_back({.parameterIndex = index,
                        .value = source,
                        .parameterType = parameter,
                        .kind = kind,
                        .defaultArgument = index >= explicitArgumentCount});
    }
    return result;
  }

  [[nodiscard]] std::optional<std::vector<HirCallArgument>>
  orderedConstructorArguments(
      const HirValue &constructor, const std::vector<HirValueId> &arguments,
      const std::vector<SemanticType> &parameterTypes, const HirBody &body,
      std::size_t explicitArgumentCount,
      std::span<const std::size_t> ephemeralBorrowArguments = {}) const {
    if (!constructor.constructorTarget ||
        constructor.constructorKind != ConstructorKind::Ordinary ||
        (constructor.intrinsic != IntrinsicKind::None &&
         constructor.intrinsic != IntrinsicKind::AllocateUniqueOwner)) {
      return std::nullopt;
    }
    return orderedArguments(arguments, parameterTypes, body,
                            explicitArgumentCount, ephemeralBorrowArguments);
  }

  // A result that borrows from a temporary borrows the object that the
  // statement ends, so the call must not work on a copy of it. The temporary
  // then ends as one with a destructor does, also if its cleanup is empty.
  [[nodiscard]] CallReceiverMode receiverModeOf(const HirValue &call,
                                                HirValueId receiver,
                                                CallReceiverMode mode,
                                                const HirBody &body) const {
    const HirValue *owner = body.findValue(receiver);
    return mode == CallReceiverMode::Value && owner != nullptr &&
                   owner->info.type.kind == SemanticType::Class &&
                   owner->info.category == ValueCategory::Value &&
                   !owner->info.traits.containsBorrowedState &&
                   call.info.traits.containsBorrowedState &&
                   call.borrowOrigin == BorrowOriginKind::Receiver
               ? CallReceiverMode::FreshTemporaryRead
               : mode;
  }

  [[nodiscard]] std::optional<HirCallReceiver>
  orderedReceiver(HirValueId receiver, ReceiverMutability mutability,
                  CallReceiverMode receiverMode, const HirBody &body) const {
    HirValueId source = receiver;
    const HirValue *input = body.findValue(source);
    while (input != nullptr && input->kind == HirValueKind::Grouping &&
           input->operands.size() == 1 &&
           (input->retainedReceiverProjection ||
            (receiverMode == CallReceiverMode::Value &&
             input->info.type.kind == SemanticType::Class &&
             input->info.traits.containsBorrowedState))) {
      source = input->operands.front();
      input = body.findValue(source);
    }
    if (input == nullptr) {
      return std::nullopt;
    }

    // A selected raw member call borrows its pointee, not the pointer value
    // or the member-access expression's function type. Preserve that exact
    // source identity so MIR can evaluate the pointer once before arguments.
    if (input->kind == HirValueKind::MemberAccess &&
        input->unsafeOperation == UnsafeOperationKind::RawMember &&
        input->info.category != ValueCategory::Place &&
        input->operands.size() == 1 &&
        (receiverMode == CallReceiverMode::ReadOnlyPlace ||
         receiverMode == CallReceiverMode::MutablePlace)) {
      const HirValue *pointer = body.findValue(input->operands.front());
      if (pointer == nullptr ||
          pointer->info.type.kind != SemanticType::RawPointer ||
          pointer->info.type.arguments.size() != 1) {
        return std::nullopt;
      }
      return HirCallReceiver{
          .value = source,
          .kind = receiverMode == CallReceiverMode::MutablePlace
                      ? HirCallInputKind::MutableBorrow
                      : HirCallInputKind::ReadBorrow,
          .type = pointer->info.type.arguments.front(),
      };
    }

    HirCallInputKind kind = HirCallInputKind::Value;
    const bool temporaryReceiver =
        receiverMode == CallReceiverMode::FreshTemporaryRead ||
        receiverMode == CallReceiverMode::FreshTemporaryMutable;
    if (temporaryReceiver) {
      while (input != nullptr && input->kind == HirValueKind::Grouping &&
             input->operands.size() == 1) {
        source = input->operands.front();
        input = body.findValue(source);
      }
      if (input == nullptr || input->info.type.kind != SemanticType::Class ||
          input->info.category != ValueCategory::Value) {
        return std::nullopt;
      }
      kind = receiverMode == CallReceiverMode::FreshTemporaryMutable
                 ? HirCallInputKind::MutableTemporaryBorrow
                 : HirCallInputKind::ReadTemporaryBorrow;
    }
    const bool consumesReceiver = receiverMode == CallReceiverMode::Consuming ||
                                  mutability == ReceiverMutability::Consuming;
    if (consumesReceiver) {
      if ((input->info.type.kind != SemanticType::Class &&
           input->info.type.kind != SemanticType::Lambda) ||
          input->info.category != ValueCategory::Value ||
          !input->info.traits.movable ||
          (input->info.traits.containsBorrowedState &&
           input->info.type.kind != SemanticType::Class)) {
        return std::nullopt;
      }
      while (input->kind == HirValueKind::Grouping &&
             input->operands.size() == 1) {
        source = input->operands.front();
        input = body.findValue(source);
        if (input == nullptr)
          return std::nullopt;
      }
      kind = input->retainedReceiverProjection
                 ? HirCallInputKind::RetainedReceiver
             : input->kind == HirValueKind::Move
                 ? HirCallInputKind::MoveValue
                 : HirCallInputKind::MutableTemporaryBorrow;
    } else if (!temporaryReceiver &&
               input->info.category == ValueCategory::Place) {
      kind = receiverMode == CallReceiverMode::MutablePlace
                 ? HirCallInputKind::MutableBorrow
                 : HirCallInputKind::ReadBorrow;
    } else if (!temporaryReceiver && receiverMode != CallReceiverMode::Value) {
      return std::nullopt;
    } else if (!temporaryReceiver && input->kind == HirValueKind::Move &&
               input->info.type.kind == SemanticType::Lambda &&
               input->info.traits.drop == DropKind::Lexical &&
               instanceProvider->requiresActiveCleanupFor(input->info.type)) {
      // Moving an environment and invoking it are distinct operations. Even a
      // read-only invocation must stage the explicitly moved owner as such;
      // its full-expression obligation, not the call, retains capture cleanup.
      // A cleanup-free environment has no such obligation, so it keeps its
      // ordinary value stage, as in MIR's pack schedule; the preceding Move
      // still records source consumption.
      kind = HirCallInputKind::MoveValue;
    }

    return HirCallReceiver{
        .value = source,
        .kind = kind,
        .type = input->info.type,
    };
  }

  [[nodiscard]] ExpressionInfo
  operatorResultInfo(const ResolvedOperatorInfo &resolved) const {
    SemanticType type = resolved.returnType;
    ValueCategory category = ValueCategory::Value;
    AccessMode access = AccessMode::ReadOnly;
    if (type.kind == SemanticType::Reference && type.arguments.size() == 1) {
      access = type.referenceAccess;
      SemanticType referent = type.arguments.front();
      type = std::move(referent);
      category = ValueCategory::Place;
    }
    return {.type = type,
            .category = category,
            .access = access,
            .traits = instanceProvider->traitsFor(type)};
  }

  [[nodiscard]] static bool isAssignmentOperator(OverloadedOperator kind) {
    switch (kind) {
    case OverloadedOperator::Assignment:
    case OverloadedOperator::AddAssign:
    case OverloadedOperator::SubtractAssign:
    case OverloadedOperator::MultiplyAssign:
    case OverloadedOperator::DivideAssign:
    case OverloadedOperator::RemainderAssign:
    case OverloadedOperator::BitwiseAndAssign:
    case OverloadedOperator::BitwiseOrAssign:
    case OverloadedOperator::BitwiseXorAssign:
    case OverloadedOperator::ShiftLeftAssign:
    case OverloadedOperator::ShiftRightAssign:
      return true;
    default:
      return false;
    }
  }

  static void recordStoredReferenceAccess(HirValue &value,
                                          const SemanticModel &model) {
    if ((value.kind == HirValueKind::MemberAccess ||
         value.kind == HirValueKind::MemberSet) &&
        value.symbol != 0) {
      const SymbolRecord *member = model.database().findSymbol(value.symbol);
      value.storedReferenceAccess =
          member != nullptr && member->type.kind == SemanticType::Reference;
    }
  }

  void configureOperatorCall(HirValue &value,
                             const ResolvedOperatorInfo &resolved,
                             HirBody &body) {
    value.info = operatorResultInfo(resolved);
    value.parameterTypes = resolved.parameterTypes;
    value.dispatch = resolved.dispatch;
    value.dispatchOwner = resolved.dispatchOwner;
    value.borrowOrigin = resolved.borrowOrigin;
    value.borrowArgument = resolved.borrowArgument;
    value.borrowAccess = resolved.borrowAccess;
    value.borrowArguments = resolved.borrowArguments;
    value.borrowFields = resolved.borrowFields;
    value.callableBoundary = resolved.boundary;
    if (resolved.receiverMode == CallReceiverMode::Consuming)
      value.callableInvocation = resolved.capability;
    value.definedFailure.propagation =
        resolved.dispatch == CallDispatch::Virtual
            ? FailurePropagationKind::VirtualCall
            : FailurePropagationKind::DirectCall;
    if (value.operands.empty()) {
      lifecycleValid = false;
      return;
    }

    const HirValueId receiverValue = value.operands.front();
    value.receiver = receiverValue;
    if (const FunctionInfo *target =
            baseModel->findFunction(resolved.function)) {
      SemanticType ownerType = resolved.dispatchOwner;
      if (ownerType.kind != SemanticType::Class ||
          ownerType.classId != target->ownerClass) {
        if (const HirValue *receiver = body.findValue(receiverValue)) {
          ownerType = receiver->info.type;
        }
      }
      value.functionTarget = enqueueFunction(
          *target,
          ownerType.kind == SemanticType::Class ? ownerType.arguments.items()
                                                : std::vector<SemanticType>{},
          ownerType.kind == SemanticType::Class
              ? ownerType.valueArguments
              : std::vector<CompileTimeValue>{},
          {}, {}, resolved.returnType, resolved.parameterTypes,
          operatorInstantiationSite(value.source));
    }

    if (!value.functionTarget ||
        value.operands.size() != resolved.parameterTypes.size() + 1) {
      lifecycleValid = false;
      return;
    }
    std::vector<HirValueId> arguments(value.operands.begin() + 1,
                                      value.operands.end());
    const std::optional<HirCallReceiver> plannedReceiver =
        orderedReceiver(receiverValue, resolved.receiverMutability,
                        resolved.receiverMode, body);
    const std::optional<std::vector<HirCallArgument>> plannedArguments =
        orderedArguments(arguments, resolved.parameterTypes, body,
                         std::numeric_limits<std::size_t>::max(),
                         resolved.ephemeralBorrowArguments);
    if (!plannedReceiver || !plannedArguments) {
      lifecycleValid = false;
      return;
    }
    value.callPlan = HirCallPlan{.receiver = *plannedReceiver,
                                 .arguments = *plannedArguments};
  }

  // The selected checked access step of a `->` member whose receiver is an
  // ordinary argument. Its reference result is the place the member names.
  [[nodiscard]] HirValueId
  lowerArrowAccessCall(HirValueId receiver,
                       const ResolvedOperatorInfo &resolved, const Expr &member,
                       HirBody &body) {
    HirValue arrowCall{.id = nextValueId++,
                       .kind = HirValueKind::Call,
                       .source = &member,
                       .operands = {receiver}};
    configureOperatorCall(arrowCall, resolved, body);
    (void)enqueueClass(arrowCall.info.type);
    const HirValueId arrowId = arrowCall.id;
    body.values.push_back(std::move(arrowCall));
    output.program.sourceValueIds[&member].push_back(arrowId);
    return arrowId;
  }

  [[nodiscard]] HirValueId splitOverloadedArrowProjection(
      HirValue value, const ResolvedOperatorInfo &resolved, HirBody &body) {
    const HirValueId receiver = value.operands.front();
    HirValue arrowCall{
        .id = value.id,
        .kind = HirValueKind::Call,
        .source = value.source,
        .info = operatorResultInfo(resolved),
        .operands = {receiver},
        .parameterTypes = value.parameterTypes,
        .definedFailure = {},
        .borrowOrigin = value.borrowOrigin,
        .borrowArgument = value.borrowArgument,
        .borrowAccess = value.borrowAccess,
        .borrowArguments = value.borrowArguments,
        .borrowFields = value.borrowFields,
        .borrowPlace = value.borrowPlace,
        .dispatch = value.dispatch,
        .dispatchOwner = value.dispatchOwner,
        .receiver = receiver,
        .functionTarget = value.functionTarget,
        .callableBoundary = value.callableBoundary,
    };
    // For a store the source expression's failure facts describe assignment,
    // not the separately selected checked-access call.
    arrowCall.definedFailure.propagation =
        resolved.dispatch == CallDispatch::Virtual
            ? FailurePropagationKind::VirtualCall
            : FailurePropagationKind::DirectCall;
    if (const std::optional<HirCallReceiver> planned =
            orderedReceiver(receiver, resolved.receiverMutability,
                            resolved.receiverMode, body)) {
      arrowCall.callPlan = HirCallPlan{.receiver = *planned, .arguments = {}};
    } else {
      lifecycleValid = false;
    }
    (void)enqueueClass(arrowCall.info.type);

    const HirValueId arrowId = arrowCall.id;
    value.id = nextValueId++;
    value.operands.front() = arrowId;
    // A read carries its access token; a store carries its assignment token.
    // Both project from the selected arrow call, but a store must retain '='.
    if (value.kind == HirValueKind::MemberAccess) {
      value.operation = TokenKind::DOT;
    }
    value.parameterTypes.clear();
    value.intrinsic = IntrinsicKind::None;
    value.synchronization = {};
    if (value.kind == HirValueKind::MemberSet) {
      // A built-in compound store retains its checked arithmetic outcomes.
      // Only the selected access call's propagation belongs to arrowCall.
      value.definedFailure.propagation = FailurePropagationKind::None;
    } else {
      value.definedFailure = {};
    }
    value.borrowOrigin = BorrowOriginKind::None;
    value.borrowArgument = 0;
    value.borrowAccess = AccessMode::ReadOnly;
    value.borrowPlace.reset();
    value.dispatch = CallDispatch::Static;
    value.dispatchOwner = SemanticType::Unknown;
    value.receiver.reset();
    value.callPlan.reset();
    value.functionTarget.reset();
    value.callableArguments.clear();
    value.callableBoundary.reset();
    value.callableInvocation.reset();

    const HirValueId projectionId = value.id;
    body.values.push_back(std::move(arrowCall));
    body.values.push_back(std::move(value));
    output.program.sourceValueIds[body.values[body.values.size() - 2].source]
        .push_back(arrowId);
    output.program.sourceValueIds[body.values.back().source].push_back(
        projectionId);
    return projectionId;
  }

  [[nodiscard]] static bool sourceLocationIntrinsic(IntrinsicKind intrinsic) {
    return intrinsic == IntrinsicKind::SourceFileName ||
           intrinsic == IntrinsicKind::SourceFunctionName ||
           intrinsic == IntrinsicKind::SourceLine ||
           intrinsic == IntrinsicKind::SourceColumn;
  }

  [[nodiscard]] SourceLocationLiteral
  sourceLocationAt(const Token &token) const {
    return {.file = token.source.text(),
            .function = currentSourceFunctionName,
            .line = static_cast<std::uint32_t>(std::max(token.line, 0)),
            // Token offsets are retained, but HIR does not own source text or
            // line starts. Zero is the standard unavailable-column value.
            .column = 0};
  }

  [[nodiscard]] SourceLocationLiteral sourceLocationAt(const Call &call) const {
    return sourceLocationAt(call.leftParen() ? *call.leftParen()
                                             : call.paren());
  }

  [[nodiscard]] static SourceSpan callInstantiationSite(const Call &call) {
    const Expr *callee = call.callee().get();
    while (const auto *group = exprAs<Grouping>(callee))
      callee = group->expression().get();
    if (const auto *name = exprAs<Variable>(callee))
      return tokenSpan(name->name());
    if (const auto *name = exprAs<QualifiedName>(callee))
      return tokenSpan(name->name().last());
    if (const auto *member = exprAs<Get>(callee))
      return tokenSpan(member->name());
    return tokenSpan(call.leftParen() ? *call.leftParen() : call.paren());
  }

  // An overloaded operator or contextual conversion requests its instance
  // where it is written: the operator token, or the converted operand, as a
  // named call requests one at its callee name.
  [[nodiscard]] static std::optional<SourceSpan>
  operatorInstantiationSite(const Expr *expression) {
    if (expression == nullptr)
      return std::nullopt;
    switch (expression->exprKind()) {
    case ExprKind::Call:
      return callInstantiationSite(static_cast<const Call &>(*expression));
    case ExprKind::Assign:
      return tokenSpan(static_cast<const Assign &>(*expression).oper());
    case ExprKind::Binary:
      return tokenSpan(static_cast<const Binary &>(*expression).oper());
    case ExprKind::Logical:
      return tokenSpan(static_cast<const Logical &>(*expression).oper());
    case ExprKind::Unary:
      return tokenSpan(static_cast<const Unary &>(*expression).oper());
    case ExprKind::Postfix:
      return tokenSpan(static_cast<const Postfix &>(*expression).oper());
    case ExprKind::PlaceSet:
      return tokenSpan(static_cast<const PlaceSet &>(*expression).oper());
    case ExprKind::Index:
      return tokenSpan(static_cast<const Index &>(*expression).bracket());
    case ExprKind::IndexSet:
      return tokenSpan(static_cast<const IndexSet &>(*expression).bracket());
    case ExprKind::DereferenceSet:
      return tokenSpan(
          static_cast<const DereferenceSet &>(*expression).dereference());
    case ExprKind::Get:
      return tokenSpan(static_cast<const Get &>(*expression).name());
    case ExprKind::Set:
      return tokenSpan(static_cast<const Set &>(*expression).name());
    case ExprKind::Variable:
      return tokenSpan(static_cast<const Variable &>(*expression).name());
    case ExprKind::QualifiedName:
      return tokenSpan(
          static_cast<const QualifiedName &>(*expression).name().last());
    case ExprKind::This:
      return tokenSpan(static_cast<const This &>(*expression).keyword());
    case ExprKind::Grouping:
      return operatorInstantiationSite(
          static_cast<const Grouping &>(*expression).expression().get());
    default:
      return std::nullopt;
    }
  }

  [[nodiscard]] std::optional<SourceLocationLiteral>
  sourceLocationAt(const Expr &expression) const {
    if (const auto *call = exprAs<Call>(&expression)) {
      return sourceLocationAt(*call);
    }
    if (const auto *initializer = exprAs<DirectInitializer>(&expression)) {
      return sourceLocationAt(initializer->brace());
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<HirValueId> lowerDefaultArgument(
      const Expr *expression, const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body,
      std::optional<SourceLocationLiteral> caller = std::nullopt) {
    if (expression == nullptr) {
      return std::nullopt;
    }
    if (!activeDefaultArguments.emplace(expression, conditionalOperands)
             .second) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const std::optional<SourceLocationLiteral> enclosing =
        activeDefaultSourceLocation;
    if (!activeDefaultSourceLocation && caller) {
      activeDefaultSourceLocation = std::move(caller);
    }
    const std::optional<HirValueId> result = lowerExpression(
        *expression, model, classArguments, classValueArguments, body);
    activeDefaultSourceLocation = enclosing;
    activeDefaultArguments.erase(expression);
    return result;
  }

  [[nodiscard]] std::optional<HirValueId> lowerDefaultArrayElement(
      const ArrayInitializer &initializer,
      const ResolvedConstructionInfo &construction, const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    HirValue value{
        .id = nextValueId++,
        .kind = HirValueKind::DirectInitializer,
        // Empty-brace array elements have no source expression of their own.
        // The parent ArrayInitializer remains the source-authored root.
        .source = nullptr,
        .info = {.type = construction.constructedType,
                 .category = ValueCategory::Value,
                 .access = AccessMode::ReadOnly,
                 .traits =
                     instanceProvider->traitsFor(construction.constructedType)},
        .parameterTypes = construction.parameterTypes,
        .definedFailure = {.propagation =
                               construction.constructor != 0 &&
                                       !construction.generatedDefault
                                   ? FailurePropagationKind::Constructor
                                   : FailurePropagationKind::None},
        .borrowOrigin = construction.borrowOrigin,
        .borrowArgument = construction.borrowArgument,
        .borrowAccess = construction.borrowAccess,
        .borrowArguments = construction.borrowArguments,
        .borrowFields = construction.borrowFields,
        .dependentTextPublication = construction.dependentTextPublication,
        .constructorKind = construction.kind,
    };
    const HirConstructorInstanceId target =
        enqueueConstructor(construction, tokenSpan(initializer.brace()));
    if (target != 0) {
      value.constructorTarget = target;
      value.definedFailure.propagation = FailurePropagationKind::Constructor;
    } else if (construction.constructor != 0 &&
               !construction.generatedDefault) {
      lifecycleValid = false;
      return std::nullopt;
    }

    const SemanticModel *defaultModel = &model;
    std::vector<SemanticType> targetClassArguments = classArguments;
    std::vector<CompileTimeValue> targetClassValueArguments =
        classValueArguments;
    if (target != 0 && target <= output.program.constructors.size()) {
      const HirConstructorInstance &targetInstance =
          output.program.constructors[target - 1];
      if (targetInstance.owner != 0 &&
          targetInstance.owner <= output.program.classes.size()) {
        const HirClassInstance &owner =
            output.program.classes[targetInstance.owner - 1];
        targetClassArguments = owner.typeArguments;
        targetClassValueArguments = owner.valueArguments;
      }
      defaultModel = &constructorDefaults(target);
    }
    for (const Expr *defaultArgument : construction.defaultArguments) {
      if (const std::optional<HirValueId> lowered = lowerDefaultArgument(
              defaultArgument, *defaultModel, targetClassArguments,
              targetClassValueArguments, body,
              sourceLocationAt(initializer.brace()))) {
        value.operands.push_back(*lowered);
      } else {
        lifecycleValid = false;
        return std::nullopt;
      }
    }
    if (value.operands.size() != value.parameterTypes.size()) {
      lifecycleValid = false;
      return std::nullopt;
    }
    if (!value.parameterTypes.empty()) {
      if (std::optional<std::vector<HirCallArgument>> arguments =
              orderedConstructorArguments(value, value.operands,
                                          value.parameterTypes, body, 0)) {
        value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                     .arguments = std::move(*arguments)};
      } else {
        lifecycleValid = false;
        return std::nullopt;
      }
    }

    const HirValueId id = value.id;
    body.values.push_back(std::move(value));
    return id;
  }

  // One element of an empty-brace fixed-array initializer. A class element is
  // the recorded leaf default construction; an array element is a synthetic
  // nested ArrayInitializer whose own elements recurse toward that leaf.
  [[nodiscard]] std::optional<HirValueId> lowerDefaultNestedArrayElement(
      const SemanticType &type, const ArrayInitializer &initializer,
      const ResolvedConstructionInfo &construction, const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    if (type.kind == SemanticType::Class) {
      if (type != construction.constructedType) {
        return std::nullopt;
      }
      return lowerDefaultArrayElement(initializer, construction, model,
                                      classArguments, classValueArguments,
                                      body);
    }
    if (!fixedClassLeafArrayType(type)) {
      return std::nullopt;
    }
    std::vector<HirValueId> elements;
    elements.reserve(static_cast<std::size_t>(type.arrayLength));
    for (std::uint64_t index = 0; index < type.arrayLength; ++index) {
      if (const std::optional<HirValueId> element =
              lowerDefaultNestedArrayElement(
                  type.arguments.front(), initializer, construction, model,
                  classArguments, classValueArguments, body)) {
        elements.push_back(*element);
      } else {
        return std::nullopt;
      }
    }
    HirValue value{
        .id = nextValueId++,
        .kind = HirValueKind::ArrayInitializer,
        // Synthetic nested levels share the parent initializer's source root.
        .source = nullptr,
        .info = {.type = type,
                 .category = ValueCategory::Value,
                 .access = AccessMode::ReadOnly,
                 .traits = instanceProvider->traitsFor(type)},
        .operands = std::move(elements),
    };
    const HirValueId id = value.id;
    body.values.push_back(std::move(value));
    return id;
  }

  [[nodiscard]] std::optional<HirValueId>
  lowerExpression(const ExprPtr &expression, const SemanticModel &model,
                  const std::vector<SemanticType> &classArguments,
                  const std::vector<CompileTimeValue> &classValueArguments,
                  HirBody &body) {
    if (!expression) {
      return std::nullopt;
    }
    return lowerExpression(*expression, model, classArguments,
                           classValueArguments, body);
  }

  [[nodiscard]] std::optional<HirFunctionInstanceId>
  contextualConversionInstance(
      const Expr &source, const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments) {
    const auto *resolved = model.findContextualConversion(source);
    const auto *target = resolved && resolved->function
                             ? baseModel->findFunction(resolved->function)
                             : nullptr;
    if (!target)
      return std::nullopt;
    SemanticType receiverType = resolved->dispatchOwner;
    if (receiverType.kind != SemanticType::Class ||
        receiverType.classId != target->ownerClass)
      receiverType = model.typeOf(source);
    const auto &ownerArguments = receiverType.kind == SemanticType::Class
                                     ? receiverType.arguments.items()
                                     : classArguments;
    const auto &ownerValueArguments = receiverType.kind == SemanticType::Class
                                          ? receiverType.valueArguments
                                          : classValueArguments;
    return enqueueFunction(*target, ownerArguments, ownerValueArguments, {}, {},
                           resolved->returnType, resolved->parameterTypes,
                           operatorInstantiationSite(&source));
  }

  // Calls the conversion operator on an already lowered receiver value; the
  // call is the source's last value, so the context consumes its result.
  [[nodiscard]] HirValueId appendContextualConversion(
      const Expr &raw, const ResolvedOperatorInfo &resolved,
      HirFunctionInstanceId target, HirValueId receiverValue, HirBody &body) {
    (void)enqueueClass(resolved.returnType);
    HirValue conversion{
        .id = nextValueId++,
        .kind = HirValueKind::Call,
        .source = &raw,
        .info = {.type = resolved.returnType,
                 .category = ValueCategory::Value,
                 .access = AccessMode::ReadOnly,
                 .traits = instanceProvider->traitsFor(resolved.returnType)},
        .operands = {receiverValue},
        .definedFailure = {.propagation =
                               resolved.dispatch == CallDispatch::Virtual
                                   ? FailurePropagationKind::VirtualCall
                                   : FailurePropagationKind::DirectCall},
        .dispatch = resolved.dispatch,
        .dispatchOwner = resolved.dispatchOwner,
        .receiver = receiverValue,
        .functionTarget = target,
        .callableBoundary = resolved.boundary,
    };
    conversion.borrowOrigin = resolved.borrowOrigin;
    conversion.borrowArgument = resolved.borrowArgument;
    conversion.borrowAccess = resolved.borrowAccess;
    if (resolved.receiverMode == CallReceiverMode::Consuming) {
      conversion.callableInvocation = resolved.capability;
    }
    if (const std::optional<HirCallReceiver> planned =
            orderedReceiver(receiverValue, resolved.receiverMutability,
                            resolved.receiverMode, body)) {
      conversion.callPlan = HirCallPlan{.receiver = *planned, .arguments = {}};
    } else {
      lifecycleValid = false;
    }
    const HirValueId conversionId = conversion.id;
    body.values.push_back(std::move(conversion));
    output.program.sourceValueIds[&raw].push_back(conversionId);
    return conversionId;
  }

  // Prefix `?` through `std::tryable`: each step is an ordinary call of the
  // selected block function on the once-evaluated operand, and the residual
  // return is the enclosing return type's implicit construction. MIR
  // schedules the branch and the early return; no step is an intrinsic.
  [[nodiscard]] std::optional<HirValueId> lowerPropagation(
      const Unary &expression, const ResolvedTryablePropagationInfo &plan,
      const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    const std::optional<HirValueId> operand = lowerExpression(
        expression.right(), model, classArguments, classValueArguments, body);
    const HirValue *operandValue = operand ? body.findValue(*operand) : nullptr;
    const ExpressionInfo *resultInfo = model.findExpression(expression);
    if (!operand || operandValue == nullptr || resultInfo == nullptr ||
        operandValue->info.type != plan.operandType ||
        (operandValue->info.category == ValueCategory::Value) !=
            plan.consumesOperand ||
        resultInfo->type != plan.resultType) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const SourceSpan site = tokenSpan(expression.oper());
    // An explicitly moved place stays in place: the test borrows it and each
    // consuming step receives its own move of it.
    HirValueId movedPlace = 0;
    if (plan.consumesOperand && operandValue->kind == HirValueKind::Move &&
        operandValue->operands.size() == 1) {
      const HirValue *place = body.findValue(operandValue->operands.front());
      if (place != nullptr && place->info.category == ValueCategory::Place) {
        movedPlace = place->id;
      }
    }
    // Appending values can reallocate body.values; keep only copies.
    const HirValue movedOperand = *operandValue;
    bool operandMoveUsed = false;
    const auto consumedMove = [&]() -> HirValueId {
      if (!operandMoveUsed) {
        operandMoveUsed = true;
        return *operand;
      }
      HirValue clone = movedOperand;
      clone.id = nextValueId++;
      clone.source = nullptr;
      const HirValueId id = clone.id;
      body.values.push_back(std::move(clone));
      return id;
    };
    // A temporary is materialized by the test's borrow; each consuming step
    // moves it out of that temporary on its own path.
    const auto temporaryMove = [&]() -> HirValueId {
      const HirValueId id = nextValueId++;
      body.values.push_back({.id = id,
                             .kind = HirValueKind::Move,
                             .info = {.type = movedOperand.info.type,
                                      .category = ValueCategory::Value,
                                      .access = AccessMode::ReadOnly,
                                      .traits = movedOperand.info.traits},
                             .operands = {*operand},
                             .intrinsic = IntrinsicKind::Move});
      return id;
    };
    const auto blockCall = [&](const ResolvedCallInfo &call, bool consumes,
                               const SemanticBorrowDependencySet *dependencies)
        -> std::optional<HirValueId> {
      const FunctionInfo *target = baseModel->findFunction(call.function);
      if (target == nullptr || call.parameterTypes.size() != 1) {
        lifecycleValid = false;
        return std::nullopt;
      }
      const HirFunctionInstanceId instance = enqueueFunction(
          *target, {}, {}, call.typeArguments, call.valueArguments,
          call.returnType, call.parameterTypes, site);
      if (instance == 0) {
        lifecycleValid = false;
        return std::nullopt;
      }
      (void)enqueueClass(call.returnType);
      HirValueId argument = *operand;
      HirCallInputKind kind = HirCallInputKind::ReadBorrow;
      if (consumes) {
        // A consuming step takes the operand exactly as any by-value argument
        // would: its own move of a moved place or temporary, or a copy of a
        // named place, and a value without cleanup simply by value.
        argument = movedPlace != 0        ? consumedMove()
                   : plan.consumesOperand ? temporaryMove()
                                          : *operand;
        const std::optional<std::vector<HirCallArgument>> ordered =
            orderedArguments({argument}, call.parameterTypes, body);
        if (!ordered || ordered->size() != 1) {
          lifecycleValid = false;
          return std::nullopt;
        }
        kind = ordered->front().kind;
      } else if (movedPlace != 0) {
        argument = movedPlace;
      } else if (plan.consumesOperand) {
        kind = HirCallInputKind::ReadTemporaryBorrow;
      }
      if (!consumes && kind == HirCallInputKind::ReadBorrow) {
        const auto source = std::find_if(body.values.begin(), body.values.end(),
                                         [&](const HirValue &candidate) {
                                           return candidate.id == argument;
                                         });
        if (source == body.values.end() || !source->place) {
          lifecycleValid = false;
          return std::nullopt;
        }
        // The protocol test reads the wrapper's storage before either arm
        // consumes it. Give this synthetic occurrence the exact checked
        // place, rather than inheriting the later move's ownership event.
        source->ownership = OwnershipEvent{.kind = OwnershipEventKind::Read,
                                           .place = *source->place};
      }
      const bool borrowed = call.returnType.kind == SemanticType::Reference &&
                            call.returnType.arguments.size() == 1;
      const SemanticType resultType =
          borrowed ? call.returnType.arguments.front() : call.returnType;
      HirValue value{
          .id = nextValueId++,
          .kind = HirValueKind::Call,
          .info = {.type = resultType,
                   .category =
                       borrowed ? ValueCategory::Place : ValueCategory::Value,
                   .access =
                       borrowed ? call.borrowAccess : AccessMode::ReadOnly,
                   .traits = instanceProvider->traitsFor(resultType)},
          .operands = {argument},
          .definedFailure = {.propagation = FailurePropagationKind::DirectCall},
          .borrowOrigin = call.borrowOrigin,
          .borrowArgument = call.borrowArgument,
          .borrowAccess = call.borrowAccess,
          .borrowArguments = call.borrowArguments,
          .borrowFields = call.borrowFields,
          .dispatch = CallDispatch::Static,
          .callPlan =
              HirCallPlan{.receiver = std::nullopt,
                          .arguments = {HirCallArgument{
                              .parameterIndex = 0,
                              .value = argument,
                              .parameterType = call.parameterTypes.front(),
                              .kind = kind}}},
          .functionTarget = instance,
      };
      if (dependencies) {
        value.borrowDependencies = *dependencies;
        for (auto &dependency : value.borrowDependencies->dependencies)
          dependency.place = qualifyPlace(dependency.place, body.placeDomain);
      }
      const HirValueId id = value.id;
      body.values.push_back(std::move(value));
      return id;
    };

    const std::optional<HirValueId> test = blockCall(plan.test, false, nullptr);
    const auto *outputDependencies = model.findBorrowDependencySet(expression);
    const std::optional<HirValueId> success =
        blockCall(plan.output, true, outputDependencies);
    const std::optional<HirValueId> residual =
        blockCall(plan.residual, true, nullptr);
    if (!test || !success || !residual) {
      return std::nullopt;
    }

    // The residual initializes the return value as a declaration's implicit
    // construction would; the construction has no source expression.
    HirValueId residualReturnId = 0;
    if (plan.returnConstruction) {
      const ResolvedConstructionInfo &construction = *plan.returnConstruction;
      HirValue residualReturn{
          .id = nextValueId++,
          .kind = HirValueKind::DirectInitializer,
          .info = {.type = construction.constructedType,
                   .category = ValueCategory::Value,
                   .access = AccessMode::ReadOnly,
                   .traits = instanceProvider->traitsFor(
                       construction.constructedType)},
          .operands = {*residual},
          .parameterTypes = construction.parameterTypes,
          .definedFailure = {.propagation =
                                 FailurePropagationKind::Constructor},
          .constructorKind = construction.kind,
      };
      const HirConstructorInstanceId constructor =
          enqueueConstructor(construction, site);
      if (constructor == 0) {
        lifecycleValid = false;
        return std::nullopt;
      }
      residualReturn.constructorTarget = constructor;
      const std::optional<std::vector<HirCallArgument>> arguments =
          orderedConstructorArguments(residualReturn, residualReturn.operands,
                                      residualReturn.parameterTypes, body, 1);
      if (!arguments) {
        lifecycleValid = false;
        return std::nullopt;
      }
      residualReturn.callPlan =
          HirCallPlan{.receiver = std::nullopt, .arguments = *arguments};
      residualReturnId = residualReturn.id;
      body.values.push_back(std::move(residualReturn));
    }
    if (plan.returnConversion) {
      const auto &call = *plan.returnConversion;
      const FunctionInfo *target = baseModel->findFunction(call.function);
      if (target == nullptr || plan.returnConstruction) {
        lifecycleValid = false;
        return std::nullopt;
      }
      const auto instance = enqueueFunction(
          *target, {}, {}, call.typeArguments, call.valueArguments,
          call.returnType, call.parameterTypes, site);
      const auto arguments =
          orderedArguments({*residual}, call.parameterTypes, body);
      if (instance == 0 || !arguments) {
        lifecycleValid = false;
        return std::nullopt;
      }
      (void)enqueueClass(call.returnType);
      HirValue residualReturn{
          .id = nextValueId++,
          .kind = HirValueKind::Call,
          .info = {.type = call.returnType,
                   .category = ValueCategory::Value,
                   .access = AccessMode::ReadOnly,
                   .traits = instanceProvider->traitsFor(call.returnType)},
          .operands = {*residual},
          .definedFailure = {.propagation = FailurePropagationKind::DirectCall},
          .borrowOrigin = call.borrowOrigin,
          .borrowArgument = call.borrowArgument,
          .borrowAccess = call.borrowAccess,
          .borrowArguments = call.borrowArguments,
          .borrowFields = call.borrowFields,
          .dispatch = CallDispatch::Static,
          .callPlan =
              HirCallPlan{.receiver = std::nullopt, .arguments = *arguments},
          .functionTarget = instance,
      };
      residualReturnId = residualReturn.id;
      body.values.push_back(std::move(residualReturn));
    }

    std::vector<HirValueId> exitWaits;
    if (!plan.exitWaits.empty()) {
      const std::optional<std::vector<HirValueId>> waits =
          lowerPropagationExitWaits(plan, site, body);
      if (!waits)
        return std::nullopt;
      exitWaits = *waits;
    }

    std::vector<HirValueId> operands{*operand, *test, *success, *residual};
    if (residualReturnId != 0) {
      operands.push_back(residualReturnId);
    }
    const HirValueId id = nextValueId++;
    body.values.push_back({.id = id,
                           .kind = HirValueKind::Propagation,
                           .source = &expression,
                           .info = *resultInfo,
                           .operands = std::move(operands),
                           .operation = TokenKind::QUESTION,
                           .propagation = HirPropagationPlan{
                               .operand = *operand,
                               .movedPlace = movedPlace,
                               .test = *test,
                               .output = *success,
                               .residual = *residual,
                               .residualReturn = residualReturnId,
                               .consumesOperand = plan.consumesOperand,
                               .exitWaits = std::move(exitWaits)}});
    if (outputDependencies) {
      body.values.back().borrowDependencies = *outputDependencies;
      for (auto &dependency :
           body.values.back().borrowDependencies->dependencies)
        dependency.place = qualifyPlace(dependency.place, body.placeDomain);
    }
    output.program.sourceValueIds[&expression].push_back(id);
    return id;
  }

  // A `?` exit's generated waits (RFC 0015 Q4): `await_cancel(x)` for every
  // selected task binding, then `await std::move(x)` for each, in the
  // semantic plan's reverse declaration order. Each reads or moves the whole
  // binding exactly as a written statement would; none has a source.
  [[nodiscard]] std::optional<std::vector<HirValueId>>
  lowerPropagationExitWaits(const ResolvedTryablePropagationInfo &plan,
                            const SourceSpan &site, HirBody &body) {
    const auto target = [&](const ResolvedCallInfo &call)
        -> std::optional<HirFunctionInstanceId> {
      const FunctionInfo *function = baseModel->findFunction(call.function);
      if (function == nullptr)
        return std::nullopt;
      const HirFunctionInstanceId instance = enqueueFunction(
          *function, {}, {}, call.typeArguments, call.valueArguments,
          call.returnType, call.parameterTypes, site);
      if (instance == 0)
        return std::nullopt;
      (void)enqueueClass(call.returnType);
      return instance;
    };
    std::vector<HirValueId> cancels;
    std::vector<HirValueId> awaits;
    for (const auto &wait : plan.exitWaits) {
      const auto binding =
          std::find_if(body.bindings.begin(), body.bindings.end(),
                       [&](const HirBinding &candidate) {
                         return candidate.info.symbol == wait.binding &&
                                (candidate.variable != nullptr ||
                                 candidate.parameter != nullptr);
                       });
      const std::optional<HirFunctionInstanceId> cancelTarget =
          target(wait.cancel);
      const std::optional<HirFunctionInstanceId> suspendTarget =
          target(wait.suspend);
      const bool take = wait.resume.intrinsic == IntrinsicKind::AsyncTaskTake;
      if (binding == body.bindings.end() ||
          binding->info.type != wait.taskType || !cancelTarget ||
          !suspendTarget || (!take && !target(wait.resume)) ||
          wait.cancel.parameterTypes.size() != 1) {
        lifecycleValid = false;
        return std::nullopt;
      }
      const BindingInfo info = binding->info;
      const PlaceKey place =
          qualifyPlace(PlaceKey{.root = wait.binding}, body.placeDomain);
      const auto variable = [&](OwnershipEventKind event) {
        const HirValueId id = nextValueId++;
        body.values.push_back(
            {.id = id,
             .kind = HirValueKind::Variable,
             .info = {.type = info.type,
                      .category = ValueCategory::Place,
                      .access = info.access,
                      .traits = info.traits},
             .symbol = wait.binding,
             .place = place,
             .ownership = OwnershipEvent{.kind = event, .place = place}});
        return id;
      };

      // await_cancel(x): a read borrow of the binding.
      const HirValueId cancelled = variable(OwnershipEventKind::Read);
      const std::optional<std::vector<HirCallArgument>> cancelArguments =
          orderedArguments({cancelled}, wait.cancel.parameterTypes, body);
      if (!cancelArguments || cancelArguments->size() != 1 ||
          cancelArguments->front().kind != HirCallInputKind::ReadBorrow) {
        lifecycleValid = false;
        return std::nullopt;
      }
      const HirValueId cancel = nextValueId++;
      body.values.push_back(
          {.id = cancel,
           .kind = HirValueKind::Call,
           .info = {.type = SemanticType::Void,
                    .category = ValueCategory::Value,
                    .access = AccessMode::ReadOnly,
                    .traits = instanceProvider->traitsFor(SemanticType::Void)},
           .operands = {cancelled},
           .definedFailure = {.propagation =
                                  FailurePropagationKind::DirectCall},
           .dispatch = CallDispatch::Static,
           .callPlan = HirCallPlan{.receiver = std::nullopt,
                                   .arguments = *cancelArguments},
           .functionTarget = *cancelTarget});
      cancels.push_back(cancel);

      // await std::move(x): the binding's move, as `await x` lowers.
      const HirValueId awaited = variable(OwnershipEventKind::Read);
      const HirValueId moved = nextValueId++;
      body.values.push_back(
          {.id = moved,
           .kind = HirValueKind::Move,
           .info = {.type = info.type,
                    .category = ValueCategory::Value,
                    .access = AccessMode::ReadOnly,
                    .traits = info.traits},
           .operands = {awaited},
           .intrinsic = IntrinsicKind::Move,
           .place = place,
           .ownership = OwnershipEvent{.kind = OwnershipEventKind::Move,
                                       .place = place,
                                       .before = OwnershipStateSet::Available,
                                       .after = OwnershipStateSet::Moved}});
      const bool reference =
          wait.resume.returnType.kind == SemanticType::Reference;
      const SemanticType &resultType =
          reference ? wait.resume.returnType.arguments.front()
                    : wait.resume.returnType;
      const std::optional<HirValueId> await = buildAwait(
          moved, awaited,
          ExpressionInfo{.type = resultType,
                         .category = reference ? ValueCategory::Place
                                               : ValueCategory::Value,
                         .access = reference
                                       ? wait.resume.returnType.referenceAccess
                                       : AccessMode::ReadOnly,
                         .traits = instanceProvider->traitsFor(resultType)},
          wait.suspend, wait.resume, site, plan.location, nullptr, body);
      if (!await)
        return std::nullopt;
      awaits.push_back(*await);
    }
    cancels.insert(cancels.end(), awaits.begin(), awaits.end());
    return cancels;
  }

  // Prefix `await` through `std::awaitable` (draft RFC 0015). The operand is
  // evaluated once and owned: a temporary in place, or a named local through
  // the move semantics recorded. await_suspend borrows it with the frame's
  // waker; await_resume consumes it. MIR schedules the branch and the
  // suspension; both steps are ordinary block calls.
  [[nodiscard]] std::optional<HirValueId>
  lowerAwait(const Unary &expression, const ResolvedAwaitInfo &plan,
             const SemanticModel &model,
             const std::vector<SemanticType> &classArguments,
             const std::vector<CompileTimeValue> &classValueArguments,
             HirBody &body) {
    const std::optional<HirValueId> operand =
        plan.movesLocal
            ? lowerReturnExpression(expression.right(), model, classArguments,
                                    classValueArguments, body)
            : lowerExpression(expression.right(), model, classArguments,
                              classValueArguments, body);
    const HirValue *operandValue = operand ? body.findValue(*operand) : nullptr;
    const ExpressionInfo *resultInfo = model.findExpression(expression);
    if (!operand || operandValue == nullptr || resultInfo == nullptr ||
        operandValue->info.type != plan.operandType ||
        operandValue->info.category != ValueCategory::Value ||
        resultInfo->type != plan.resultType ||
        plan.suspend.parameterTypes.size() != 2 ||
        plan.resume.parameterTypes.size() !=
            (plan.resume.intrinsic == IntrinsicKind::None ? 2 : 1)) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const SourceSpan site = tokenSpan(expression.oper());
    HirValueId movedPlace = 0;
    if (plan.movesLocal) {
      if (operandValue->kind != HirValueKind::Move ||
          operandValue->operands.size() != 1) {
        lifecycleValid = false;
        return std::nullopt;
      }
      movedPlace = operandValue->operands.front();
    } else if (operandValue->kind == HirValueKind::Move &&
               operandValue->operands.size() == 1) {
      // `await std::move(owner.field)` moves a place explicitly, as `?` does:
      // the place stays put while the test borrows it, and the resume step
      // receives the move. A temporary would need the moved value
      // materialized before the test, which a place move never is.
      const HirValue *place = body.findValue(operandValue->operands.front());
      if (place != nullptr && place->info.category == ValueCategory::Place &&
          place->place)
        movedPlace = place->id;
    }
    const std::optional<HirValueId> id =
        buildAwait(*operand, movedPlace, *resultInfo, plan.suspend, plan.resume,
                   site, plan.location, &expression, body);
    if (id)
      output.program.sourceValueIds[&expression].push_back(*id);
    return id;
  }

  // The await steps over an owned operand: `operand` is the moved local's
  // Move of `movedPlace`, or a temporary when `movedPlace` is zero. A
  // source-less await is a `?` exit's generated wait.
  [[nodiscard]] std::optional<HirValueId> buildAwait(
      HirValueId operandId, HirValueId movedPlace,
      const ExpressionInfo &resultInfo, const ResolvedCallInfo &suspendStep,
      const ResolvedCallInfo &resumeStep, const SourceSpan &site,
      const CallerLocationOrigin &location, const Expr *source, HirBody &body) {
    const std::optional<HirValueId> operand = operandId;
    const HirValue *operandValue = body.findValue(operandId);
    if (operandValue == nullptr) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const struct {
      const ResolvedCallInfo &suspend;
      const ResolvedCallInfo &resume;
    } plan{suspendStep, resumeStep};
    const HirValue movedOperand = *operandValue;
    const auto target = [&](const ResolvedCallInfo &call)
        -> std::optional<HirFunctionInstanceId> {
      const FunctionInfo *function = baseModel->findFunction(call.function);
      if (function == nullptr)
        return std::nullopt;
      const HirFunctionInstanceId instance = enqueueFunction(
          *function, {}, {}, call.typeArguments, call.valueArguments,
          call.returnType, call.parameterTypes, site);
      if (instance == 0)
        return std::nullopt;
      (void)enqueueClass(call.returnType);
      return instance;
    };
    const auto blockCall = [&](const ResolvedCallInfo &call,
                               std::vector<HirValueId> arguments,
                               std::vector<HirCallArgument> ordered) {
      HirValue value{
          .id = nextValueId++,
          .kind = HirValueKind::Call,
          .info = {.type = call.returnType,
                   .category = ValueCategory::Value,
                   .access = AccessMode::ReadOnly,
                   .traits = instanceProvider->traitsFor(call.returnType)},
          .operands = std::move(arguments),
          .definedFailure = {.propagation = FailurePropagationKind::DirectCall},
          .dispatch = CallDispatch::Static,
          .callPlan = HirCallPlan{.receiver = std::nullopt,
                                  .arguments = std::move(ordered)},
      };
      return value;
    };

    // await_suspend(operand&, waker): a read borrow of the moved local, or of
    // the materialized temporary, and the frame's waker by value.
    const std::optional<HirFunctionInstanceId> suspendTarget =
        target(plan.suspend);
    // A task's result is taken straight from its frame.
    const bool take = plan.resume.intrinsic == IntrinsicKind::AsyncTaskTake;
    const std::optional<HirFunctionInstanceId> resumeTarget =
        take ? std::nullopt : target(plan.resume);
    if (!suspendTarget || (!take && !resumeTarget)) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const SemanticType wakerType = plan.suspend.parameterTypes[1];
    if (!take && plan.resume.parameterTypes[1] != wakerType) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const auto currentWaker = [&] {
      const HirValueId id = nextValueId++;
      body.values.push_back(
          {.id = id,
           .kind = HirValueKind::AsyncCurrentWaker,
           .info = {.type = wakerType,
                    .category = ValueCategory::Value,
                    .access = AccessMode::ReadOnly,
                    .traits = instanceProvider->traitsFor(wakerType)}});
      return id;
    };
    const HirValueId waker = currentWaker();
    const HirValueId borrowed = movedPlace != 0 ? movedPlace : *operand;
    std::optional<std::vector<HirCallArgument>> suspendArguments =
        orderedArguments({borrowed, waker}, plan.suspend.parameterTypes, body);
    if (!suspendArguments || suspendArguments->size() != 2 ||
        suspendArguments->front().kind != HirCallInputKind::ReadBorrow) {
      lifecycleValid = false;
      return std::nullopt;
    }
    if (movedPlace != 0) {
      // The borrow reads the local before the resume step moves it; give
      // this occurrence the exact checked place, not the move's event.
      const auto source = std::find_if(body.values.begin(), body.values.end(),
                                       [&](const HirValue &candidate) {
                                         return candidate.id == movedPlace;
                                       });
      if (source == body.values.end() || !source->place) {
        lifecycleValid = false;
        return std::nullopt;
      }
      source->ownership = OwnershipEvent{.kind = OwnershipEventKind::Read,
                                         .place = *source->place};
    } else {
      suspendArguments->front().kind = HirCallInputKind::ReadTemporaryBorrow;
    }
    HirValue suspend = blockCall(plan.suspend, {borrowed, waker},
                                 std::move(*suspendArguments));
    suspend.functionTarget = *suspendTarget;
    const HirValueId suspendId = suspend.id;
    body.values.push_back(std::move(suspend));

    // await_resume(operand, waker): the moved local's move, or a move out of
    // the temporary the suspend step materialized, and the frame's waker
    // read again after the suspension, so no waker value crosses it.
    HirValueId consumed = *operand;
    if (movedPlace == 0) {
      consumed = nextValueId++;
      body.values.push_back({.id = consumed,
                             .kind = HirValueKind::Move,
                             .info = {.type = movedOperand.info.type,
                                      .category = ValueCategory::Value,
                                      .access = AccessMode::ReadOnly,
                                      .traits = movedOperand.info.traits},
                             .operands = {*operand},
                             .intrinsic = IntrinsicKind::Move});
    }
    const HirValueId resumeWaker = take ? 0 : currentWaker();
    std::vector<HirValueId> resumeOperands{consumed};
    if (!take)
      resumeOperands.push_back(resumeWaker);
    const std::optional<std::vector<HirCallArgument>> resumeArguments =
        orderedArguments(resumeOperands, plan.resume.parameterTypes, body);
    if (!resumeArguments || resumeArguments->size() != resumeOperands.size()) {
      lifecycleValid = false;
      return std::nullopt;
    }
    HirValue resume = blockCall(plan.resume, resumeOperands, *resumeArguments);
    if (take) {
      resume.info = resultInfo;
      resume.intrinsic = IntrinsicKind::AsyncTaskTake;
      resume.definedFailure = {};
      resume.callPlan.reset();
      resume.parameterTypes = plan.resume.parameterTypes;
      resume.borrowOrigin = plan.resume.borrowOrigin;
      resume.borrowAccess = plan.resume.borrowAccess;
      (void)enqueueClass(resultInfo.type);
    } else {
      resume.functionTarget = *resumeTarget;
    }
    const HirValueId resumeId = resume.id;
    body.values.push_back(std::move(resume));
    std::vector<HirValueId> steps{*operand, waker, suspendId};
    if (!take)
      steps.push_back(resumeWaker);
    steps.push_back(resumeId);

    const HirValueId id = nextValueId++;
    body.values.push_back({.id = id,
                           .kind = HirValueKind::Await,
                           .source = source,
                           .info = resultInfo,
                           .operands = std::move(steps),
                           .operation = TokenKind::AWAIT,
                           .await = HirAwaitPlan{.operand = *operand,
                                                 .movedPlace = movedPlace,
                                                 .waker = waker,
                                                 .suspend = suspendId,
                                                 .resumeWaker = resumeWaker,
                                                 .resume = resumeId,
                                                 .location = location}});
    return id;
  }

  [[nodiscard]] std::optional<HirValueId> lowerCollection(
      const ArrayInitializer &expression, const ResolvedCollectionInfo &plan,
      const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    const auto call =
        [&](FunctionId function, std::vector<HirValueId> operands,
            std::vector<SemanticType> parameters) -> std::optional<HirValueId> {
      const FunctionInfo *declaration = baseModel->findFunction(function);
      const auto arguments = orderedArguments(operands, parameters, body);
      if (declaration == nullptr || !arguments) {
        lifecycleValid = false;
        return std::nullopt;
      }
      const auto target = enqueueFunction(
          *declaration, plan.type.arguments, plan.type.valueArguments, {}, {},
          plan.type, parameters, tokenSpan(expression.brace()));
      if (target == 0) {
        lifecycleValid = false;
        return std::nullopt;
      }
      const HirValueId id = nextValueId++;
      // Even a trivially destructible collection needs a concrete temporary:
      // each protocol call must publish successfully before the next element
      // starts, rather than remaining an inline nested class-valued call.
      collectionResults.insert(id);
      body.values.push_back(
          {.id = id,
           .kind = HirValueKind::Call,
           .source = &expression,
           .info = {.type = plan.type,
                    .category = ValueCategory::Value,
                    .access = AccessMode::ReadOnly,
                    .traits = instanceProvider->traitsFor(plan.type)},
           .operands = std::move(operands),
           .parameterTypes = std::move(parameters),
           .definedFailure = {.propagation =
                                  FailurePropagationKind::DirectCall},
           .callPlan =
               HirCallPlan{.receiver = std::nullopt, .arguments = *arguments},
           .functionTarget = target});
      output.program.sourceValueIds[&expression].push_back(id);
      return id;
    };
    const HirValueId count =
        lowerStructuredIndex(expression.elements().size(), body);
    auto result = call(plan.initialize, {count}, {SemanticType::UInt64});
    for (const ExprPtr &element : expression.elements()) {
      if (!result) {
        return std::nullopt;
      }
      const auto value = lowerExpression(element, model, classArguments,
                                         classValueArguments, body);
      if (!value) {
        lifecycleValid = false;
        return std::nullopt;
      }
      result =
          call(plan.insert, {*result, *value}, {plan.type, plan.elementType});
    }
    return result;
  }

  // A declaration initializer whose own type differs from its declared class
  // type. The initializer lowers as itself; the constructor selected for it
  // consumes that value. The construction has no source expression of its
  // own, and the initializer is its sole explicit operand.
  [[nodiscard]] std::optional<HirValueId> lowerContextualConstruction(
      const Expr &initializer, const ResolvedConstructionInfo &construction,
      const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    return lowerContextualConstructionAt(&initializer, nullptr, construction,
                                         model, classArguments,
                                         classValueArguments, body);
  }

  [[nodiscard]] std::optional<HirValueId> lowerContextualConstructionAt(
      const Expr *initializer, const ReturnStmt *emptyReturn,
      const ResolvedConstructionInfo &construction, const SemanticModel &model,
      const std::vector<SemanticType> &classArguments,
      const std::vector<CompileTimeValue> &classValueArguments, HirBody &body) {
    const Expr *const enclosing = contextualConstructionInner;
    contextualConstructionInner = initializer;
    const std::optional<HirValueId> argument =
        initializer == nullptr
            ? std::nullopt
            : lowerExpression(*initializer, model, classArguments,
                              classValueArguments, body);
    contextualConstructionInner = enclosing;
    const std::optional<Token> site =
        emptyReturn != nullptr ? std::optional<Token>(emptyReturn->keyword())
                               : model.contextualConstructionSite(*initializer);
    const auto emptyProof =
        emptyReturn == nullptr
            ? std::nullopt
            : model.emptyReturnConstructionProof(*emptyReturn);
    if ((!emptyReturn && (!argument || construction.parameterTypes.empty())) ||
        (emptyReturn && (initializer || argument || !emptyProof)) || !site ||
        construction.kind != ConstructorKind::Ordinary ||
        construction.constructor == 0 || construction.generatedDefault) {
      lifecycleValid = false;
      return std::nullopt;
    }
    HirValue value{
        .id = nextValueId++,
        .kind = HirValueKind::DirectInitializer,
        .source = nullptr,
        .info = {.type = construction.constructedType,
                 .category = ValueCategory::Value,
                 .access = AccessMode::ReadOnly,
                 .traits =
                     instanceProvider->traitsFor(construction.constructedType)},
        .parameterTypes = construction.parameterTypes,
        .definedFailure = {.propagation = FailurePropagationKind::Constructor},
        .borrowOrigin = construction.borrowOrigin,
        .borrowArgument = construction.borrowArgument,
        .borrowAccess = construction.borrowAccess,
        .borrowArguments = construction.borrowArguments,
        .borrowFields = construction.borrowFields,
        .dependentTextPublication = construction.dependentTextPublication,
        .constructorKind = construction.kind,
    };
    // A conversion that publishes its argument's owner gives a dependent
    // value, as semantics classifies an explicit publishing construction
    // (L-OWN-02): it carries borrowed state and cannot be reassigned.
    if (construction.dependentTextPublication) {
      auto &traits = value.info.traits;
      traits.copyAssignable = false;
      traits.moveAssignable = false;
      traits.containsBorrowedState = true;
      traits.transferCapable = false;
      traits.shareCapable = false;
    }
    if (construction.contextualBorrowDependencies) {
      value.borrowDependencies = construction.contextualBorrowDependencies;
      for (auto &dependency : value.borrowDependencies->dependencies)
        dependency.place = qualifyPlace(dependency.place, body.placeDomain);
    }
    if (emptyProof && emptyProof->unsafeConstruction())
      value.unsafeOperation = UnsafeOperationKind::DeclaredUnsafeConstruction;
    if (argument)
      value.operands.push_back(*argument);
    const HirConstructorInstanceId target =
        enqueueConstructor(construction, tokenSpan(*site));
    if (target == 0) {
      lifecycleValid = false;
      return std::nullopt;
    }
    value.constructorTarget = target;
    if (!construction.defaultArguments.empty() &&
        target <= output.program.constructors.size()) {
      const HirConstructorInstance &targetInstance =
          output.program.constructors[target - 1];
      std::vector<SemanticType> targetClassArguments;
      std::vector<CompileTimeValue> targetClassValueArguments;
      if (targetInstance.owner != 0 &&
          targetInstance.owner <= output.program.classes.size()) {
        const HirClassInstance &owner =
            output.program.classes[targetInstance.owner - 1];
        targetClassArguments = owner.typeArguments;
        targetClassValueArguments = owner.valueArguments;
      }
      const SemanticModel &defaultModel = constructorDefaults(target);
      for (const Expr *defaultArgument : construction.defaultArguments) {
        const std::optional<HirValueId> lowered = lowerDefaultArgument(
            defaultArgument, defaultModel, targetClassArguments,
            targetClassValueArguments, body, sourceLocationAt(*site));
        if (!lowered) {
          lifecycleValid = false;
          return std::nullopt;
        }
        value.operands.push_back(*lowered);
        value.defaultArguments.push_back(*lowered);
      }
    }
    if (value.operands.size() != value.parameterTypes.size()) {
      lifecycleValid = false;
      return std::nullopt;
    }
    // A built-in owning handle argument keeps its unstaged transport, as the
    // same constructor selected by explicit syntax does.
    if (std::optional<std::vector<HirCallArgument>> arguments =
            orderedConstructorArguments(value, value.operands,
                                        value.parameterTypes, body,
                                        argument ? 1 : 0)) {
      value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                   .arguments = std::move(*arguments)};
    } else if (std::none_of(
                   value.parameterTypes.begin(), value.parameterTypes.end(),
                   [](const SemanticType &parameter) {
                     return parameter.kind == SemanticType::UniqueOwner ||
                            parameter.kind == SemanticType::SharedPointer;
                   })) {
      lifecycleValid = false;
      return std::nullopt;
    }
    const HirValueId id = value.id;
    body.values.push_back(std::move(value));
    if (emptyReturn != nullptr)
      body.emptyReturnConstructions.push_back(
          {.source = emptyReturn,
           .value = id,
           .constructionProof = emptyProof});
    else
      body.contextualConstructions.push_back(
          {.source = initializer,
           .value = id,
           .constructionProof =
               model.contextualConstructionProof(*initializer)});
    return id;
  }

  [[nodiscard]] std::optional<HirValueId>
  lowerExpression(const Expr &expression, const SemanticModel &model,
                  const std::vector<SemanticType> &classArguments,
                  const std::vector<CompileTimeValue> &classValueArguments,
                  HirBody &body) {
    if (nativeStackNearlyExhausted())
      return onFreshNativeStack([&] {
        return lowerExpression(expression, model, classArguments,
                               classValueArguments, body);
      });
    ensurePlaceDomain(body);
    if (const Token *caller = model.findMacroDefault(expression);
        caller && !activeDefaultArguments.contains(&expression))
      return lowerDefaultArgument(&expression, model, classArguments,
                                  classValueArguments, body,
                                  sourceLocationAt(*caller));
    if (const auto *immediate = model.findImmediateInvocation(expression)) {
      (void)enqueueClass(immediate->info.type);
      if (constantClosure)
        for (const auto storage : constantAddressDependencies(immediate->value))
          stageConstantProgramStorage(storage);
      const HirValueId id = nextValueId++;
      body.values.push_back({.id = id,
                             .kind = HirValueKind::Literal,
                             .source = &expression,
                             .info = immediate->info,
                             .constant = immediate->value,
                             .programConstantSubstitution = true});
      output.program.sourceValueIds[&expression].push_back(id);
      return id;
    }
    if (contextualConstructionInner != &expression) {
      if (const ResolvedConstructionInfo *construction =
              model.findContextualConstruction(expression)) {
        return lowerContextualConstruction(expression, *construction, model,
                                           classArguments, classValueArguments,
                                           body);
      }
    }
    // A macro result is an ordinary source producer: preserve caller-selected
    // defaults and contextual construction before entering its local region.
    // lowerContextualConstruction re-enters with its exact inner guard, just
    // as it does for a function-call producer.
    if (const auto *call = exprAs<Call>(&expression)) {
      if (auto expansion = model.shareMacroExpansion(*call)) {
        const auto *info = model.findExpression(expression);
        if (!info) {
          lifecycleValid = false;
          return std::nullopt;
        }
        if (retainedSourceStatements.insert(expansion.get()).second)
          output.program.sourceStatementOwners_.push_back(expansion);
        const HirValueId id = nextValueId++;
        const HirValueId enclosing = std::exchange(activeResultRegion, id);
        const auto region = lowerStatement(
            expansion.get(), model, classArguments, classValueArguments, body);
        activeResultRegion = enclosing;
        if (!region) {
          lifecycleValid = false;
          return std::nullopt;
        }
        body.values.push_back({.id = id,
                               .kind = HirValueKind::ScopedResult,
                               .source = &expression,
                               .info = *info,
                               .regionBody = *region});
        output.program.sourceValueIds[&expression].push_back(id);
        if (const auto target = contextualConversionInstance(
                expression, model, classArguments, classValueArguments))
          return appendContextualConversion(
              expression, *model.findContextualConversion(expression), *target,
              id, body);
        return id;
      }
    }
    if (const Expr *alias = model.findExpressionAlias(expression)) {
      // A checked alias may retain an already analyzed source evaluation.
      // Its temporaries share the enclosing full expression, as for comma.
      std::optional<HirValueId> prelude;
      if (const Expr *source = model.findExpressionAliasPrelude(expression)) {
        prelude = lowerExpression(*source, model, classArguments,
                                  classValueArguments, body);
        if (!prelude) {
          lifecycleValid = false;
          return std::nullopt;
        }
      }
      const auto id = lowerExpression(*alias, model, classArguments,
                                      classValueArguments, body);
      if (id && prelude) {
        const auto produced = std::find_if(
            body.values.begin(), body.values.end(),
            [&](const HirValue &value) { return value.id == *id; });
        if (produced == body.values.end()) {
          lifecycleValid = false;
          return std::nullopt;
        }
        produced->sequencedInputs.insert(produced->sequencedInputs.begin(),
                                         *prelude);
      }
      if (id) {
        body.sourceAliases.push_back({.source = &expression, .value = *id});
        output.program.sourceValueIds[&expression].push_back(*id);
      }
      return id;
    }
    // A parenthesized fresh value converted by a condition's operator bool is
    // an ordinary grouping that the conversion consumes, not an alias of the
    // producer's direct initialization.
    if (const Expr *producer = model.directInitializationSource(expression);
        producer != nullptr &&
        !(exprAs<Grouping>(&expression) != nullptr &&
          model.findContextualConversion(expression) != nullptr)) {
      const ExpressionInfo *info = model.findExpression(expression);
      const ExpressionInfo *input = model.findExpression(*producer);
      const Binary *comma = model.builtinComma(expression);
      const bool wrapper =
          exprAs<Grouping>(&expression) != nullptr || comma != nullptr;
      if (info == nullptr || input == nullptr || info->type != input->type ||
          (!wrapper && !model.isFreshClassResult(*producer))) {
        lifecycleValid = false;
        return std::nullopt;
      }
      // A comma's left operand completes, with its result discarded, before
      // the right operand begins; its temporaries keep the enclosing
      // full-expression lifetime. Sequence it before the producer itself.
      std::optional<HirValueId> discarded;
      if (comma != nullptr) {
        discarded = lowerExpression(comma->left(), model, classArguments,
                                    classValueArguments, body);
        if (!discarded) {
          lifecycleValid = false;
          return std::nullopt;
        }
      }
      const auto id = lowerExpression(*producer, model, classArguments,
                                      classValueArguments, body);
      if (id && discarded) {
        HirValue *produced = nullptr;
        for (HirValue &candidate : body.values)
          if (candidate.id == *id)
            produced = &candidate;
        if (produced == nullptr) {
          lifecycleValid = false;
          return std::nullopt;
        }
        produced->sequencedInputs.insert(produced->sequencedInputs.begin(),
                                         *discarded);
      }
      if (id) {
        const bool grouping = wrapper;
        std::optional<SemanticDirectInitializationProof> proof;
        if (!grouping) {
          proof = model.directInitializationProof(expression);
          if (!proof) {
            lifecycleValid = false;
            return std::nullopt;
          }
        }
        body.directInitializations.push_back(
            {.source = &expression,
             .producer = producer,
             .value = *id,
             .type = info->type,
             .constructionProof = std::move(proof)});
        output.program.sourceValueIds[&expression].push_back(*id);
      }
      return id;
    }
    if (const auto *initializer = exprAs<ArrayInitializer>(&expression)) {
      if (const auto *collection = model.findCollection(*initializer)) {
        return lowerCollection(*initializer, *collection, model, classArguments,
                               classValueArguments, body);
      }
    }
    if (const auto *unary = dynamic_cast<const Unary *>(&expression);
        unary != nullptr && unary->oper().kind == TokenKind::QUESTION) {
      if (const ResolvedTryablePropagationInfo *propagation =
              model.findTryablePropagation(*unary)) {
        return lowerPropagation(*unary, *propagation, model, classArguments,
                                classValueArguments, body);
      }
      lifecycleValid = false;
      return std::nullopt;
    }
    if (const auto *unary = dynamic_cast<const Unary *>(&expression);
        unary != nullptr && unary->oper().kind == TokenKind::AWAIT) {
      if (const ResolvedAwaitInfo *await = model.findAwait(*unary))
        return lowerAwait(*unary, *await, model, classArguments,
                          classValueArguments, body);
      lifecycleValid = false;
      return std::nullopt;
    }
    // Grouping does not create another closure environment. A parenthesized
    // lambda with its operand's exact type, category, access and traits is
    // that operand's value, as lambda calls already treat it, so every lambda
    // consumer sees the producer itself.
    if (const auto *grouping = exprAs<Grouping>(&expression)) {
      const ExpressionInfo *outer = model.findExpression(expression);
      const ExpressionInfo *inner =
          grouping->expression() ? model.findExpression(*grouping->expression())
                                 : nullptr;
      if (outer != nullptr && inner != nullptr &&
          outer->type.kind == SemanticType::Lambda && *outer == *inner) {
        const std::optional<HirValueId> id =
            lowerExpression(grouping->expression(), model, classArguments,
                            classValueArguments, body);
        if (id) {
          body.sourceAliases.push_back({.source = &expression, .value = *id});
          output.program.sourceValueIds[&expression].push_back(*id);
        }
        return id;
      }
    }
    const Expr *raw = &expression;
    if (const auto *call = exprAs<Call>(raw)) {
      const ResolvedCallInfo *resolved = model.findCall(*call);
      if (resolved && resolved->provisionalRequirement) {
        lifecycleValid = false;
        return std::nullopt;
      }
      if (resolved &&
          resolved->intrinsic == IntrinsicKind::SourceExpressionText) {
        const ExpressionInfo *info = model.findExpression(*raw);
        const auto constant = model.findConstant(*raw);
        const auto *text = constant ? constantText(*constant) : nullptr;
        if (!info || info->type != SemanticType::StringView || !text) {
          lifecycleValid = false;
          return std::nullopt;
        }
        // Source metadata is already a semantic literal. In particular, do
        // not lower its checked expression argument or its callee into an
        // executable value, call, move, loan, or failure edge.
        const HirValueId id = nextValueId++;
        body.values.push_back({.id = id,
                               .kind = HirValueKind::Literal,
                               .source = raw,
                               .info = *info,
                               .literal = Literal{std::string(*text)},
                               .constant = constant,
                               .programConstantSubstitution = true});
        output.program.sourceValueIds[raw].push_back(id);
        return id;
      }
    }
    HirValueKind kind = HirValueKind::Literal;
    std::vector<HirValueId> operands;
    std::optional<TokenKind> operation;
    std::optional<Literal> literal;
    std::optional<HirValueId> receiver;
    // An element assignment call whose synthesized receiver selection
    // carries the element bounds check.
    bool selectedElementReceiver = false;
    std::optional<HirLambdaId> lambdaTarget;
    std::optional<HirNativeCallbackAdapterId> nativeCallbackAdapter;
    std::optional<HirThreadTaskAdapterId> threadTaskAdapter;
    std::optional<HirFunctionInstanceId> functionItemTarget;
    std::optional<HirFunctionInstanceId> contextualConversionTarget;
    std::optional<EnumId> enumOwner;
    std::optional<ResolvedOperatorInfo> literalTextOperator;
    std::optional<EnumConstant> enumValue;
    std::optional<std::size_t> enumVariant;
    std::optional<std::size_t> payloadIndex;
    const auto lowerOperand = [&](const ExprPtr &operand) {
      if (const std::optional<HirValueId> id = lowerExpression(
              operand, model, classArguments, classValueArguments, body)) {
        operands.push_back(*id);
      }
    };

    if (const auto *assign = exprAs<Assign>(raw)) {
      const ResolvedOperatorInfo *resolved = model.findOperator(*assign);
      if (resolved != nullptr && isAssignmentOperator(resolved->kind)) {
        kind = HirValueKind::Call;
        const SymbolId symbol = model.findResolvedSymbol(*assign);
        HirValue target;
        target.id = nextValueId++;
        target.kind = assign->path().segments.size() == 1
                          ? HirValueKind::Variable
                          : HirValueKind::QualifiedName;
        target.symbol = symbol;
        // Assignment receivers are synthetic: semantic analysis owns their
        // exact referenced type, access, and nominal lifecycle/borrow traits.
        // Reconstructing those facts from the declaration symbol creates a
        // second, incomplete type-classification path in HIR.
        target.info = resolved->receiverInfo;
        if (target.info.type == SemanticType::Unknown ||
            target.info.category != ValueCategory::Place) {
          lifecycleValid = false;
          return std::nullopt;
        }
        if (const PlaceKey *place = model.findPlace(*assign)) {
          target.place = qualifyPlace(*place, body.placeDomain);
        }
        receiver = target.id;
        operands.push_back(target.id);
        body.values.push_back(std::move(target));
      } else {
        kind = HirValueKind::Assignment;
        operation = assign->oper().kind;
      }
      lowerOperand(assign->value());
    } else if (const auto *initializer = exprAs<ArrayInitializer>(raw)) {
      kind = HirValueKind::ArrayInitializer;
      if (initializer->elements().empty()) {
        const ResolvedConstructionInfo *construction =
            model.findArrayElementConstruction(*initializer);
        const ExpressionInfo *arrayInfo = model.findExpression(*initializer);
        if (construction != nullptr && arrayInfo != nullptr &&
            fixedClassLeafArrayType(arrayInfo->type)) {
          operands.reserve(
              static_cast<std::size_t>(arrayInfo->type.arrayLength));
          for (std::uint64_t index = 0; index < arrayInfo->type.arrayLength;
               ++index) {
            if (const std::optional<HirValueId> element =
                    lowerDefaultNestedArrayElement(
                        arrayInfo->type.arguments.front(), *initializer,
                        *construction, model, classArguments,
                        classValueArguments, body)) {
              operands.push_back(*element);
            } else {
              lifecycleValid = false;
              break;
            }
          }
        }
      } else {
        for (const ExprPtr &element : initializer->elements()) {
          lowerOperand(element);
        }
      }
    } else if (const auto *binary = exprAs<Binary>(raw)) {
      kind = HirValueKind::Binary;
      operation = binary->oper().kind;
      const auto *resolved = model.findOperator(*raw);
      if (resolved && resolved->literalText) {
        // Semantics has proved that every leaf is a literal and every join
        // is a trusted text operation. Flatten once, without materializing
        // intermediate owners or reinterpreting source escape spellings.
        std::string bytes;
        bytes.reserve(resolved->literalText->size);
        std::vector<const Expr *> pending{raw};
        while (!pending.empty()) {
          const Expr *part = pending.back();
          pending.pop_back();
          if (const auto *group = exprAs<Grouping>(part)) {
            pending.push_back(group->expression().get());
          } else if (const auto *join = exprAs<Binary>(part)) {
            pending.push_back(join->right().get());
            pending.push_back(join->left().get());
          } else if (const auto *leaf = exprAs<LiteralExpr>(part)) {
            const auto *text = std::get_if<std::string>(&leaf->value());
            if (!text) {
              lifecycleValid = false;
              return std::nullopt;
            }
            bytes.append(*text);
          } else {
            lifecycleValid = false;
            return std::nullopt;
          }
        }
        const auto *factory =
            model.findFunction(resolved->literalText->factory);
        if (!factory || bytes.size() != resolved->literalText->size) {
          lifecycleValid = false;
          return std::nullopt;
        }
        literalTextOperator =
            ResolvedOperatorInfo{.operandArguments = true,
                                 .function = factory->id,
                                 .declaration = factory->declaration,
                                 .kind = OverloadedOperator::Plus,
                                 .returnType = factory->returnType,
                                 .parameterTypes = factory->parameterTypes};
        for (std::size_t index = 0; index < 2; ++index) {
          const HirValueId id = nextValueId++;
          body.values.push_back(
              {.id = id,
               .kind = HirValueKind::Literal,
               .source = raw,
               .info = {.type = SemanticType::StringView,
                        .traits = semanticTraits(SemanticType::StringView)},
               .literal =
                   Literal{index == 0 ? std::move(bytes) : std::string{}}});
          operands.push_back(id);
        }
      } else {
        lowerOperand(binary->left());
        lowerOperand(binary->right());
      }
    } else if (const ResolvedOperatorInfo *conversion =
                   model.findOperator(*raw);
               conversion != nullptr &&
               explicitConversionReceiver(*raw, *conversion) != nullptr) {
      // `int(source)` and `Target(source)` call the source's conversion
      // operator, whose receiver is the converted value.
      kind = HirValueKind::Call;
      lowerOperand(*explicitConversionReceiver(*raw, *conversion));
      if (!operands.empty()) {
        receiver = operands.front();
      }
    } else if (const auto *call = exprAs<Call>(raw)) {
      const ResolvedCallInfo *resolved = model.findCall(*call);
      const ResolvedPayloadConstructionInfo *payload =
          model.findPayloadConstruction(*call);
      const ResolvedConstructionInfo *construction =
          model.findConstruction(*call);
      const ClassTypeInfo *constructedClass =
          construction == nullptr ||
                  construction->constructedType.kind != SemanticType::Class
              ? nullptr
              : baseModel->findClassType(construction->constructedType.classId);
      kind = payload != nullptr ? HirValueKind::PayloadConstruction
             : construction != nullptr && constructedClass != nullptr &&
                     constructedClass->kind == ClassKind::Union &&
                     construction->constructor == 0 &&
                     (resolved == nullptr ||
                      resolved->intrinsic == IntrinsicKind::None)
                 ? HirValueKind::DirectInitializer
             : resolved != nullptr && resolved->intrinsic == IntrinsicKind::Move
                 ? HirValueKind::Move
                 : HirValueKind::Call;
      if (payload != nullptr) {
        enumOwner = payload->owner;
        enumVariant = payload->variantIndex;
      } else if (kind == HirValueKind::Call) {
        // A resolved type construction has no runtime callee value. Retaining
        // its type-name expression would create an untyped, semantically
        // unrecorded HIR operand beside the exact constructor target.
        if (construction == nullptr &&
            (resolved == nullptr || resolved->argumentReceiver == nullptr) &&
            model.findExpression(*call->callee()) != nullptr) {
          lowerOperand(call->callee());
        }
        // An implicit receiver exists only for an unqualified call that
        // resolves to a non-static member of the enclosing class. A free
        // function is not static, so testing staticness alone attached a
        // spurious receiver to every unqualified free-function call made
        // inside a member body.
        const FunctionInfo *resolvedInfo =
            resolved != nullptr && resolved->declaration != nullptr
                ? model.findFunction(*resolved->declaration)
                : nullptr;
        if (resolvedInfo != nullptr && resolvedInfo->ownerClass != 0 &&
            !resolved->declaration->isStatic() &&
            exprAs<Variable>(call->callee().get()) != nullptr &&
            currentReceiverType.kind == SemanticType::Class) {
          receiver = lowerImplicitReceiver(body);
        }
      }
      if (!validResolvedCallArguments(*call, resolved))
        lifecycleValid = false;
      for (std::size_t index = 0;
           index < resolvedCallArgumentCount(*call, resolved); ++index) {
        const std::size_t lowered = operands.size();
        lowerOperand(*resolvedCallArgument(*call, resolved, index));
        // A normalized receiver written with `->` is the place its selected
        // access step designates, not the written object.
        const auto *member = exprAs<Get>(call->callee().get());
        if (index != 0 || resolved == nullptr ||
            resolved->argumentReceiver == nullptr || member == nullptr ||
            member->access().kind != TokenKind::ARROW)
          continue;
        const ResolvedOperatorInfo *arrow = model.findOperator(*member);
        if (arrow == nullptr || arrow->kind != OverloadedOperator::Arrow ||
            operands.size() != lowered + 1) {
          lifecycleValid = false;
          continue;
        }
        operands.back() =
            lowerArrowAccessCall(operands.back(), *arrow, *member, body);
      }
    } else if (const auto *conditional = exprAs<ConditionalExpr>(raw)) {
      kind = HirValueKind::Conditional;
      lowerOperand(conditional->condition());
      ++conditionalOperands;
      lowerOperand(conditional->thenExpression());
      lowerOperand(conditional->elseExpression());
      --conditionalOperands;
    } else if (const auto *conversion = exprAs<Conversion>(raw)) {
      kind = HirValueKind::Conversion;
      lowerOperand(conversion->value());
    } else if (const auto *initializer = exprAs<DirectInitializer>(raw)) {
      kind = HirValueKind::DirectInitializer;
      const auto *construction = model.findConstruction(*raw);
      if (construction != nullptr &&
          !construction->designatedArguments.empty()) {
        const SemanticType &target = construction->constructedType;
        const ClassTypeInfo *owner = baseModel->findClassType(target.classId);
        std::optional<SemanticInstanceAnalysis> defaults;
        for (const Expr *argument : construction->designatedArguments) {
          const bool declarationDefault =
              owner != nullptr &&
              std::any_of(owner->fields.begin(), owner->fields.end(),
                          [&](const ClassFieldTypeInfo &field) {
                            return field.declaration != nullptr &&
                                   field.declaration->initializer().get() ==
                                       argument;
                          });
          if (declarationDefault && !defaults &&
              (!target.arguments.empty() || !target.valueArguments.empty())) {
            defaults.emplace(instanceProvider->analyzeClassFieldInitializers(
                target.classId, target.arguments, target.valueArguments));
            retainInstanceSymbols(defaults->model);
            appendInstanceDiagnostics(std::move(defaults->diagnostics),
                                      tokenSpan(initializer->brace()),
                                      discoveryOrigin);
          }
          if (const auto active = activeDefaultArguments.find(argument);
              constantClosure && !output.endlessDefault &&
              active != activeDefaultArguments.end() &&
              active->second == conditionalOperands)
            output.endlessDefault = initializer->brace();
          if (auto lowered = lowerDefaultArgument(
                  argument,
                  declarationDefault && defaults ? defaults->model : model,
                  declarationDefault ? target.arguments.items()
                                     : classArguments,
                  declarationDefault ? target.valueArguments
                                     : classValueArguments,
                  body)) {
            operands.push_back(*lowered);
          } else {
            lifecycleValid = false;
          }
        }
      } else {
        for (const ExprPtr &argument : initializer->arguments()) {
          lowerOperand(argument);
        }
      }
    } else if (const auto *set = exprAs<DereferenceSet>(raw)) {
      const ResolvedOperatorInfo *resolved = model.findOperator(*set);
      if (resolved != nullptr && isAssignmentOperator(resolved->kind)) {
        kind = HirValueKind::Call;
        lowerOperand(set->object());
        if (!operands.empty()) {
          HirValue target{
              .id = nextValueId++,
              .kind = HirValueKind::Unary,
              .source = raw,
              .info = ExpressionInfo{.type = resolved->dispatchOwner,
                                     .category = ValueCategory::Place,
                                     .access = AccessMode::Mutable,
                                     .traits = semanticTraits(
                                         resolved->dispatchOwner)},
              .unsafeOperation = model.unsafeOperation(*raw),
              .operands = {operands.front()},
              .operation = TokenKind::STAR,
          };
          if (const PlaceKey *place = model.findPlace(*raw)) {
            target.place = qualifyPlace(*place, body.placeDomain);
          }
          if (const ResolvedOperatorInfo *projection =
                  model.findProjectionOperator(*set)) {
            configureOperatorCall(target, *projection, body);
          }
          const HirValueId targetId = target.id;
          body.values.push_back(std::move(target));
          operands = {targetId};
          receiver = targetId;
        }
        lowerOperand(set->value());
      } else {
        kind = HirValueKind::DereferenceSet;
        operation = set->oper().kind;
        lowerOperand(set->object());
        lowerOperand(set->value());
      }
    } else if (const auto *set = exprAs<PlaceSet>(raw)) {
      const ResolvedOperatorInfo *resolved = model.findOperator(*set);
      lowerOperand(set->target());
      if (resolved != nullptr && isAssignmentOperator(resolved->kind)) {
        kind = HirValueKind::Call;
        if (!operands.empty())
          receiver = operands.front();
      } else {
        kind = HirValueKind::PlaceSet;
        operation = set->oper().kind;
      }
      lowerOperand(set->value());
    } else if (const auto *get = exprAs<Get>(raw)) {
      kind = HirValueKind::MemberAccess;
      operation = get->access().kind;
      lowerOperand(get->object());
    } else if (const auto *grouping = exprAs<Grouping>(raw)) {
      kind = HirValueKind::Grouping;
      lowerOperand(grouping->expression());
    } else if (const auto *index = exprAs<Index>(raw)) {
      kind = HirValueKind::Index;
      lowerOperand(index->object());
      lowerOperand(index->index());
    } else if (const auto *set = exprAs<IndexSet>(raw)) {
      const ResolvedOperatorInfo *resolved = model.findOperator(*set);
      if (resolved != nullptr && isAssignmentOperator(resolved->kind)) {
        kind = HirValueKind::Call;
        lowerOperand(set->object());
        lowerOperand(set->index());
        if (operands.size() == 2) {
          HirValue target{
              .id = nextValueId++,
              .kind = HirValueKind::Index,
              .source = raw,
              .info = ExpressionInfo{.type = resolved->dispatchOwner,
                                     .category = ValueCategory::Place,
                                     .access = AccessMode::Mutable,
                                     .traits = semanticTraits(
                                         resolved->dispatchOwner)},
              .unsafeOperation = model.unsafeOperation(*raw),
              .operands = operands,
          };
          if (const PlaceKey *place = model.findPlace(*raw)) {
            target.place = qualifyPlace(*place, body.placeDomain);
          }
          // The receiver selection owns the store's element bounds check.
          if (const DefinedFailureOperation *failure =
                  model.findDefinedFailure(*raw))
            for (const DefinedFailureOrigin &origin : failure->localOrigins)
              if (indexBoundsOrigin(origin))
                target.definedFailure.localOrigins.push_back(origin);
          selectedElementReceiver = true;
          if (const ResolvedOperatorInfo *projection =
                  model.findProjectionOperator(*set)) {
            configureOperatorCall(target, *projection, body);
          }
          const HirValueId targetId = target.id;
          body.values.push_back(std::move(target));
          operands = {targetId};
          receiver = targetId;
        }
        lowerOperand(set->value());
      } else {
        kind = HirValueKind::IndexSet;
        operation = set->oper().kind;
        lowerOperand(set->object());
        lowerOperand(set->index());
        lowerOperand(set->value());
      }
    } else if (const auto *lambda = exprAs<Lambda>(raw)) {
      kind = HirValueKind::Lambda;
      // The body may call a lambda that a capture's initializer writes.
      for (const LambdaCapture &capture : lambda->captures()) {
        lowerOperand(capture.initializer);
      }
      const HirLambdaId target =
          lowerLambda(*lambda, model, classArguments, classValueArguments);
      if (target != 0) {
        lambdaTarget = target;
      }
    } else if (exprAs<MemberRequirement>(raw) != nullptr ||
               exprAs<ConceptTest>(raw) != nullptr) {
      kind = HirValueKind::Literal;
      if (const auto constant = model.findConstant(*raw)) {
        if (const auto *value = std::get_if<bool>(&*constant))
          literal = Literal{*value};
      }
    } else if (exprAs<LayoutQuery>(raw) != nullptr) {
      kind = HirValueKind::LayoutQuery;
      if (const std::optional<ConstantValue> constant =
              model.findConstant(*raw)) {
        if (const auto *integer = std::get_if<ConstantInteger>(&*constant);
            integer != nullptr && !integer->negative) {
          literal = Literal{integer->magnitude};
        }
      }
    } else if (const auto *literalExpression = exprAs<LiteralExpr>(raw)) {
      const ResolvedConstructionInfo *construction =
          model.findConstruction(*literalExpression);
      if (construction != nullptr &&
          construction->constructedType.kind == SemanticType::Class &&
          construction->parameterTypes.size() == 1 &&
          construction->parameterTypes.front() == SemanticType::NullPtr &&
          std::holds_alternative<std::nullptr_t>(literalExpression->value())) {
        HirValue argument;
        argument.id = nextValueId++;
        argument.kind = HirValueKind::Literal;
        argument.info =
            ExpressionInfo{.type = SemanticType::NullPtr,
                           .category = ValueCategory::Value,
                           .access = AccessMode::ReadOnly,
                           .traits = semanticTraits(SemanticType::NullPtr)};
        argument.literal = literalExpression->value();
        operands.push_back(argument.id);
        body.values.push_back(std::move(argument));
        kind = HirValueKind::DirectInitializer;
      } else {
        kind = HirValueKind::Literal;
        literal = literalExpression->value();
      }
    } else if (const auto *logical = exprAs<Logical>(raw)) {
      kind = HirValueKind::Logical;
      operation = logical->oper().kind;
      lowerOperand(logical->left());
      ++conditionalOperands;
      lowerOperand(logical->right());
      --conditionalOperands;
    } else if (const auto *fold = exprAs<PackFold>(raw)) {
      kind = HirValueKind::PackFold;
      if (const auto *pattern = exprAs<Call>(fold->pattern().get())) {
        for (const ExprPtr &argument : pattern->arguments()) {
          lowerOperand(argument);
        }
      }
    } else if (exprAs<PackExpansion>(raw) != nullptr) {
      kind = HirValueKind::PackExpansion;
    } else if (const auto *postfix = exprAs<Postfix>(raw)) {
      kind = HirValueKind::Postfix;
      operation = postfix->oper().kind;
      lowerOperand(postfix->expression());
    } else if (const auto *qualified = exprAs<QualifiedName>(raw);
               qualified && constantClosure &&
               model.findEnumerator(*qualified) == nullptr &&
               model.findExpression(*raw) != nullptr &&
               constantIntegerDomain(model.findExpression(*raw)->type)
                   .has_value() &&
               (model.findExpression(*raw)->category == ValueCategory::Value ||
                model.findExpression(*raw)->access == AccessMode::ReadOnly) &&
               model.findConstant(*raw) &&
               std::holds_alternative<ConstantInteger>(
                   *model.findConstant(*raw)) &&
               !std::get<ConstantInteger>(*model.findConstant(*raw)).negative) {
      // A constant closure has no static storage plan: a qualified constant
      // such as Type::npos reads as its value, as a named constant does.
      kind = HirValueKind::Literal;
      literal = Literal{
          std::get<ConstantInteger>(*model.findConstant(*raw)).magnitude};
    } else if (const auto *qualified = exprAs<QualifiedName>(raw)) {
      kind = HirValueKind::QualifiedName;
      if (const ResolvedEnumeratorInfo *resolved =
              model.findEnumerator(*qualified)) {
        enumOwner = resolved->owner;
        enumValue = resolved->value;
        enumVariant = resolved->variantIndex;
        const EnumTypeInfo *enumeration =
            baseModel->findEnumType(resolved->owner);
        if (enumeration != nullptr && enumeration->payload) {
          kind = HirValueKind::PayloadConstruction;
        }
      }
    } else if (exprAs<This>(raw) != nullptr) {
      kind = HirValueKind::This;
    } else if (const auto *set = exprAs<Set>(raw)) {
      const ResolvedOperatorInfo *resolved = model.findOperator(*set);
      if (resolved != nullptr && isAssignmentOperator(resolved->kind)) {
        kind = HirValueKind::Call;
        lowerOperand(set->object());
        if (!operands.empty()) {
          HirValue target{
              .id = nextValueId++,
              .kind = HirValueKind::MemberAccess,
              .source = raw,
              .info = ExpressionInfo{.type = resolved->dispatchOwner,
                                     .category = ValueCategory::Place,
                                     .access = AccessMode::Mutable,
                                     .traits = semanticTraits(
                                         resolved->dispatchOwner)},
              .unsafeOperation = model.unsafeOperation(*raw),
              .symbol = model.findResolvedSymbol(*raw),
              .operands = {operands.front()},
              .operation = set->access().kind,
          };
          // This synthetic receiver selects the same referent as an ordinary
          // field read; MIR must not address the stored reference slot.
          recordStoredReferenceAccess(target, model);
          HirValueId targetId = target.id;
          if (const ResolvedOperatorInfo *projection =
                  model.findProjectionOperator(*set)) {
            const ExpressionInfo projectedFieldInfo = target.info;
            configureOperatorCall(target, *projection, body);
            target.info = projectedFieldInfo;
            targetId = splitOverloadedArrowProjection(std::move(target),
                                                      *projection, body);
          } else {
            if (const PlaceKey *place = model.findPlace(*raw)) {
              target.place = qualifyPlace(*place, body.placeDomain);
            }
            body.values.push_back(std::move(target));
          }
          operands = {targetId};
          receiver = targetId;
        }
        lowerOperand(set->value());
      } else {
        kind = HirValueKind::MemberSet;
        operation = set->oper().kind;
        lowerOperand(set->object());
        lowerOperand(set->value());
      }
    } else if (const auto *unary = exprAs<Unary>(raw)) {
      const SemanticType *rangeType =
          unary->rangeObject() ? model.findType(*unary->rangeObject())
                               : nullptr;
      const SemanticType *concreteRangeType = rangeType;
      if (concreteRangeType != nullptr &&
          concreteRangeType->kind == SemanticType::Reference &&
          concreteRangeType->arguments.size() == 1) {
        concreteRangeType = &concreteRangeType->arguments.front();
      }
      if (concreteRangeType != nullptr &&
          concreteRangeType->kind == SemanticType::Array) {
        kind = HirValueKind::Index;
        lowerOperand(unary->rangeObject());
        lowerOperand(unary->right());
      } else {
        kind = HirValueKind::Unary;
        operation = unary->oper().kind;
        lowerOperand(unary->right());
      }
    } else if (exprAs<Variable>(raw) != nullptr) {
      const ExpressionInfo *info = model.findExpression(*raw);
      if (const std::optional<ConstantValue> constant =
              model.findConstant(*raw);
          info != nullptr && info->category == ValueCategory::Value &&
          constant) {
        if (const auto *integer = std::get_if<ConstantInteger>(&*constant);
            integer != nullptr && !integer->negative) {
          kind = HirValueKind::Literal;
          literal = Literal{integer->magnitude};
        } else {
          kind = HirValueKind::Variable;
        }
      } else {
        kind = HirValueKind::Variable;
      }
    }

    if (const NativeFunctionConversionInfo *conversion =
            model.findNativeFunctionConversion(*raw)) {
      kind = HirValueKind::NativeCallback;
      const HirNativeCallbackAdapterId adapter =
          enqueueNativeCallback(*conversion);
      if (adapter != 0) {
        nativeCallbackAdapter = adapter;
      }
    }
    if (const FunctionItemSelectionInfo *selection =
            model.findFunctionItemSelection(*raw)) {
      kind = HirValueKind::FunctionItem;
      if (const FunctionInfo *target =
              baseModel->findFunction(selection->function)) {
        const HirFunctionInstanceId instance =
            enqueueFunction(*target, {}, {}, {}, {}, target->returnType,
                            target->parameterTypes);
        if (instance != 0) {
          functionItemTarget = instance;
        }
      }
      if (!functionItemTarget) {
        lifecycleValid = false;
      }
    }

    HirValue value{.id = nextValueId++,
                   .kind = kind,
                   .source = raw,
                   .unsafeOperation = model.unsafeOperation(*raw),
                   .vouchedForeignCall = model.vouchedForeignCall(*raw),
                   .symbol = model.findResolvedSymbol(*raw),
                   .operands = std::move(operands),
                   .operation = operation,
                   .literal = std::move(literal),
                   .constant = model.findConstant(*raw),
                   .programConstantSubstitution =
                       model.isProgramConstantSubstitution(*raw),
                   .declarationQuery = declarationQuery(model, *raw),
                   .receiver = receiver,
                   .functionTarget = functionItemTarget,
                   .nativeCallbackAdapter = nativeCallbackAdapter,
                   .threadTaskAdapter = threadTaskAdapter,
                   .lambdaTarget = lambdaTarget,
                   .enumOwner = enumOwner,
                   .enumValue = enumValue,
                   .enumVariant = enumVariant,
                   .payloadIndex = payloadIndex};
    // A member assignment operator (`p->n += k`) selects its receiver field
    // through the synthesized member access, which carries the raw member
    // selection. The operator call itself is an ordinary method call on
    // that field, not a `pointer->method()` call on the pointee.
    if (kind == HirValueKind::Call && exprAs<Set>(raw) != nullptr &&
        value.unsafeOperation == UnsafeOperationKind::RawMember && receiver)
      if (const HirValue *target = body.findValue(*receiver);
          target != nullptr && target->kind == HirValueKind::MemberAccess &&
          target->unsafeOperation == UnsafeOperationKind::RawMember)
        value.unsafeOperation = UnsafeOperationKind::None;
    if (const auto *complete = model.findBorrowDependencySet(*raw)) {
      value.borrowDependencies = *complete;
      value.borrowDependencies->dependencies.clear();
      for (const auto &dependency : complete->dependencies) {
        auto lowered = dependency;
        lowered.place = qualifyPlace(dependency.place, body.placeDomain);
        value.borrowDependencies->dependencies.push_back(std::move(lowered));
      }
    }
    for (const auto &dependency : model.findCaptureBorrowDependencies(*raw)) {
      auto lowered = dependency;
      lowered.place = qualifyPlace(dependency.place, body.placeDomain);
      value.captureBorrowDependencies.push_back(std::move(lowered));
    }
    if (const auto *call = exprAs<Call>(raw);
        call != nullptr && exprAs<Get>(call->callee().get()) != nullptr &&
        model.typeOf(*call->callee()).kind != SemanticType::FunctionItem &&
        (model.findCall(*call) == nullptr ||
         model.findCall(*call)->argumentReceiver == nullptr) &&
        !value.operands.empty()) {
      const HirValue *callee = body.findValue(value.operands.front());
      if (callee != nullptr && callee->kind == HirValueKind::MemberAccess &&
          !callee->operands.empty()) {
        value.receiver =
            callee->unsafeOperation == UnsafeOperationKind::RawMember
                ? std::optional<HirValueId>{callee->id}
                : std::optional<HirValueId>{callee->operands.front()};
      }
    }
    if (const DefinedFailureOperation *failure =
            model.findDefinedFailure(*raw)) {
      value.definedFailure = *failure;
      if (selectedElementReceiver)
        std::erase_if(value.definedFailure.localOrigins, indexBoundsOrigin);
    }
    if (const ExpressionInfo *info = model.findExpression(*raw)) {
      value.info = *info;
      (void)enqueueClass(info->type);
      if (constantClosure && value.symbol &&
          info->category == ValueCategory::Place)
        stageConstantProgramStorage(value.symbol);
    }
    const auto *stagedSymbol = stagingOuterExpression &&
                                       value.kind == HirValueKind::Variable &&
                                       value.constant
                                   ? model.database().findSymbol(value.symbol)
                                   : nullptr;
    if (stagedSymbol && stagedSymbol->kind == SymbolKind::LocalVariable &&
        !constantAddressDependencies(*value.constant).empty()) {
      // The enclosing function does not execute in this staged entry.
      // Reuse its verified constant value in an evaluation-local slot.
      value.kind = HirValueKind::Literal;
      value.info.category = ValueCategory::Value;
      value.programConstantSubstitution = true;
      value.symbol = 0;
    }
    if (constantClosure && value.programConstantSubstitution && value.constant)
      for (const auto storage : constantAddressDependencies(*value.constant))
        stageConstantProgramStorage(storage);
    if (const auto *assertion = model.findRawReferenceAssertion(*raw)) {
      const auto *dereference = exprAs<Unary>(raw);
      if (!dereference || value.operands.size() != 1 ||
          assertion->ownerReference.kind != SemanticType::Reference ||
          assertion->ownerReference.arguments.size() != 1) {
        lifecycleValid = false;
      } else {
        const auto access = assertion->ownerReference.referenceAccess;
        HirValueId witness = 0;
        if (assertion->owner.receiver) {
          witness = lowerImplicitReceiver(body);
        } else {
          witness = nextValueId++;
          const auto &owner = assertion->ownerReference.arguments.front();
          body.values.push_back(
              {.id = witness,
               .kind = HirValueKind::Variable,
               .info = {.type = owner,
                        .category = ValueCategory::Place,
                        .access = access,
                        .traits = instanceProvider->traitsFor(owner)},
               .symbol = assertion->owner.root,
               .place = qualifyPlace(assertion->owner, body.placeDomain)});
        }
        value.kind = kind = HirValueKind::Call;
        value.operation.reset();
        value.place.reset();
        value.intrinsic = access == AccessMode::Mutable
                              ? IntrinsicKind::RawBorrowMut
                              : IntrinsicKind::RawBorrow;
        value.parameterTypes = {model.typeOf(*dereference->right()),
                                assertion->ownerReference};
        value.operands.push_back(witness);
        value.borrowOrigin = BorrowOriginKind::Argument;
        value.borrowArgument = 1;
        value.borrowAccess = access;
        value.info.access = access;
      }
    }
    if (value.kind == HirValueKind::Grouping && value.operands.size() == 1) {
      if (const auto *inner = body.findValue(value.operands.front())) {
        value.retainedReceiverProjection = inner->retainedReceiverProjection;
        value.retainedReceiverOwner = inner->retainedReceiverOwner;
      }
    }
    if (kind == HirValueKind::PackExpansion) {
      if (value.info.type.kind != SemanticType::TypePack ||
          !value.info.type.concretePack || value.symbol == 0) {
        lifecycleValid = false;
      } else {
        value.packExpansionElements.reserve(value.info.type.arguments.size());
        for (std::size_t index = 0; index < value.info.type.arguments.size();
             ++index) {
          const SemanticType &element = value.info.type.arguments[index];
          const SemanticTypeTraits traits =
              instanceProvider->traitsFor(element);
          const bool storedEntry = element.kind == SemanticType::Class &&
                                   model.isPackStoredEntry(value.symbol, index);
          HirCallInputKind inputKind = HirCallInputKind::Value;
          if (element.kind == SemanticType::Reference) {
            inputKind = element.referenceAccess == AccessMode::Mutable
                            ? HirCallInputKind::MutableBorrow
                            : HirCallInputKind::ReadBorrow;
          } else if (orderedValueParameterType(element)) {
            inputKind = HirCallInputKind::Value;
          } else if (orderedOwningParameterType(element) &&
                     (!traits.containsBorrowedState || storedEntry) &&
                     traits.copyable) {
            inputKind = HirCallInputKind::CopyValue;
          } else if (orderedOwningParameterType(element) &&
                     (!traits.containsBorrowedState || storedEntry) &&
                     traits.movable) {
            inputKind = HirCallInputKind::MoveValue;
          } else {
            lifecycleValid = false;
          }
          value.packExpansionElements.push_back(
              {.type = element, .traits = traits, .kind = inputKind});
        }
      }
    }
    const ResolvedOperatorInfo *resolvedValueOperator =
        literalTextOperator ? &*literalTextOperator : model.findOperator(*raw);
    if (resolvedValueOperator == nullptr &&
        (value.kind == HirValueKind::DereferenceSet ||
         value.kind == HirValueKind::IndexSet)) {
      // A built-in compound update still has a separately selected target
      // accessor. Preserve that exact call instead of manufacturing a raw
      // dereference/index projection of the accessor's class receiver.
      resolvedValueOperator = model.findProjectionOperator(*raw);
    }
    if (resolvedValueOperator == nullptr &&
        value.kind == HirValueKind::MemberSet) {
      const ResolvedOperatorInfo *projection =
          model.findProjectionOperator(*raw);
      if (projection != nullptr &&
          projection->kind == OverloadedOperator::Arrow) {
        // Scalar compound assignment has no overloaded mutation operator.
        // Its separately resolved arrow still owns evaluation of the target.
        resolvedValueOperator = projection;
      }
    }
    const bool loweredAssignmentCall =
        value.kind == HirValueKind::Call && resolvedValueOperator != nullptr &&
        isAssignmentOperator(resolvedValueOperator->kind);
    if (!loweredAssignmentCall && !model.findRawReferenceAssertion(*raw)) {
      if (const PlaceKey *place = model.findPlace(*raw)) {
        value.place = qualifyPlace(*place, body.placeDomain);
      }
    }
    // In a generic body the assignment of an open T replaces the value. For
    // this T it calls the operator, which only uses the target.
    const OwnershipEvent *event =
        loweredAssignmentCall ? nullptr : model.findOwnershipEvent(*raw);
    if (event != nullptr) {
      value.ownership = qualifyOwnershipEvent(*event, body.placeDomain);
      if (!value.place) {
        value.place = value.ownership->place;
      }
    }
    // A constructor body records no receiver place for its fields, so an
    // unqualified instance field there is identified by its resolved symbol.
    const SymbolRecord *implicitField =
        (value.kind == HirValueKind::Variable ||
         value.kind == HirValueKind::Assignment) &&
                value.symbol != 0 && !value.place &&
                currentReceiverType.kind == SemanticType::Class
            ? model.database().findSymbol(value.symbol)
            : nullptr;
    if ((value.kind == HirValueKind::Variable ||
         value.kind == HirValueKind::Assignment) &&
        value.symbol != 0 &&
        ((value.place && value.place->receiver) ||
         (implicitField && implicitField->kind == SymbolKind::Field &&
          !implicitField->staticMember))) {
      // Preserve the resolved meaning of an unqualified instance field in
      // HIR. It is the same receiver projection as `this.field`, even though
      // the source omitted the explicit receiver.
      kind = value.kind == HirValueKind::Assignment
                 ? HirValueKind::MemberSet
                 : HirValueKind::MemberAccess;
      value.kind = kind;
      value.operands.insert(value.operands.begin(),
                            lowerImplicitReceiver(body));
    }
    if (const auto *call = exprAs<Call>(raw)) {
      if (const ResolvedCallInfo *resolved = model.findCall(*call)) {
        value.nativeCalleeType = resolved->nativeCalleeType;
        value.callableBoundary = resolved->callableBoundary;
        if (value.nativeCalleeType)
          value.callableInvocation = CallableInvocationCapability::Read;
        value.intrinsic = resolved->intrinsic;
        if (value.intrinsic == IntrinsicKind::FunctionPointerFromItem) {
          if (resolved->functionPointerFunction != 0) {
            if (const auto *target =
                    baseModel->findFunction(resolved->functionPointerFunction))
              value.functionPointerFunctionTarget =
                  enqueueFunction(*target, {}, {}, {}, {}, target->returnType,
                                  target->parameterTypes);
          }
          // The intrinsic's type arguments are its signature and target.
          if (resolved->functionPointerLambda != 0 &&
              resolved->typeArguments.size() == 2)
            value.functionPointerLambdaTarget =
                lambdaTargetFor(resolved->typeArguments[1]);
          if (value.functionPointerFunctionTarget.has_value() ==
              value.functionPointerLambdaTarget.has_value())
            lifecycleValid = false;
        }
        if ((value.intrinsic == IntrinsicKind::ObjectDestroy ||
             value.intrinsic == IntrinsicKind::ObjectRelocate ||
             value.intrinsic == IntrinsicKind::ObjectRelocateRange ||
             value.intrinsic == IntrinsicKind::ObjectTake ||
             (value.intrinsic == IntrinsicKind::ObjectConstruct ||
              value.intrinsic == IntrinsicKind::ObjectConstructOwned)) &&
            !resolved->typeArguments.empty())
          for (const auto &type : resolved->typeArguments)
            (void)seedConcreteDeclarationType(type);
        if ((value.intrinsic == IntrinsicKind::ObjectSize ||
             value.intrinsic == IntrinsicKind::ObjectAlignment) &&
            resolved->typeArguments.size() == 1) {
          value.objectLayoutType = resolved->typeArguments.front();
          (void)seedConcreteDeclarationType(*value.objectLayoutType);
        }
        value.neverReturns = resolved->neverReturns;
        value.intrinsicCallContractProof =
            model.intrinsicCallContractProof(*call);
        if (auto proof = model.noNormalBorrowResultProof(*call))
          value.noNormalBorrowResultProof =
              std::make_shared<const SemanticNoNormalBorrowResultProof>(
                  std::move(*proof));
        value.tracksCaller = resolved->tracksCaller;
        if (sourceLocationIntrinsic(value.intrinsic)) {
          value.sourceLocation = activeDefaultSourceLocation
                                     ? activeDefaultSourceLocation
                                     : std::optional<SourceLocationLiteral>(
                                           sourceLocationAt(*call));
        }
        value.retainedReceiverProjection = resolved->retainedReceiverProjection;
        if (resolved->retainedReceiverOwner != nullptr) {
          const auto anchor = std::find_if(
              body.values.rbegin(), body.values.rend(), [&](const HirValue &v) {
                return v.source == resolved->retainedReceiverOwner;
              });
          if (anchor == body.values.rend()) {
            lifecycleValid = false;
          } else {
            value.retainedReceiverOwner = anchor->id;
          }
        }
        value.dispatch = resolved->dispatch;
        value.dispatchOwner = resolved->dispatchOwner;
        value.parameterTypes = resolved->parameterTypes;
        value.borrowOrigin = resolved->borrowOrigin;
        value.borrowArgument = resolved->borrowArgument;
        value.borrowArguments = resolved->borrowArguments;
        value.borrowFields = resolved->borrowFields;
        // The callee's published text field holds this call's dynamic
        // argument (L-OWN-02); like a constructor's, the fact is the call's.
        value.dependentTextPublication = resolved->dependentTextPublication;
        value.provisionalTextRelays = resolved->provisionalTextRelays;
        value.restoresReferenceResult = resolved->restoresReferenceResult;
        value.restoredBorrowFields = resolved->restoredBorrowFields;
        value.borrowAccess = resolved->borrowAccess;
        value.borrowPlace = resolved->borrowPlace;
        if (value.borrowOrigin == BorrowOriginKind::Global &&
            value.borrowPlace) {
          ensurePlaceDomain(body);
          value.place =
              qualifyBorrowPlace(*value.borrowPlace, body.placeDomain);
        }
        if (constantSignatures) {
          // The analysis enters the contracts of a callee into its calls at
          // its end. A constant is lowered before that.
          ResolvedCallInfo contracts = *resolved;
          model.finalizeCallableArguments(contracts);
          value.callableArguments = std::move(contracts.callableArguments);
        } else {
          value.callableArguments = resolved->callableArguments;
        }
        if (resolved->intrinsic == IntrinsicKind::ThreadScope) {
          ensurePlaceDomain(body);
          if (resolved->scopedThreadTasks.size() !=
              resolved->parameterTypes.size())
            lifecycleValid = false;
          for (std::size_t index = 0;
               index < resolved->scopedThreadTasks.size(); ++index) {
            const auto &task = resolved->scopedThreadTasks[index];
            const auto &taskType = task.shape.taskType;
            const auto &entry = task.shape.entry;
            std::optional<HirFunctionInstanceId> functionTarget;
            std::optional<HirLambdaId> lambdaTarget;
            if (entry.function != 0 && entry.lambda == 0) {
              if (const auto *target =
                      baseModel->findFunction(entry.function)) {
                const auto instance =
                    enqueueFunction(*target,
                                    taskType.kind == SemanticType::Class
                                        ? taskType.arguments.items()
                                        : std::vector<SemanticType>{},
                                    taskType.kind == SemanticType::Class
                                        ? taskType.valueArguments
                                        : std::vector<CompileTimeValue>{},
                                    {}, {}, SemanticType::Void, {});
                if (instance != 0)
                  functionTarget = instance;
              }
            } else if (entry.lambda != 0 && entry.function == 0) {
              lambdaTarget = lambdaTargetFor(taskType);
              if (lambdaTarget)
                (void)demand(DemandKind::Lambda, *lambdaTarget);
            }
            if (functionTarget.has_value() == lambdaTarget.has_value()) {
              lifecycleValid = false;
              continue;
            }
            HirThreadTaskAdapter adapter{
                .id = output.program.threadTasks.size() + 1,
                .taskType = taskType,
                .spawnValue = value.id,
                .functionTarget = functionTarget,
                .lambdaTarget = lambdaTarget,
                .targetInvocation = entry.capability,
                .invocation = CallableInvocationCapability::Once,
                .scoped = true,
                .scopeArgument = index,
                .scopeDependencies = task.dependencies};
            for (auto &dependency : adapter.scopeDependencies)
              dependency.place =
                  qualifyPlace(dependency.place, body.placeDomain);
            value.scopedThreadTasks.push_back(adapter.id);
            output.program.threadTasks.push_back(std::move(adapter));
          }
          value.synchronization.kind =
              SynchronizationOperationKind::ThreadScope;
        }
        if (resolved->intrinsic == IntrinsicKind::ThreadSpawn &&
            resolved->parameterTypes.size() == 2 &&
            resolved->parameterTypes[1] != SemanticType::Unknown &&
            resolved->threadTaskEntry) {
          const SemanticType &taskType = resolved->parameterTypes[1];
          const SemanticType &handleReference = resolved->parameterTypes[0];
          const SemanticType *handleType =
              handleReference.kind == SemanticType::Reference &&
                      handleReference.arguments.size() == 1
                  ? &handleReference.arguments.front()
                  : nullptr;
          const SemanticType resultType =
              handleType != nullptr && handleType->arguments.size() == 1
                  ? handleType->arguments.front()
                  : SemanticType::Void;
          const ResolvedThreadTaskEntry &entry = *resolved->threadTaskEntry;
          std::optional<HirFunctionInstanceId> functionTarget;
          std::optional<HirLambdaId> lambdaTarget;
          if (entry.function != 0 && entry.lambda == 0 &&
              (taskType.kind == SemanticType::Class ||
               taskType.kind == SemanticType::FunctionItem)) {
            if (const FunctionInfo *target =
                    baseModel->findFunction(entry.function)) {
              const HirFunctionInstanceId instance =
                  enqueueFunction(*target,
                                  taskType.kind == SemanticType::Class
                                      ? taskType.arguments.items()
                                      : std::vector<SemanticType>{},
                                  taskType.kind == SemanticType::Class
                                      ? taskType.valueArguments
                                      : std::vector<CompileTimeValue>{},
                                  {}, {}, resultType, {});
              if (instance != 0) {
                functionTarget = instance;
              }
            }
          } else if (entry.lambda != 0 && entry.function == 0 &&
                     taskType.hasLambdaShape()) {
            lambdaTarget = lambdaTargetFor(taskType);
            if (lambdaTarget)
              (void)demand(DemandKind::Lambda, *lambdaTarget);
          }
          if (functionTarget.has_value() == lambdaTarget.has_value()) {
            lifecycleValid = false;
          } else {
            const HirThreadTaskAdapterId adapter =
                output.program.threadTasks.size() + 1;
            value.threadTaskAdapter = adapter;
            output.program.threadTasks.push_back(
                {.id = adapter,
                 .taskType = taskType,
                 .spawnValue = value.id,
                 .functionTarget = functionTarget,
                 .lambdaTarget = lambdaTarget,
                 .targetInvocation = entry.capability,
                 .invocation = CallableInvocationCapability::Once});
          }
        } else if (resolved->intrinsic == IntrinsicKind::ThreadSpawn &&
                   resolved->parameterTypes.size() == 2 &&
                   resolved->parameterTypes[1].kind !=
                       SemanticType::TypeParameter) {
          lifecycleValid = false;
        }
        if (resolved->intrinsic == IntrinsicKind::ThreadSpawn) {
          value.synchronization.kind =
              SynchronizationOperationKind::ThreadSpawn;
        } else if (resolved->intrinsic == IntrinsicKind::ThreadJoin ||
                   resolved->intrinsic == IntrinsicKind::ThreadAutoJoin) {
          value.synchronization.kind = SynchronizationOperationKind::ThreadJoin;
        } else if (resolved->intrinsic == IntrinsicKind::MutexLock ||
                   resolved->intrinsic == IntrinsicKind::MutexUnlock) {
          value.synchronization = resolved->synchronization;
          const SynchronizationOperationKind expected =
              resolved->intrinsic == IntrinsicKind::MutexLock
                  ? SynchronizationOperationKind::MutexLock
                  : SynchronizationOperationKind::MutexUnlock;
          if (value.synchronization.kind != expected ||
              !validSynchronizationOperation(value.synchronization)) {
            lifecycleValid = false;
          }
        } else if (resolved->intrinsic == IntrinsicKind::AtomicLoad ||
                   resolved->intrinsic == IntrinsicKind::AtomicWait ||
                   resolved->intrinsic == IntrinsicKind::AtomicNotifyOne ||
                   resolved->intrinsic == IntrinsicKind::AtomicNotifyAll ||
                   resolved->intrinsic == IntrinsicKind::AtomicStore ||
                   resolved->intrinsic == IntrinsicKind::AtomicExchange ||
                   resolved->intrinsic ==
                       IntrinsicKind::AtomicFetchAddWrapping ||
                   resolved->intrinsic ==
                       IntrinsicKind::AtomicFetchSubWrapping ||
                   resolved->intrinsic ==
                       IntrinsicKind::AtomicCompareExchange) {
          value.synchronization = resolved->synchronization;
          const SynchronizationOperationKind expected =
              resolved->intrinsic == IntrinsicKind::AtomicLoad
                  ? SynchronizationOperationKind::AtomicLoad
              : resolved->intrinsic == IntrinsicKind::AtomicWait
                  ? SynchronizationOperationKind::AtomicWait
              : resolved->intrinsic == IntrinsicKind::AtomicNotifyOne ||
                      resolved->intrinsic == IntrinsicKind::AtomicNotifyAll
                  ? SynchronizationOperationKind::AtomicNotify
              : resolved->intrinsic == IntrinsicKind::AtomicStore
                  ? SynchronizationOperationKind::AtomicStore
              : resolved->intrinsic == IntrinsicKind::AtomicExchange ||
                      resolved->intrinsic ==
                          IntrinsicKind::AtomicFetchAddWrapping ||
                      resolved->intrinsic ==
                          IntrinsicKind::AtomicFetchSubWrapping
                  ? SynchronizationOperationKind::AtomicReadModifyWrite
                  : SynchronizationOperationKind::AtomicCompareExchange;
          if (value.synchronization.kind != expected ||
              !validSynchronizationOperation(value.synchronization)) {
            lifecycleValid = false;
          }
        }
        if (resolved->intrinsic == IntrinsicKind::None &&
            resolved->function != 0 && resolved->declaration != nullptr) {
          value.synchronization = resolved->synchronization;
          if (const FunctionInfo *target =
                  baseModel->findFunction(resolved->function)) {
            value.functionTarget = enqueueFunction(
                *target,
                receiverClassArguments(call->callee(), *target,
                                       resolved->dispatchOwner, model,
                                       classArguments),
                receiverClassValueArguments(call->callee(), *target,
                                            resolved->dispatchOwner, model,
                                            classValueArguments),
                resolved->typeArguments, resolved->valueArguments,
                resolved->returnType, resolved->parameterTypes,
                callInstantiationSite(*call));
          }
        }
        if (!resolved->defaultArguments.empty() && value.functionTarget &&
            *value.functionTarget <= output.program.functions.size()) {
          const HirFunctionInstance &target =
              output.program.functions[*value.functionTarget - 1];
          std::vector<SemanticType> targetClassArguments;
          std::vector<CompileTimeValue> targetClassValueArguments;
          if (target.owner && *target.owner <= output.program.classes.size()) {
            const HirClassInstance &owner =
                output.program.classes[*target.owner - 1];
            targetClassArguments = owner.typeArguments;
            targetClassValueArguments = owner.valueArguments;
          }
          const SemanticModel &defaultModel =
              functionDefaults(*value.functionTarget);
          for (const Expr *defaultArgument : resolved->defaultArguments) {
            if (const std::optional<HirValueId> lowered = lowerDefaultArgument(
                    defaultArgument, defaultModel, targetClassArguments,
                    targetClassValueArguments, body, sourceLocationAt(*call))) {
              value.operands.push_back(*lowered);
              value.defaultArguments.push_back(*lowered);
            }
          }
        }
      }
      if (const ResolvedLambdaCallInfo *resolved =
              model.findLambdaCall(*call)) {
        value.parameterTypes = resolved->parameterTypes;
        value.borrowOrigin = resolved->borrowOrigin;
        value.borrowArgument = resolved->borrowArgument;
        value.borrowAccess = resolved->borrowAccess;
        value.borrowArguments = resolved->borrowArguments;
        // The callee is an explicit receiver even when a final pack prevents
        // formation of the fixed-arity call plan. MIR stages it before the
        // expanded arguments rather than losing the closure environment.
        if (value.operands.size() == call->arguments().size() + 1) {
          // Grouping has no evaluation or ownership effect. Preserve the
          // exact callable producer rather than creating a second closure
          // value merely to invoke a parenthesized lambda literal.
          const HirValue *callee = body.findValue(value.operands.front());
          while (callee != nullptr && callee->kind == HirValueKind::Grouping &&
                 callee->operands.size() == 1) {
            value.operands.front() = callee->operands.front();
            callee = body.findValue(value.operands.front());
          }
          value.receiver = value.operands.front();
        }
        value.callableBoundary = resolved->boundary;
        value.callableInvocation = resolved->capability;
        if (const auto *target = model.findLambda(resolved->type.lambdaId);
            target && target->specialization)
          value.lambdaTarget = lowerLambda(*target->declaration, model,
                                           classArguments, classValueArguments);
        else
          value.lambdaTarget = lambdaTargetFor(resolved->type);
      }
      if (model.findLambdaCall(*call) == nullptr &&
          model.findOperator(*call) == nullptr &&
          model.findCall(*call) == nullptr) {
        if (const DeferredCallableCallInfo *deferred =
                model.findDeferredCallableCall(*call)) {
          value.parameterTypes = deferred->parameterTypes;
          value.callableBoundary = deferred->boundary;
          value.callableInvocation = deferred->capability;
        }
      }
    }
    if (const auto *fold = exprAs<PackFold>(raw)) {
      if (const ResolvedPackFoldInfo *resolved = model.findPackFold(*fold)) {
        value.packFoldSymbol = resolved->packSymbol;
        value.packFoldParameter = resolved->packParameter;
        value.packFoldFunction = resolved->function;
        value.packFoldArgument = resolved->packArgument;
        value.packFoldElements.reserve(resolved->elements.size());
        if (value.operands.size() != resolved->packArgument + 1) {
          lifecycleValid = false;
          return std::nullopt;
        }
        const HirValueId pack = value.operands[resolved->packArgument];
        for (std::size_t index = 0; index < resolved->elements.size();
             ++index) {
          const ResolvedPackFoldElement &element = resolved->elements[index];
          const FunctionInfo *target =
              baseModel->findFunction(element.call.function);
          const HirFunctionInstanceId functionTarget =
              target == nullptr
                  ? 0
                  : enqueueFunction(*target, {}, {}, element.call.typeArguments,
                                    element.call.valueArguments,
                                    element.call.returnType,
                                    element.call.parameterTypes,
                                    tokenSpan(fold->ellipsis()));
          if (functionTarget == 0) {
            lifecycleValid = false;
          }
          // Each concrete invocation owns fresh evaluations of its named
          // prefix. Reusing their value IDs would cache a scalar load or TLS
          // Ensure across element calls, contrary to source call order.
          std::vector<HirValueId> arguments;
          for (std::size_t argument = 0; argument < resolved->packArgument;
               ++argument) {
            const auto *input = body.findValue(value.operands[argument]);
            if (!input || input->kind != HirValueKind::Variable) {
              lifecycleValid = false;
              return std::nullopt;
            }
            HirValue copy = *input;
            copy.id = nextValueId++;
            copy.source = nullptr;
            arguments.push_back(copy.id);
            body.values.push_back(std::move(copy));
          }
          const HirValueId projected = nextValueId++;
          body.values.push_back({.id = projected,
                                 .kind = HirValueKind::PackElement,
                                 .info = {.type = element.elementType,
                                          .category = ValueCategory::Place,
                                          .access = AccessMode::ReadOnly,
                                          .traits = instanceProvider->traitsFor(
                                              element.elementType)},
                                 .symbol = resolved->packSymbol,
                                 .operands = {pack},
                                 .packElement = index});
          arguments.push_back(projected);
          const auto plan = orderedArguments(
              arguments, element.call.parameterTypes, body, arguments.size());
          if (!plan) {
            lifecycleValid = false;
            return std::nullopt;
          }
          const HirValueId call = nextValueId++;
          body.values.push_back(
              {.id = call,
               .kind = HirValueKind::Call,
               .source = resolved->pattern,
               .info = {.type = SemanticType::Void,
                        .category = ValueCategory::Value,
                        .access = AccessMode::ReadOnly,
                        .traits =
                            instanceProvider->traitsFor(SemanticType::Void)},
               .unsafeOperation = model.unsafeOperation(*resolved->pattern),
               .operands = std::move(arguments),
               .parameterTypes = element.call.parameterTypes,
               .neverReturns = element.call.neverReturns,
               .tracksCaller = element.call.tracksCaller,
               .definedFailure = {.propagation =
                                      FailurePropagationKind::DirectCall},
               .dispatch = CallDispatch::Static,
               .dispatchOwner = element.call.dispatchOwner,
               .callPlan = HirCallPlan{.arguments = *plan},
               .functionTarget = functionTarget});
          output.program.sourceValueIds[resolved->pattern].push_back(call);
          value.packFoldElements.push_back(
              {.elementType = element.elementType,
               .functionTarget = functionTarget,
               .parameterTypes = element.call.parameterTypes,
               .call = call});
          // The prefix and pack remain the source descriptor; the suffix is
          // the ordered executable expansion. Ordinary operand traversal
          // assigns all calls and their inputs this fold's full expression.
          value.operands.push_back(call);
        }
      }
    }
    if (const ResolvedConstructionInfo *construction =
            model.findConstruction(*raw)) {
      value.designatedConstruction = !construction->designatedArguments.empty();
      const bool inPlaceStorageConstruction =
          (value.intrinsic == IntrinsicKind::ObjectConstruct ||
           value.intrinsic == IntrinsicKind::ObjectConstructOwned) ||
          value.intrinsic == IntrinsicKind::OptionalStorageConstruct;
      if (!inPlaceStorageConstruction) {
        value.parameterTypes = construction->parameterTypes;
      }
      value.borrowOrigin = construction->borrowOrigin;
      value.borrowArgument = construction->borrowArgument;
      value.borrowArguments = construction->borrowArguments;
      value.borrowFields = construction->borrowFields;
      value.dependentTextPublication = construction->dependentTextPublication;
      value.borrowAccess = construction->borrowAccess;
      if (value.intrinsic == IntrinsicKind::ObjectConstructOwned) {
        value.borrowOrigin = BorrowOriginKind::None;
        value.borrowArgument = 0;
        value.borrowArguments.clear();
        value.borrowFields.clear();
        value.dependentTextPublication = false;
        value.borrowAccess = AccessMode::ReadOnly;
      }
      value.constructorKind = construction->kind;
      std::optional<SourceSpan> site;
      if (const auto *call = exprAs<Call>(raw)) {
        site = callInstantiationSite(*call);
      } else if (const auto *initializer = exprAs<DirectInitializer>(raw)) {
        site = tokenSpan(initializer->brace());
      }
      const HirConstructorInstanceId target =
          enqueueConstructor(*construction, std::move(site));
      if (target != 0) {
        value.constructorTarget = target;
        if (!construction->defaultArguments.empty() &&
            target <= output.program.constructors.size()) {
          const HirConstructorInstance &targetInstance =
              output.program.constructors[target - 1];
          std::vector<SemanticType> targetClassArguments;
          std::vector<CompileTimeValue> targetClassValueArguments;
          if (targetInstance.owner != 0 &&
              targetInstance.owner <= output.program.classes.size()) {
            const HirClassInstance &owner =
                output.program.classes[targetInstance.owner - 1];
            targetClassArguments = owner.typeArguments;
            targetClassValueArguments = owner.valueArguments;
          }
          const SemanticModel &defaultModel = constructorDefaults(target);
          for (const Expr *defaultArgument : construction->defaultArguments) {
            if (const std::optional<HirValueId> lowered = lowerDefaultArgument(
                    defaultArgument, defaultModel, targetClassArguments,
                    targetClassValueArguments, body, sourceLocationAt(*raw))) {
              value.operands.push_back(*lowered);
              value.defaultArguments.push_back(*lowered);
            }
          }
        }
      }
      // A generated default with no selected schedule is still a concrete
      // construction, never an ordinary call with a missing target. Preserve
      // the semantic selection in the existing construction vocabulary.
      if (construction->generatedDefault &&
          construction->kind == ConstructorKind::Ordinary &&
          value.intrinsic == IntrinsicKind::None &&
          value.info.type.kind == SemanticType::Class &&
          !value.constructorTarget) {
        value.kind = kind = HirValueKind::DirectInitializer;
      }
      if (value.intrinsic == IntrinsicKind::AllocateUniqueOwner &&
          construction->kind == ConstructorKind::Move &&
          !value.constructorTarget &&
          construction->constructedType.kind == SemanticType::Class &&
          value.parameterTypes.size() == 1) {
        // A generated move has no callable reference formal. Its selected
        // operation consumes one same-type value into allocated storage;
        // preserve that transfer role when the source pack expands in MIR.
        value.parameterTypes = {construction->constructedType};
      }
    }
    recordStoredReferenceAccess(value, model);
    if (const ResolvedOperatorInfo *resolved = resolvedValueOperator;
        resolved != nullptr && resolved->function != 0) {
      if (resolved->operandArguments) {
        // Both operands of a primitive adapter use ordinary ordered call
        // staging, including call-scoped readonly temporary borrows.
        value.kind = kind = HirValueKind::Call;
        if (auto arguments = orderedArguments(
                value.operands, resolved->parameterTypes, body,
                value.operands.size(), resolved->ephemeralBorrowArguments)) {
          value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                       .arguments = std::move(*arguments)};
        } else {
          lifecycleValid = false;
        }
      }
      value.parameterTypes = resolved->parameterTypes;
      value.dispatch = resolved->dispatch;
      value.dispatchOwner = resolved->dispatchOwner;
      value.callableBoundary = resolved->boundary;
      if (resolved->kind == OverloadedOperator::Call ||
          resolved->receiverMode == CallReceiverMode::Consuming) {
        value.callableInvocation = resolved->capability;
      }
      value.borrowOrigin = resolved->borrowOrigin;
      value.borrowArgument = resolved->borrowArgument;
      value.borrowAccess = resolved->borrowAccess;
      value.borrowArguments = resolved->borrowArguments;
      value.borrowFields = resolved->borrowFields;
      if ((resolved->kind == OverloadedOperator::Call ||
           isAssignmentOperator(resolved->kind)) &&
          !value.operands.empty()) {
        value.receiver = value.operands.front();
      }
      if (const FunctionInfo *target =
              baseModel->findFunction(resolved->function)) {
        SemanticType receiverType = resolved->dispatchOwner;
        if (const ExprPtr *converted =
                explicitConversionReceiver(*raw, *resolved)) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            receiverType = model.typeOf(**converted);
          }
        } else if (const auto *binary = exprAs<Binary>(raw)) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            receiverType = model.typeOf(*binary->left());
          }
        } else if (const auto *get = exprAs<Get>(raw)) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            receiverType = model.typeOf(*get->object());
          }
        } else if (const auto *index = exprAs<Index>(raw)) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            receiverType = model.typeOf(*index->object());
          }
        } else if (const auto *call = exprAs<Call>(raw)) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            receiverType = model.typeOf(*call->callee());
          }
        } else if (const auto *unary = exprAs<Unary>(raw)) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            receiverType = model.typeOf(*unary->right());
          }
        } else if (exprAs<Assign>(raw) != nullptr) {
          if (receiverType.kind != SemanticType::Class ||
              receiverType.classId != target->ownerClass) {
            const SymbolRecord *receiverSymbol =
                model.database().findSymbol(value.symbol);
            receiverType = receiverSymbol == nullptr ? SemanticType::Unknown
                                                     : receiverSymbol->type;
          }
        }
        const std::vector<SemanticType> ownerArguments =
            resolved->operandArguments ? std::vector<SemanticType>{}
            : receiverType.kind == SemanticType::Class
                ? receiverType.arguments.items()
                : classArguments;
        const std::vector<CompileTimeValue> ownerValueArguments =
            resolved->operandArguments ? std::vector<CompileTimeValue>{}
            : receiverType.kind == SemanticType::Class
                ? receiverType.valueArguments
                : classValueArguments;
        value.functionTarget = enqueueFunction(
            *target, ownerArguments, ownerValueArguments,
            resolved->typeArguments, {}, resolved->returnType,
            resolved->parameterTypes, operatorInstantiationSite(raw));
      }
    }
    // The conversion applied to this value is a further call; its dispatch
    // and borrow facts belong to that call, not to the converted value.
    contextualConversionTarget = contextualConversionInstance(
        *raw, model, classArguments, classValueArguments);
    // A function target is this instance's exact selection. A generic
    // callable call inherits its deferred record from the primary analysis,
    // but once the instance selects operator() or a function item, that
    // signature's argument conversions are planned like any ordinary call.
    if (const auto *call = exprAs<Call>(raw);
        call != nullptr && kind == HirValueKind::Call &&
        value.intrinsic == IntrinsicKind::None && !value.constructorTarget &&
        value.functionTarget &&
        (model.findOperator(*call) == nullptr ||
         model.findOperator(*call)->kind == OverloadedOperator::Call) &&
        model.findLambdaCall(*call) == nullptr &&
        value.parameterTypes.size() >=
            resolvedCallArgumentCount(*call, model.findCall(*call)) &&
        value.parameterTypes.size() <= value.operands.size()) {
      const std::size_t argumentCount = value.parameterTypes.size();
      const bool exactOperands = argumentCount <= value.operands.size();
      std::vector<HirValueId> arguments;
      if (exactOperands) {
        arguments.assign(value.operands.end() -
                             static_cast<std::ptrdiff_t>(argumentCount),
                         value.operands.end());
      }
      const ResolvedCallInfo *resolved = model.findCall(*call);
      // A selected operator() records its call-scoped temporary arguments on
      // the operator resolution, as every overloaded operator does.
      const ResolvedOperatorInfo *selectedOperator = model.findOperator(*call);
      const std::span<const std::size_t> ephemeralBorrowArguments =
          selectedOperator != nullptr
              ? std::span<const std::size_t>{selectedOperator
                                                 ->ephemeralBorrowArguments}
          : resolved == nullptr ? std::span<const std::size_t>{}
                                : std::span<const std::size_t>{
                                      resolved->ephemeralBorrowArguments};
      const std::optional<std::vector<HirCallArgument>> plannedArguments =
          exactOperands
              ? orderedArguments(arguments, value.parameterTypes, body,
                                 resolvedCallArgumentCount(*call, resolved),
                                 ephemeralBorrowArguments)
              : std::nullopt;
      const ResolvedOperatorInfo *resolvedOperator = model.findOperator(*call);
      const FunctionInfo *resolvedTarget =
          resolved == nullptr || resolved->function == 0
              ? nullptr
              : baseModel->findFunction(resolved->function);
      std::optional<HirValueId> callReceiver;
      ReceiverMutability receiverMutability = ReceiverMutability::ReadOnly;
      CallReceiverMode receiverMode = CallReceiverMode::None;
      bool supportedReceiver = true;
      if (resolvedTarget != nullptr && resolved != nullptr &&
          resolved->declaration != nullptr &&
          resolved->receiverMode == CallReceiverMode::Consuming) {
        value.callableInvocation = callableInvocationCapability(
            resolved->declaration->receiverMutability());
      }
      if (resolvedOperator != nullptr) {
        callReceiver = value.receiver;
        receiverMutability = resolvedOperator->receiverMutability;
        receiverMode = resolvedOperator->receiverMode;
        supportedReceiver = callReceiver.has_value() &&
                            body.findValue(*callReceiver) != nullptr;
      } else if (resolved != nullptr && resolved->declaration != nullptr &&
                 resolvedTarget != nullptr && resolvedTarget->ownerClass != 0 &&
                 !resolved->declaration->isStatic()) {
        const HirValue *callee = value.operands.empty()
                                     ? nullptr
                                     : body.findValue(value.operands.front());
        if (callee != nullptr && callee->kind == HirValueKind::MemberAccess &&
            !callee->operands.empty()) {
          callReceiver =
              callee->unsafeOperation == UnsafeOperationKind::RawMember
                  ? callee->id
                  : callee->operands.front();
        } else {
          callReceiver = value.receiver;
        }
        supportedReceiver = supportedReceiver && callReceiver.has_value() &&
                            body.findValue(*callReceiver) != nullptr;
        receiverMutability = resolved->declaration->receiverMutability();
        receiverMode = resolved->receiverMode;
      }
      if (plannedArguments && supportedReceiver) {
        HirCallPlan plan;
        if (callReceiver) {
          plan.receiver = orderedReceiver(
              *callReceiver, receiverMutability,
              receiverModeOf(value, *callReceiver, receiverMode, body), body);
          if (!plan.receiver) {
            supportedReceiver = false;
          }
        }
        if (supportedReceiver) {
          plan.arguments = *plannedArguments;
          value.callPlan = std::move(plan);
        }
      }
    }
    if (value.nativeCalleeType && !value.operands.empty()) {
      value.receiver = value.operands.front();
      const std::vector<HirValueId> arguments(value.operands.begin() + 1,
                                              value.operands.end());
      const bool expandsPack =
          std::any_of(arguments.begin(), arguments.end(), [&](HirValueId id) {
            const HirValue *argument = body.findValue(id);
            return argument && argument->kind == HirValueKind::PackExpansion;
          });
      if (expandsPack) {
        // MIR's shared pack schedule stages this value receiver before
        // expanding the concrete trailing argument pack.
      } else if (auto planned = orderedArguments(
                     arguments, value.parameterTypes, body, arguments.size())) {
        value.callPlan = HirCallPlan{
            .receiver = HirCallReceiver{.value = *value.receiver,
                                        .kind = HirCallInputKind::Value,
                                        .type = *value.nativeCalleeType},
            .arguments = std::move(*planned)};
      } else {
        lifecycleValid = false;
      }
    }
    // A fixed-arity lambda invocation is an ordinary ordered call. Its closure
    // is the explicit receiver, and the lambda's selected signature plans
    // each argument, so a derived class object for a base-reference
    // parameter is the same staged borrow as in a direct function call. A
    // closure place is read-borrowed, an explicitly moved environment with
    // capture cleanup is a MoveValue stage, and a retained field is consumed
    // exactly once. A final pack expansion keeps MIR's shared pack schedule.
    if (value.lambdaTarget && value.receiver && !value.callPlan &&
        value.operands.size() == value.parameterTypes.size() + 1) {
      const HirValue *receiver = body.findValue(*value.receiver);
      const std::vector<HirValueId> arguments(value.operands.begin() + 1,
                                              value.operands.end());
      const bool expandsPack =
          std::any_of(arguments.begin(), arguments.end(), [&](HirValueId id) {
            const HirValue *argument = body.findValue(id);
            return argument && argument->kind == HirValueKind::PackExpansion;
          });
      if (receiver != nullptr && !expandsPack) {
        const auto planned = orderedArguments(arguments, value.parameterTypes,
                                              body, arguments.size());
        const auto receiverPlan = orderedReceiver(
            *value.receiver,
            value.callableInvocation == CallableInvocationCapability::Mutable
                ? ReceiverMutability::Mutable
                : ReceiverMutability::ReadOnly,
            receiver->retainedReceiverProjection ? CallReceiverMode::Consuming
            : receiver->info.category == ValueCategory::Place
                ? value.callableInvocation ==
                          CallableInvocationCapability::Mutable
                      ? CallReceiverMode::MutablePlace
                      : CallReceiverMode::ReadOnlyPlace
                : CallReceiverMode::Value,
            body);
        if (planned && receiverPlan) {
          value.callPlan =
              HirCallPlan{.receiver = receiverPlan, .arguments = *planned};
        }
      }
    }
    if (value.kind == HirValueKind::PayloadConstruction) {
      const auto *call = exprAs<Call>(raw);
      const auto *payload =
          call ? model.findPayloadConstruction(*call) : nullptr;
      // A published dynamic text payload (L-OWN-02) is borrowed state of this
      // call, so it takes the same ordered input protection.
      if (payload && (payload->dependentTextPublication ||
                      std::any_of(payload->parameterTypes.begin(),
                                  payload->parameterTypes.end(),
                                  [&](const SemanticType &field) {
                                    return field.kind ==
                                               SemanticType::Reference ||
                                           instanceProvider->traitsFor(field)
                                               .containsBorrowedState;
                                  }))) {
        // Borrowed aggregate fields require ordinary ordered argument
        // protection across later field evaluation. The sealed variant owns
        // this signature; neither a backend nor an aggregate spelling may
        // rediscover it. Dependency-free variants keep their value transport.
        value.parameterTypes = payload->parameterTypes;
        if (auto planned =
                orderedArguments(value.operands, value.parameterTypes, body))
          value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                       .arguments = std::move(*planned)};
        else
          lifecycleValid = false;
      }
      // A published text payload's owner is this call's fact (L-OWN-02),
      // as a constructor call's published text field is.
      if (payload && payload->dependentTextPublication &&
          !payload->borrowFields.empty()) {
        value.borrowOrigin = BorrowOriginKind::Argument;
        value.borrowArgument = payload->borrowFields.front().parameter;
        value.borrowAccess = AccessMode::ReadOnly;
        value.borrowFields = payload->borrowFields;
        value.dependentTextPublication = true;
      }
    }
    if ((value.intrinsic == IntrinsicKind::TextViewFromAddress ||
         value.intrinsic == IntrinsicKind::CStringFromAddress) &&
        !value.parameterTypes.empty() &&
        value.operands.size() >= value.parameterTypes.size()) {
      // A raw text carrier assertion has ordinary ordered scalar/reference
      // inputs. Keep the checked witness in the same exact schedule as its
      // address and count instead of inventing backend-only origin recovery.
      const std::vector<HirValueId> arguments(
          value.operands.end() -
              static_cast<std::ptrdiff_t>(value.parameterTypes.size()),
          value.operands.end());
      if (auto planned =
              orderedArguments(arguments, value.parameterTypes, body))
        value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                     .arguments = std::move(*planned)};
      else
        lifecycleValid = false;
    }
    if ((value.intrinsic == IntrinsicKind::ObjectConstruct ||
         value.intrinsic == IntrinsicKind::ObjectConstructOwned) &&
        ((value.constructorTarget &&
          value.constructorKind == ConstructorKind::Ordinary) ||
         (!value.constructorTarget &&
          (value.constructorKind == ConstructorKind::Copy ||
           value.constructorKind == ConstructorKind::Move))) &&
        !value.parameterTypes.empty() &&
        value.operands.size() >= value.parameterTypes.size()) {
      // Intrinsics need not retain a callable-expression operand. Select the
      // exact signature-sized argument suffix, including storage-only calls.
      // Generated copy/move transport needs the same staged ownership as a
      // concrete pack: a native temporary must not own failure cleanup.
      const std::vector<HirValueId> arguments(
          value.operands.end() -
              static_cast<std::ptrdiff_t>(value.parameterTypes.size()),
          value.operands.end());
      std::vector<SemanticType> roles = value.parameterTypes;
      if (auto planned = orderedArguments(arguments, roles, body)) {
        // Storage is a capability-place input, not a source reference formal.
        planned->front().parameterType = value.parameterTypes.front();
        value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                     .arguments = std::move(*planned)};
      }
    }
    if (model.findConstruction(*raw) != nullptr && value.constructorTarget &&
        value.constructorKind == ConstructorKind::Ordinary &&
        (value.intrinsic == IntrinsicKind::None ||
         value.intrinsic == IntrinsicKind::AllocateUniqueOwner) &&
        !value.parameterTypes.empty() &&
        value.parameterTypes.size() <= value.operands.size()) {
      // Allocation selects the same concrete constructor as direct syntax.
      // In particular, an empty forwarded pack can leave only expanded
      // defaults: those still need ordinary parameter staging before storage
      // allocation. Nonempty packs retain their shared MIR expansion route.
      std::vector<HirValueId> arguments(
          value.operands.end() -
              static_cast<std::ptrdiff_t>(value.parameterTypes.size()),
          value.operands.end());
      const std::size_t explicitArgumentCount =
          value.intrinsic == IntrinsicKind::AllocateUniqueOwner
              ? value.parameterTypes.size() -
                    model.findConstruction(*raw)->defaultArguments.size()
          : exprAs<Call>(raw) != nullptr ? exprAs<Call>(raw)->arguments().size()
          : exprAs<DirectInitializer>(raw) != nullptr &&
                  exprAs<DirectInitializer>(raw)->designators().empty()
              ? exprAs<DirectInitializer>(raw)->arguments().size()
              : value.parameterTypes.size();
      if (std::optional<std::vector<HirCallArgument>> plannedArguments =
              orderedConstructorArguments(
                  value, arguments, value.parameterTypes, body,
                  explicitArgumentCount,
                  model.findConstruction(*raw)->ephemeralBorrowArguments)) {
        value.callPlan = HirCallPlan{.receiver = std::nullopt,
                                     .arguments = std::move(*plannedArguments)};
        if (value.designatedConstruction) {
          const auto *init = exprAs<DirectInitializer>(raw);
          if (init == nullptr)
            lifecycleValid = false;
          else
            value.callPlan->designatedOrder =
                model.findConstruction(*raw)->designatedEvaluationOrder(*init);
        }
      } else if (value.designatedConstruction) {
        lifecycleValid = false;
      }
    }
    if (!value.callPlan && value.functionTarget && !value.operands.empty()) {
      const ResolvedOperatorInfo *resolved = model.findOperator(*raw);
      // A conversion is a receiver-only call, planned as the contextual
      // conversion of a condition or declaration is.
      const bool explicitConversion =
          resolved != nullptr &&
          explicitConversionReceiver(*raw, *resolved) != nullptr;
      const bool freshReceiver =
          resolved != nullptr &&
          (resolved->receiverMode == CallReceiverMode::FreshTemporaryRead ||
           resolved->receiverMode == CallReceiverMode::FreshTemporaryMutable ||
           (resolved->receiverMode == CallReceiverMode::Consuming &&
            resolved->kind != OverloadedOperator::Call));
      const HirValue *receiver = body.findValue(value.operands.front());
      const CallReceiverMode receiverMode =
          resolved != nullptr ? receiverModeOf(value, value.operands.front(),
                                               resolved->receiverMode, body)
                              : CallReceiverMode::None;
      const bool borrowsTemporary =
          resolved != nullptr && receiverMode != resolved->receiverMode;
      const bool borrowedValueReceiver =
          resolved != nullptr &&
          resolved->receiverMode == CallReceiverMode::Value &&
          resolved->receiverMutability == ReceiverMutability::ReadOnly &&
          receiver != nullptr &&
          receiver->info.category == ValueCategory::Value &&
          receiver->info.type.kind == SemanticType::Class &&
          receiver->info.traits.containsBorrowedState;
      const bool temporaryArguments =
          resolved != nullptr && !resolved->ephemeralBorrowArguments.empty();
      // A chained mutable shift reborrows its left operand exactly as a
      // mutable method call would. Stage the receiver before the RHS.
      const bool mutableShift =
          resolved &&
          resolved->receiverMutability == ReceiverMutability::Mutable &&
          (resolved->kind == OverloadedOperator::ShiftLeft ||
           resolved->kind == OverloadedOperator::ShiftRight);
      if ((freshReceiver || borrowsTemporary || borrowedValueReceiver ||
           explicitConversion || temporaryArguments || mutableShift) &&
          value.operands.size() >= value.parameterTypes.size() + 1) {
        const HirValueId receiverValue = value.operands.front();
        std::vector<HirValueId> arguments(
            value.operands.end() -
                static_cast<std::ptrdiff_t>(value.parameterTypes.size()),
            value.operands.end());
        const std::optional<HirCallReceiver> plannedReceiver = orderedReceiver(
            receiverValue, resolved->receiverMutability, receiverMode, body);
        const std::optional<std::vector<HirCallArgument>> plannedArguments =
            orderedArguments(arguments, value.parameterTypes, body,
                             std::numeric_limits<std::size_t>::max(),
                             resolved->ephemeralBorrowArguments);
        if (plannedReceiver && plannedArguments) {
          value.receiver = receiverValue;
          value.callPlan = HirCallPlan{.receiver = *plannedReceiver,
                                       .arguments = *plannedArguments};
        } else {
          lifecycleValid = false;
        }
      }
    }
    // The source may produce multiple values (operator-> followed by a
    // projection). Convert its final value, never the intermediate receiver.
    const auto applyConversion = [&](HirValueId id) {
      if (contextualConversionTarget) {
        if (const auto *conversion = model.findContextualConversion(*raw)) {
          return appendContextualConversion(
              *raw, *conversion, *contextualConversionTarget, id, body);
        }
      }
      return id;
    };

    if (((value.kind == HirValueKind::MemberAccess &&
          value.operation == TokenKind::ARROW) ||
         value.kind == HirValueKind::MemberSet) &&
        value.functionTarget && !value.operands.empty()) {
      if (const ResolvedOperatorInfo *resolved = resolvedValueOperator;
          resolved != nullptr && resolved->kind == OverloadedOperator::Arrow) {
        const HirValueId field =
            splitOverloadedArrowProjection(std::move(value), *resolved, body);
        return applyConversion(field);
      }
    }

    if (recordWrittenUses &&
        (value.kind == HirValueKind::FunctionItem || value.functionTarget ||
         value.sourceLocation || !value.defaultArguments.empty())) {
      const auto *call = exprAs<Call>(raw);
      const auto *use = call ? call->callee().get() : raw;
      const Token *name = nullptr;
      if (const auto *variable = exprAs<Variable>(use))
        name = &variable->name();
      else if (const auto *qualified = exprAs<QualifiedName>(use))
        name = &qualified->name().last();
      else if (const auto *member = exprAs<Get>(use))
        name = &member->name();
      if (name && !name->generated && !name->expansion &&
          (call || value.kind == HirValueKind::FunctionItem)) {
        HirWrittenUse written{name->lexeme, name->source, name->position};
        if (call) {
          const auto &paren =
              call->leftParen() ? *call->leftParen() : call->paren();
          if (!paren.generated && !paren.expansion &&
              paren.source.text() == name->source.text()) {
            written.callPosition = paren.position;
            written.callLine = paren.line;
          }
        }
        value.writtenUse = std::move(written);
      }
    }
    const HirValueId id = value.id;
    body.values.push_back(std::move(value));
    output.program.sourceValueIds[raw].push_back(id);
    return applyConversion(id);
  }

  TargetInfo target;
  std::size_t errorLimit = 0;
  bool reachablePrefixRequested = false;
  // Top-level declaration range of the entry unit when lowering is scoped to
  // it; see `HirLoweringScope`.
  std::optional<std::pair<std::size_t, std::size_t>> entryDeclarations;
  // Declaration ranges lowered completely after a reachable prefix; see
  // `HirLoweringScope`.
  std::optional<std::vector<std::pair<std::size_t, std::size_t>>>
      completeDeclarations;
  // Declaration ranges lowered before the rest, and the instance counts
  // they reach; see `HirLoweringScope::borrowCheckedDeclarations`.
  std::optional<std::vector<std::pair<std::size_t, std::size_t>>>
      borrowCheckedDeclarations;
  std::optional<InstanceCounts> borrowCheckedCounts;
  // Library-only instance bodies are analysed but not lowered; see
  // `HirLoweringScope::omitLibraryOnlyBodies`.
  HirExpressionCache *expressionCache = nullptr;
  LoweringReuse *reuse = nullptr;
  const SourceGraph *packageGraph;
  std::unordered_set<SourceUnitId> verifiedUnits;
  const std::unordered_set<const FunctionDecl *> *packageSources;
  const std::set<std::pair<std::string, std::size_t>> *packageSourcePlaces;
  bool packageConstructors = false;
  bool constantSignatures = false;
  // While `inspected` is made.
  bool inspectsEveryBody = false;
  bool inspectsApart = false;
  std::function<void()> beforeInspected;
  std::function<bool(const Diagnostic &)> overlook;
  bool recordWrittenUses = false;
  bool executableRootsOnly = false;
  bool recordDemands = false;
  // What an instance's signature or a class's arguments name is being found,
  // not demanded.
  bool walksArguments = false;
  std::size_t demandRowLimit = HirDemandTrace::maxRows;
  HirDemandTrace::Phase demandPhase = HirDemandTrace::Phase::Executable;
  std::optional<DemandNode> demandParent;
  static constexpr std::size_t minimumDemandMergeSize = 65536;
  std::size_t demandMergeSize = minimumDemandMergeSize;
  std::map<std::tuple<std::string, std::size_t, std::size_t>, std::size_t>
      demandRoots;
  bool incompleteDemands = false;
  std::unique_ptr<PackageInstanceKeys> packageKeys;
  std::optional<std::map<std::string, SymbolId>> packageRoots;
  std::optional<ApplicationStorageNames> applicationNames;
  // The instances that an edit asks for and that are not lowered yet.
  struct RequestedInstances {
    RequestedInstances(std::shared_ptr<const ApplicationInstanceRequests> table,
                       DeclarationNames names)
        : table(std::move(table)), names(std::move(names)) {}
    std::shared_ptr<const ApplicationInstanceRequests> table;
    DeclarationNames names;
    std::vector<const ApplicationInstanceRequests::Row *> rows;
    ClosureTypes closures;
    // How many lambdas of the program `closures` knows.
    std::size_t lambdas = 0;
  };
  std::optional<RequestedInstances> requested;
  ApplicationStatics applicationStatics;
  bool omitLibraryOnlyBodies = false;
  std::unordered_set<SourceUnitId> trustedUnits;
  std::unordered_set<std::string> trustedSources;
  SemanticInstanceProvider *instanceProvider = nullptr;
  const SemanticModel *baseModel = nullptr;
  HirLoweringResult output;
  HirValueId nextValueId = 1;
  HirValueId activeResultRegion = 0;
  HirBindingId nextBindingId = 1;
  HirStatementId nextStatementId = 1;
  // The if, switch or range for whose header init statement was just lowered
  // into its enclosing block; its next lowering produces the statement itself.
  const Stmt *initializedHeader = nullptr;
  std::size_t placeSnapshotId = 0;
  std::size_t nextPlaceBodyId = 1;
  bool lifecycleValid = true;
  const FunctionDecl *editedDeclaration = nullptr;
  const BlockStmt *replacementBody = nullptr;
  bool constantClosure = false;
  bool asksTypeIdentity = false;
  bool proceduralClosure = false;
  std::size_t discoveryDepth = 0;
  std::optional<SourceSpan> discoverySite;
  // Diagnostic provenance only; this does not participate in instance identity,
  // discovery limits, overload selection, or executable HIR/MIR semantics.
  RequestOrigin discoveryOrigin;
  bool discoveryLimitReached = false;
  std::size_t discoveredGenericInstances = 0;
  std::vector<InstanceDiscovery> classDiscoveryDepths;
  std::vector<InstanceDiscovery> functionDiscoveryDepths;
  std::vector<InstanceDiscovery> constructorDiscoveryDepths;
  std::vector<InstanceDiscovery> destructorDiscoveryDepths;
  bool stagingOuterExpression = false;
  const Expr *constantExpression = nullptr;
  FunctionId constantExpressionFunction = 0;
  std::vector<FunctionId> constantFunctions;
  std::vector<ConstructorId> constantConstructors;
  // Signature-only instances of callees outside the completed constant
  // closure; see enqueueFunction.
  std::vector<HirFunctionInstanceId> constantUnavailableFunctions;
  std::unordered_map<HirConstructorInstanceId, const ConstructorDecl *>
      constantUnavailableConstructors;
  std::size_t processedClasses = 0;
  HirInstanceIndex instanceIndex;
  std::size_t processedFunctions = 0;
  std::size_t scannedVirtualContractFunctions = 0;
  std::size_t processedConstructors = 0;
  std::size_t processedDestructors = 0;
  SemanticType currentReceiverType = SemanticType::Unknown;
  AccessMode currentReceiverAccess = AccessMode::ReadOnly;
  std::string currentSourceFunctionName;
  // Lambdas by written identity, each with the types lowered for it: in the
  // body being lowered, and in the whole program.
  using LambdaTargets =
      std::unordered_map<LambdaId,
                         std::vector<std::pair<SemanticType, HirLambdaId>>>;
  LambdaTargets lambdaTargets;
  LambdaTargets programLambdaTargets;
  std::unordered_map<const VariableDecl *, LoweredProgramStorage>
      loweredProgramStorage;
  std::unordered_map<HirFunctionInstanceId,
                     std::unique_ptr<SemanticInstanceAnalysis>>
      functionAnalyses;
  // Function instances whose concrete reanalysis reported an error.
  std::unordered_set<HirFunctionInstanceId> failedFunctionAnalyses;
  std::unordered_map<HirConstructorInstanceId,
                     std::unique_ptr<SemanticInstanceAnalysis>>
      constructorAnalyses;
  // Those of which only the default arguments were needed.
  std::unordered_map<std::size_t, std::unique_ptr<SemanticInstanceAnalysis>>
      functionDefaultAnalyses, constructorDefaultAnalyses;
  std::unordered_set<const Stmt *> retainedSourceStatements;
  // Each with the number of conditions around it.
  std::unordered_map<const Expr *, std::size_t> activeDefaultArguments;
  std::size_t conditionalOperands = 0;
  std::optional<SourceLocationLiteral> activeDefaultSourceLocation;
  // The initializer whose own value is being lowered beneath its contextual
  // construction.
  const Expr *contextualConstructionInner = nullptr;
  std::unordered_set<HirValueId> collectionResults;
};

HirLowerer::HirLowerer(TargetInfo target, HirLoweringScope scope)
    : impl(std::make_unique<Impl>(std::move(target), scope)) {}

HirLowerer::~HirLowerer() = default;
HirLowerer::HirLowerer(HirLowerer &&) noexcept = default;
HirLowerer &HirLowerer::operator=(HirLowerer &&) noexcept = default;

HirLoweringResult
HirLowerer::lower(const Program &source, const SemanticModel &semantics,
                  SemanticInstanceProvider &instanceProvider) {
  return impl->lower(source, semantics, instanceProvider);
}

HirLoweringResult
HirLowerer::lowerEditedFunction(const SemanticModel &model,
                                SemanticInstanceProvider &provider,
                                FunctionId root, const BlockStmt &changed) {
  return impl->lowerEditedFunction(model, provider, root, changed);
}

HirLoweringResult HirLowerer::lowerConstantFunction(
    const SemanticModel &semantics, SemanticInstanceProvider &instanceProvider,
    FunctionId root, const std::vector<FunctionId> &completedFunctions,
    const GenericSubstitution &substitution,
    const std::vector<ConstructorId> &completedConstructors,
    const Expr *expressionRoot, std::span<const SymbolId> storageDependencies,
    const SourceGraph *producerGraph) {
  return impl->lowerConstantFunction(semantics, instanceProvider, root,
                                     completedFunctions, substitution,
                                     completedConstructors, expressionRoot,
                                     storageDependencies, producerGraph);
}

HirLoweringResult HirLowerer::lowerConstantConstructor(
    const SemanticModel &semantics, SemanticInstanceProvider &instanceProvider,
    const ResolvedConstructionInfo &root,
    const std::vector<FunctionId> &completedFunctions,
    const std::vector<ConstructorId> &completedConstructors,
    std::span<const SymbolId> storageDependencies) {
  return impl->lowerConstantConstructor(
      semantics, instanceProvider, root, completedFunctions,
      completedConstructors, storageDependencies);
}

} // namespace lang
