// Stable demand graphs retain signature demands and separate diagnostic roots.
#include "gti/application_functions.h"
#include "gti/frontend.h"
#include "gti/instance_identities.h"
#include "gti/semantic_analyzer.h"
#include "unit_test.h"

#include <iostream>
#include <string>
#include <string_view>

GTI_UNIT_TEST(hir_demand_trace) {
  using namespace lang;
  using Kind = HirDemandTrace::Kind;
  using Phase = HirDemandTrace::Phase;

  FrontendOptions options;
  options.stopAfter = FrontendPhase::Parsing;
  const auto source = Frontend(options).analyze("demand_trace.gti", R"gti(
struct Shared { int value; };
struct DiagnosticOnly { int value; };
enum class DiagnosticTag { Marker };
int first(Shared* a, Shared* b) { return 1; }
int second(Shared* a) { return 2; }
int diagnostic_only(DiagnosticOnly* a) { return 3; }
using Callback = () -> int;
extern "C" { void invoke_callback(Callback callback); }
int native_target() { return 7; }
int main() {
  unsafe { invoke_callback(native_target); }
  return first(nullptr, nullptr) + second(nullptr);
}
)gti");
  SemanticVisitor semantic(TargetInfo::host(), &source.sourceGraph, false,
                           nullptr, &source.sources);
  if (!source.sourceValid || !source.syntaxValid ||
      !semantic.check(source.program)) {
    std::cerr << "Demand trace fixture did not parse and type-check.\n";
    return 1;
  }

  const auto lowered =
      HirLowerer(TargetInfo::host(), {.reachablePrefix = true,
                                      .executableRootsOnly = true,
                                      .recordDemands = true})
          .lower(source.program, semantic.model(), semantic);
  if (!lowered.valid() || !lowered.demands || !lowered.demands->closed ||
      !lowered.demands->complete || !lowered.reachable) {
    std::cerr << "Demand trace fixture did not produce two closed phases.\n";
    return 1;
  }
  const auto function = [](const HirProgram &program, std::string_view name) {
    for (const auto &row : program.functionInstances())
      if (row.source && row.source->name().lexeme == name)
        return row.id;
    return HirFunctionInstanceId{0};
  };
  const auto type = [](const HirProgram &program, std::string_view name) {
    for (const auto &row : program.classInstances())
      if (row.source && row.source->name().lexeme == name)
        return row.id;
    return HirClassInstanceId{0};
  };
  const auto first = function(*lowered.reachable, "first");
  const auto second = function(*lowered.reachable, "second");
  const auto main = function(*lowered.reachable, "main");
  const auto nativeTarget = function(*lowered.reachable, "native_target");
  const auto &adapters = lowered.reachable->nativeCallbackAdapters();
  const auto shared = type(*lowered.reachable, "Shared");
  const auto diagnostic = function(lowered.program, "diagnostic_only");
  const auto diagnosticType = type(lowered.program, "DiagnosticOnly");
  if (!first || !second || !main || !nativeTarget || adapters.size() != 1 ||
      adapters.front().target != nativeTarget || !shared || !diagnostic ||
      !diagnosticType || function(*lowered.reachable, "diagnostic_only") ||
      type(*lowered.reachable, "DiagnosticOnly")) {
    std::cerr << "The reachable prefix does not match the fixture.\n";
    return 1;
  }

  const auto &trace = *lowered.demands;
  const auto count = [&](HirDemandTrace::Node from, HirDemandTrace::Node to,
                         Phase phase) {
    return std::ranges::count_if(trace.edges, [&](const auto &edge) {
      return edge.from == from && edge.to == to && edge.phase == phase;
    });
  };
  const auto fromDiagnosticRoot =
      std::ranges::any_of(trace.edges, [&](const auto &edge) {
        if (edge.from.kind != Kind::Root || edge.from.id == 0 ||
            edge.from.id > trace.roots.size())
          return false;
        const auto &root = trace.roots[edge.from.id - 1];
        return root.kind == HirDemandTrace::Root::Kind::Declaration &&
               root.source && root.phase == Phase::Diagnostic &&
               edge.phase == Phase::Diagnostic &&
               edge.to == HirDemandTrace::Node{Kind::Function, diagnostic};
      });
  const auto firstCount =
      count({Kind::Function, first}, {Kind::Class, shared}, Phase::Executable);
  const auto secondCount =
      count({Kind::Function, second}, {Kind::Class, shared}, Phase::Executable);
  // Two parameters of one type are one demand, however often lowering meets
  // it.
  if (firstCount != 1 || secondCount != 1 || !fromDiagnosticRoot ||
      count({Kind::Function, main}, {Kind::Function, nativeTarget},
            Phase::Executable) == 0 ||
      count({Kind::Function, diagnostic}, {Kind::Class, diagnosticType},
            Phase::Diagnostic) == 0) {
    std::cerr << "A signature demand or diagnostic root edge was lost.\n";
    return 1;
  }
  const auto graph =
      applicationDemandGraph(semantic.model(), lowered.program, trace);
  if (!graph || !graph->complete || !validApplicationDemandGraph(*graph) ||
      graph->edges.size() != trace.edges.size() ||
      graph->roots.size() != trace.roots.size()) {
    std::cerr << "The stable graph did not preserve the demand trace.\n";
    return 1;
  }
  const auto ids =
      persistentInstanceIdentities(semantic.model(), lowered.program);
  const auto index = [&](Kind kind, std::string_view key)
      -> std::optional<ApplicationDemandGraph::Index> {
    for (std::size_t i = 0; i < graph->nodes.size(); ++i)
      if (graph->nodes[i].kind == kind && graph->nodes[i].identity == key)
        return static_cast<ApplicationDemandGraph::Index>(graph->roots.size() +
                                                          i);
    return std::nullopt;
  };
  const auto stableFirst = index(Kind::Function, ids.functions.at(first - 1));
  const auto stableShared = index(Kind::Class, ids.classes.at(shared - 1));
  const auto stableDiagnostic =
      index(Kind::Function, ids.functions.at(diagnostic - 1));
  const auto &enums = lowered.program.enumDeclarations();
  const auto tag = std::ranges::find_if(enums, [](const auto &row) {
    return row.source && row.source->name().lexeme == "DiagnosticTag";
  });
  if (!stableFirst || !stableShared || !stableDiagnostic ||
      tag == enums.end()) {
    std::cerr << "The stable graph has no identity for a fixture instance.\n";
    return 1;
  }
  const auto stableTag = index(Kind::Enum, ids.enums.at(tag - enums.begin()));
  const auto stableCount =
      std::ranges::count_if(graph->edges, [&](const auto &edge) {
        return edge.from == *stableFirst && edge.to == *stableShared &&
               edge.phase == Phase::Executable;
      });
  const auto rootedDiagnostic = [&](auto node) {
    return std::ranges::any_of(graph->edges, [&](const auto &edge) {
      return edge.to == node && edge.from < graph->roots.size() &&
             edge.phase == Phase::Diagnostic &&
             graph->roots[edge.from].kind ==
                 HirDemandTrace::Root::Kind::Declaration &&
             graph->roots[edge.from].source.has_value();
    });
  };
  if (stableCount != firstCount || !rootedDiagnostic(*stableDiagnostic) ||
      !stableTag || !rootedDiagnostic(*stableTag)) {
    std::cerr << "Stable mapping lost an edge or a diagnostic root.\n";
    return 1;
  }

  auto badIndex = *graph;
  badIndex.edges.front().to = static_cast<ApplicationDemandGraph::Index>(
      badIndex.roots.size() + badIndex.nodes.size());
  if (validApplicationDemandGraph(badIndex)) {
    std::cerr << "The record validator accepted an out-of-range endpoint.\n";
    return 1;
  }

  auto wrongPhase = trace;
  const auto rootEdge =
      std::ranges::find_if(wrongPhase.edges, [&](const auto &edge) {
        return edge.phase == Phase::Diagnostic &&
               edge.from.kind == Kind::Root &&
               edge.to == HirDemandTrace::Node{Kind::Function, diagnostic};
      });
  if (rootEdge == wrongPhase.edges.end())
    return 1;
  rootEdge->phase = Phase::Executable;
  if (applicationDemandGraph(semantic.model(), lowered.program, wrongPhase)) {
    std::cerr
        << "Stable mapping accepted an executable diagnostic-root edge.\n";
    return 1;
  }
  // Recheck the formerly uncalled declaration as an explicitly edited
  // root. This can close the observed HIR without proving full coverage.
  auto editedGraph = source.sourceGraph;
  auto application = std::make_shared<CheckedPackageEntries>();
  application->application = true;
  application->scope = applicationScope;
  const auto &editedDeclaration =
      lowered.program.functionInstances().at(diagnostic - 1).source->name();
  application->edited.emplace(editedDeclaration.source.text(),
                              editedDeclaration.position);
  editedGraph.attachApplicationEntries(std::move(application));
  SemanticVisitor editedSemantic(TargetInfo::host(), &editedGraph, false,
                                 nullptr, &source.sources);
  if (!editedSemantic.check(source.program)) {
    std::cerr << "The partial demand fixture did not type-check.\n";
    return 1;
  }
  HirLoweringScope editedScope;
  editedScope.reachablePrefix = true;
  editedScope.completeDeclarations.emplace();
  editedScope.packageGraph = &editedGraph;
  editedScope.executableRootsOnly = true;
  editedScope.recordDemands = true;
  const auto partial =
      HirLowerer(TargetInfo::host(), std::move(editedScope))
          .lower(source.program, editedSemantic.model(), editedSemantic);
  if (!partial.valid() || !partial.demands || !partial.demands->closed ||
      partial.demands->complete) {
    std::cerr << "An edited root did not produce a closed partial trace.\n";
    return 1;
  }
  auto observed = applicationDemandGraph(editedSemantic.model(),
                                         partial.program, *partial.demands);
  if (!observed || observed->complete ||
      !std::ranges::any_of(observed->roots, [](const auto &root) {
        return root.kind == HirDemandTrace::Root::Kind::EditedDeclaration &&
               root.phase == Phase::Executable && root.source.has_value();
      })) {
    std::cerr
        << "The stable graph lost the closed partial application's root.\n";
    return 1;
  }
  const std::set<std::pair<std::string, std::size_t>> editedNames{
      {editedDeclaration.source.text(), editedDeclaration.position}};
  if (!applicationDemandClosureMatches(*graph, *observed, editedNames)) {
    std::cerr << "Identical rechecked body demands did not match.\n";
    return 1;
  }
  auto repeatedDemand = *observed;
  const auto editedNode =
      std::ranges::find_if(repeatedDemand.nodes, [&](const auto &node) {
        return node.kind == Kind::Function &&
               node.identity == ids.functions.at(diagnostic - 1);
      });
  if (editedNode == repeatedDemand.nodes.end())
    return 1;
  const auto editedIndex = static_cast<ApplicationDemandGraph::Index>(
      repeatedDemand.roots.size() +
      (editedNode - repeatedDemand.nodes.begin()));
  const auto edge =
      std::ranges::find_if(repeatedDemand.edges, [&](const auto &row) {
        return row.from == editedIndex;
      });
  if (edge == repeatedDemand.edges.end())
    return 1;
  const auto extra = *edge;
  repeatedDemand.edges.insert(edge, extra);
  if (!validApplicationDemandGraph(repeatedDemand) ||
      !applicationDemandClosureMatches(*graph, repeatedDemand, editedNames)) {
    std::cerr << "A repeated demand edge changed the inventory.\n";
    return 1;
  }
  auto unresolved = *observed;
  unresolved.nodes[editedIndex - unresolved.roots.size()].unresolvedOwner =
      true;
  if (applicationDemandClosureMatches(*graph, unresolved, editedNames)) {
    std::cerr << "An unresolved edited owner was admitted.\n";
    return 1;
  }
  observed->complete = true;
  if (validApplicationDemandGraph(*observed)) {
    std::cerr << "An edited root was accepted as a complete producer.\n";
    return 1;
  }
  return 0;
}

// A rechecked call can change while both original inventories stay equal.
GTI_UNIT_TEST(application_demand_overlay) {
  using namespace lang;
  using Graph = ApplicationDemandGraph;
  using Kind = Graph::Kind;
  using Phase = Graph::Phase;
  using Root = HirDemandTrace::Root;
  constexpr Phase exec = Phase::Executable;
  constexpr Phase diag = Phase::Diagnostic;
  const SourceSpan mainSpan{"overlay.gti", 10, 30};
  const SourceSpan diagnosticSpan{"overlay.gti", 40, 60};
  const std::set<std::pair<std::string, std::size_t>> edited{
      {"overlay.gti", 15}, {"overlay.gti", 45}};

  const Graph producer{
      .roots = {{Root::Kind::Program, {}, exec},
                {Root::Kind::ModuleStorage, {}, exec},
                {Root::Kind::Declaration, diagnosticSpan, diag}},
      .nodes = {{.kind = Kind::Function, .identity = "main"},
                {.kind = Kind::Function, .identity = "unchecked"},
                {.kind = Kind::Class,
                 .identity = "live",
                 .shape = "live-shape"},
                {.kind = Kind::Class,
                 .identity = "diagnostic",
                 .shape = "diagnostic-shape"}},
      .edges = {{0, 3, exec}, {3, 5, exec}, {2, 4, diag}, {4, 6, diag}},
      .complete = true};
  Graph observed{
      .roots = {{Root::Kind::Program, {}, exec},
                {Root::Kind::EditedDeclaration, mainSpan, exec},
                {Root::Kind::EditedDeclaration, diagnosticSpan, exec},
                {Root::Kind::ModuleStorage, {}, exec}},
      .nodes = producer.nodes,
      .edges = {{0, 4, exec},
                {1, 4, exec},
                {2, 5, exec},
                {4, 6, exec},
                {5, 7, exec}}};
  // The new call and its duplicate introduce no new class. The diagnostic
  // class is in the observed executable prefix only because of edited seeding.
  observed.nodes.push_back({.kind = Kind::Function, .identity = "new-callee"});
  observed.edges.insert(observed.edges.end(),
                        {{4, 8, exec}, {4, 8, exec}, {8, 6, exec}});
  if (!applicationDemandClosureMatches(producer, observed, edited)) {
    std::cerr << "An added rechecked call changed no class inventory.\n";
    return 1;
  }

  auto removed = observed;
  removed.nodes.erase(removed.nodes.begin() + 3);
  std::erase_if(removed.edges, [](const auto &edge) { return edge.to == 7; });
  for (auto &edge : removed.edges) {
    if (edge.from > 7)
      --edge.from;
    if (edge.to > 7)
      --edge.to;
  }
  if (!validApplicationDemandGraph(removed) ||
      applicationDemandClosureMatches(producer, removed, edited)) {
    std::cerr << "The overlay hid the last diagnostic class demand.\n";
    return 1;
  }

  auto changedPhase = observed;
  changedPhase.edges.push_back({4, 7, exec});
  if (!validApplicationDemandGraph(changedPhase) ||
      applicationDemandClosureMatches(producer, changedPhase, edited)) {
    std::cerr << "The overlay moved a diagnostic type into the executable.\n";
    return 1;
  }

  auto changedModule = observed;
  changedModule.edges.push_back({3, 7, exec});
  if (!validApplicationDemandGraph(changedModule) ||
      applicationDemandClosureMatches(producer, changedModule, edited)) {
    std::cerr << "The overlay ignored a new module-storage demand.\n";
    return 1;
  }

  auto newDiagnosticRoot = observed;
  const auto rootIndex =
      static_cast<Graph::Index>(newDiagnosticRoot.roots.size());
  newDiagnosticRoot.roots.push_back(
      {Root::Kind::Declaration, SourceSpan{"overlay.gti", 70, 90}, diag});
  for (auto &edge : newDiagnosticRoot.edges) {
    if (edge.from >= rootIndex)
      ++edge.from;
    ++edge.to;
  }
  const auto classIndex = static_cast<Graph::Index>(
      newDiagnosticRoot.roots.size() + newDiagnosticRoot.nodes.size());
  newDiagnosticRoot.nodes.push_back({.kind = Kind::Class,
                                     .identity = "new-diagnostic",
                                     .shape = "new-layout"});
  newDiagnosticRoot.edges.push_back({rootIndex, classIndex, diag});
  if (!validApplicationDemandGraph(newDiagnosticRoot) ||
      applicationDemandClosureMatches(producer, newDiagnosticRoot, edited)) {
    std::cerr << "The overlay ignored a new real diagnostic declaration.\n";
    return 1;
  }

  auto producerStorage = producer;
  const auto producerStorageIndex = static_cast<Graph::Index>(
      producerStorage.roots.size() + producerStorage.nodes.size());
  producerStorage.nodes.push_back(
      {.kind = Kind::Function, .identity = "storage-helper"});
  producerStorage.edges.insert(producerStorage.edges.begin(),
                               {1, producerStorageIndex, exec});
  auto observedStorage = observed;
  const auto observedStorageIndex = static_cast<Graph::Index>(
      observedStorage.roots.size() + observedStorage.nodes.size());
  observedStorage.nodes.push_back(
      {.kind = Kind::Function, .identity = "storage-helper"});
  observedStorage.edges.push_back({3, observedStorageIndex, exec});
  observedStorage.edges.push_back({observedStorageIndex, 7, exec});
  if (!validApplicationDemandGraph(producerStorage) ||
      !validApplicationDemandGraph(observedStorage) ||
      applicationDemandClosureMatches(producerStorage, observedStorage,
                                      edited)) {
    std::cerr << "The overlay ignored a new transitive storage demand.\n";
    return 1;
  }

  auto changedShape = observed;
  changedShape.nodes[2].shape = "other-layout";
  if (!validApplicationDemandGraph(changedShape) ||
      applicationDemandClosureMatches(producer, changedShape, edited)) {
    std::cerr << "The overlay ignored a concrete class shape change.\n";
    return 1;
  }
  return 0;
}

// An unchanged application binding may keep only an already executable
// producer subtree. A diagnostic-only helper cannot become executable behind
// a signature-only body without revisiting its class demands.
GTI_UNIT_TEST(application_demand_bound_stop) {
  using namespace lang;
  using Graph = ApplicationDemandGraph;
  using Kind = Graph::Kind;
  using Phase = Graph::Phase;
  using Root = HirDemandTrace::Root;
  constexpr Phase exec = Phase::Executable;
  constexpr Phase diag = Phase::Diagnostic;
  const SourceSpan mainSpan{"bound_stop.gti", 10, 30};
  const SourceSpan helperSpan{"bound_stop.gti", 40, 60};
  const std::set<std::pair<std::string, std::size_t>> edited{
      {"bound_stop.gti", 15}};
  const Graph producer{.roots = {{Root::Kind::Program, {}, exec},
                                 {Root::Kind::ModuleStorage, {}, exec}},
                       .nodes = {{.kind = Kind::Function, .identity = "main"},
                                 {.kind = Kind::Function, .identity = "helper"},
                                 {.kind = Kind::Class,
                                  .identity = "Names",
                                  .shape = "names-shape"}},
                       .edges = {{0, 2, exec}, {2, 3, exec}, {3, 4, exec}},
                       .complete = true};
  Graph observed{.roots = {{Root::Kind::Program, {}, exec},
                           {Root::Kind::EditedDeclaration, mainSpan, exec},
                           {Root::Kind::ModuleStorage, {}, exec}},
                 .nodes = {{.kind = Kind::Function, .identity = "main"},
                           {.kind = Kind::Function,
                            .identity = "helper",
                            .unresolvedOwner = true,
                            .boundUnchangedApplicationBody = true}},
                 .edges = {{0, 3, exec}, {1, 3, exec}, {3, 4, exec}}};
  if (!validApplicationDemandGraph(producer) ||
      !validApplicationDemandGraph(observed) ||
      !applicationDemandClosureMatches(producer, observed, edited)) {
    std::cerr << "A previously executable bound helper was not retained.\n";
    return 1;
  }
  auto unbound = observed;
  unbound.nodes[1].boundUnchangedApplicationBody = false;
  if (applicationDemandClosureMatches(producer, unbound, edited)) {
    std::cerr << "An unauthenticated omitted body was admitted.\n";
    return 1;
  }

  auto diagnosticProducer = producer;
  diagnosticProducer.roots.push_back(
      {Root::Kind::Declaration, helperSpan, diag});
  diagnosticProducer.edges = {{0, 3, exec}, {2, 4, diag}, {4, 5, diag}};
  if (!validApplicationDemandGraph(diagnosticProducer) ||
      applicationDemandClosureMatches(diagnosticProducer, observed, edited)) {
    std::cerr << "A diagnostic-only helper became executable.\n";
    return 1;
  }
  auto mixedProducer = producer;
  mixedProducer.roots.push_back({Root::Kind::Declaration, helperSpan, diag});
  mixedProducer.edges = {
      {0, 3, exec}, {3, 4, exec}, {4, 5, exec}, {2, 4, diag}, {4, 5, diag}};
  if (!validApplicationDemandGraph(mixedProducer) ||
      applicationDemandClosureMatches(mixedProducer, observed, edited)) {
    std::cerr << "A diagnostic dependency escaped an omitted helper.\n";
    return 1;
  }
  return 0;
}

// A generated default constructor belongs to its written class schedule,
// including a field initializer that demands another function.
GTI_UNIT_TEST(hir_generated_default_demand_owner) {
  using namespace lang;
  using Kind = HirDemandTrace::Kind;
  using Phase = HirDemandTrace::Phase;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Parsing;
  const auto source = Frontend(options).analyze("default_demand.gti", R"gti(
int seed() { return 7; }
struct Widget { int value = seed(); Widget() = default; };
int main() {
  Widget item{};
  return item.value;
}
)gti");
  SemanticVisitor semantic(TargetInfo::host(), &source.sourceGraph, false,
                           nullptr, &source.sources);
  if (!source.sourceValid || !source.syntaxValid ||
      !semantic.check(source.program)) {
    std::cerr << "Generated default fixture failed semantic analysis.\n";
    return 1;
  }
  const auto lowered =
      HirLowerer(TargetInfo::host(), {.reachablePrefix = true,
                                      .executableRootsOnly = true,
                                      .recordDemands = true})
          .lower(source.program, semantic.model(), semantic);
  if (!lowered.valid() || !lowered.demands || !lowered.demands->complete) {
    std::cerr << "Generated default fixture has no closed demand trace.\n";
    return 1;
  }
  const auto constructor = std::ranges::find_if(
      lowered.program.constructorInstances(), [&](const auto &row) {
        return sourceOwnedGeneratedDefaultConstructor(lowered.program, row);
      });
  const auto helper = std::ranges::find_if(
      lowered.program.functionInstances(), [](const auto &row) {
        return row.source && row.source->name().lexeme == "seed";
      });
  if (constructor == lowered.program.constructorInstances().end() ||
      helper == lowered.program.functionInstances().end()) {
    std::cerr << "The generated schedule or helper was not lowered.\n";
    return 1;
  }
  const auto &trace = *lowered.demands;
  const HirDemandTrace::Node ctor{Kind::Constructor, constructor->id};
  const auto required = [&](Kind kind, std::size_t id) {
    return std::ranges::any_of(trace.edges, [&](const auto &edge) {
      return edge.from == ctor && edge.to == HirDemandTrace::Node{kind, id} &&
             edge.phase == Phase::Executable;
    });
  };
  if (std::ranges::find(trace.unresolvedOwners, ctor) !=
          trace.unresolvedOwners.end() ||
      !required(Kind::Class, constructor->owner) ||
      !required(Kind::Function, helper->id)) {
    std::cerr << "The generated schedule lost source ownership or demands.\n";
    return 1;
  }
  const auto graph =
      applicationDemandGraph(semantic.model(), lowered.program, trace);
  if (!graph || !graph->complete || !validApplicationDemandGraph(*graph)) {
    std::cerr << "The generated schedule has no persistent demand graph.\n";
    return 1;
  }
  return 0;
}

// A later diagnostic pass does not rediscover an executable virtual contract.
GTI_UNIT_TEST(hir_virtual_contract_demand_phase) {
  using namespace lang;
  using Kind = HirDemandTrace::Kind;
  using Phase = HirDemandTrace::Phase;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Parsing;
  const auto source = Frontend(options).analyze("virtual_demand.gti", R"gti(
struct Tag { int value; };
interface Slot { int kind(Tag* tag); };
struct Plain : public Slot {
  Plain() = default;
  int kind(Tag* tag) override { return 2; }
};
struct Later : public Slot {
  Later() = default;
  int kind(Tag* tag) override { return 3; }
};
int diagnostic_only() {
  mut Later later{};
  return later.kind(nullptr);
}
int main() {
  mut Plain plain{};
  return plain.kind(nullptr);
}
)gti");
  SemanticVisitor semantic(TargetInfo::host(), &source.sourceGraph, false,
                           nullptr, &source.sources);
  if (!source.sourceValid || !source.syntaxValid ||
      !semantic.check(source.program)) {
    std::cerr << "Virtual demand fixture did not type-check.\n";
    return 1;
  }
  const auto lowered =
      HirLowerer(TargetInfo::host(), {.reachablePrefix = true,
                                      .executableRootsOnly = true,
                                      .recordDemands = true})
          .lower(source.program, semantic.model(), semantic);
  if (!lowered.valid() || !lowered.demands || !lowered.demands->closed ||
      !lowered.reachable) {
    std::cerr << "Virtual demand fixture did not close both phases.\n";
    return 1;
  }
  const auto &functions = lowered.program.functionInstances();
  const auto findOverride = [&](std::string_view name) {
    return std::ranges::find_if(functions, [&](const auto &row) {
      if (!row.overrideMethod || !row.virtualMethod || row.pureVirtual ||
          !row.owner || *row.owner > lowered.program.classInstances().size())
        return false;
      const auto *source =
          lowered.program.classInstances()[*row.owner - 1].source;
      return source && source->name().lexeme == name;
    });
  };
  const auto plain = findOverride("Plain");
  const auto later = findOverride("Later");
  if (plain == functions.end() || later == functions.end() ||
      later->id <= lowered.reachable->functionInstances().size()) {
    std::cerr << "A virtual override was lost or reached too early.\n";
    return 1;
  }
  const auto count = [&](HirFunctionInstanceId owner, Phase phase) {
    return std::ranges::count_if(lowered.demands->edges, [&](const auto &edge) {
      return edge.from == HirDemandTrace::Node{Kind::Function, owner} &&
             edge.to.kind == Kind::Function && edge.to.id > 0 &&
             edge.to.id <= functions.size() &&
             functions[edge.to.id - 1].pureVirtual && edge.phase == phase;
    });
  };
  if (count(plain->id, Phase::Executable) != 1 ||
      count(plain->id, Phase::Diagnostic) != 0 ||
      count(later->id, Phase::Executable) != 0 ||
      count(later->id, Phase::Diagnostic) != 1) {
    std::cerr << "A virtual contract was attributed to the wrong phase.\n";
    return 1;
  }
  const auto &classes = lowered.program.classInstances();
  const auto tag = std::ranges::find_if(classes, [](const auto &row) {
    return row.source && row.source->name().lexeme == "Tag";
  });
  if (tag == classes.end() ||
      std::ranges::none_of(lowered.demands->edges, [&](const auto &edge) {
        return edge.from.kind == Kind::Function && edge.from.id > 0 &&
               edge.from.id <= functions.size() &&
               functions[edge.from.id - 1].pureVirtual &&
               edge.to == HirDemandTrace::Node{Kind::Class, tag->id} &&
               edge.phase == Phase::Executable;
      })) {
    std::cerr << "The virtual signature lost its concrete type demand.\n";
    return 1;
  }
  const auto graph = applicationDemandGraph(semantic.model(), lowered.program,
                                            *lowered.demands);
  const auto ids =
      persistentInstanceIdentities(semantic.model(), lowered.program);
  if (!graph)
    return 1;
  for (const auto &row : functions) {
    if (!row.pureVirtual)
      continue;
    const auto &identity = ids.functions.at(row.id - 1);
    const auto found = std::ranges::find(
        graph->nodes, identity, &ApplicationDemandGraph::Node::identity);
    if (found == graph->nodes.end() || found->unresolvedOwner) {
      std::cerr << "A source-backed pure virtual contract was unresolved.\n";
      return 1;
    }
  }
  return 0;
}

// One signature can demand a type hundreds of times. The trace grows with
// distinct demands, so a large program keeps it, and a dropped one is reported.
GTI_UNIT_TEST(hir_demand_trace_size) {
  using namespace lang;
  FrontendOptions options;
  options.stopAfter = FrontendPhase::Parsing;
  constexpr std::size_t depth = 7, functions = 300;
  std::string type = "Leaf";
  for (std::size_t i = 0; i < depth; ++i)
    type = "Pair<" + type + ", " + type + ">";
  std::string text = "struct Leaf { int value; };\n"
                     "struct Pair<L, R> { int value; };\n"
                     "using Deep = " +
                     type + ";\n";
  for (std::size_t i = 0; i < functions; ++i)
    text += "int f" + std::to_string(i) + "(Deep* a, Deep* b) { return 1; }\n";
  text += "int main() { return f0(nullptr, nullptr); }\n";
  // Each function's two parameters alone name this many types.
  static_assert(functions * 2 * ((std::size_t{2} << depth) - 1) > 150'000);
  const auto source = Frontend(options).analyze("demand_size.gti", text);
  SemanticVisitor semantic(TargetInfo::host(), &source.sourceGraph, false,
                           nullptr, &source.sources);
  if (!source.sourceValid || !source.syntaxValid ||
      !semantic.check(source.program)) {
    std::cerr << "The large demand fixture did not type-check.\n";
    return 1;
  }
  const auto lower = [&](std::size_t limit) {
    return HirLowerer(TargetInfo::host(), {.reachablePrefix = true,
                                           .executableRootsOnly = true,
                                           .recordDemands = true,
                                           .demandRowLimit = limit})
        .lower(source.program, semantic.model(), semantic);
  };
  const auto complete = lower(50 * functions);
  if (!complete.valid() || !complete.demands || !complete.demands->complete ||
      complete.demandsTooLarge) {
    std::cerr << "Repeated signature demands dropped the trace.\n";
    return 1;
  }
  const auto graph = applicationDemandGraph(semantic.model(), complete.program,
                                            *complete.demands);
  if (!graph || !validApplicationDemandGraph(*graph)) {
    std::cerr << "The large trace has no stable graph.\n";
    return 1;
  }
  const auto limited = lower(functions);
  if (!limited.valid() || limited.demands || !limited.demandsTooLarge) {
    std::cerr << "A trace over its limit was not reported.\n";
    return 1;
  }
  return 0;
}

// An edited function may keep calling a body that no edit can change, but only
// one that was already executable, and the program must reach the same ones.
GTI_UNIT_TEST(application_demand_fixed_body) {
  using namespace lang;
  using Graph = ApplicationDemandGraph;
  using Kind = Graph::Kind;
  using Phase = Graph::Phase;
  using Root = HirDemandTrace::Root;
  constexpr Phase exec = Phase::Executable;
  constexpr Phase diag = Phase::Diagnostic;
  const std::set<std::pair<std::string, std::size_t>> edited{{"fixed.gti", 15}};
  const auto fixed = [](std::string identity) {
    return Graph::Node{.kind = Kind::Function,
                       .identity = std::move(identity),
                       .unresolvedOwner = true,
                       .fixedBody = true};
  };
  const Graph producer{
      .roots = {{Root::Kind::Program, {}, exec},
                {Root::Kind::ModuleStorage, {}, exec},
                {Root::Kind::Declaration, SourceSpan{"fixed.gti", 40, 60},
                 diag}},
      .nodes = {{.kind = Kind::Function, .identity = "main"},
                fixed("package"),
                {.kind = Kind::Class, .identity = "Shared", .shape = "shape"},
                fixed("diagnostic")},
      .edges = {{0, 3, exec}, {3, 4, exec}, {4, 5, exec}, {2, 6, diag}},
      .complete = true};
  Graph observed{
      .roots = {{Root::Kind::Program, {}, exec},
                {Root::Kind::EditedDeclaration, SourceSpan{"fixed.gti", 10, 30},
                 exec},
                {Root::Kind::ModuleStorage, {}, exec}},
      .nodes = {{.kind = Kind::Function, .identity = "main"},
                fixed("package"),
                {.kind = Kind::Class, .identity = "Shared", .shape = "shape"}},
      .edges = {{0, 3, exec}, {1, 3, exec}, {3, 4, exec}, {4, 5, exec}}};
  const auto matches = [&](const Graph &current) {
    return validApplicationDemandGraph(producer) &&
           validApplicationDemandGraph(current) &&
           applicationDemandClosureMatches(producer, current, edited);
  };
  if (!matches(observed)) {
    std::cerr << "A retained dependency body was refused.\n";
    return 1;
  }
  auto unknown = observed;
  unknown.nodes[1].identity = "other";
  auto diagnostic = observed;
  diagnostic.nodes[1].identity = "diagnostic";
  diagnostic.edges.pop_back();
  auto unexplained = observed;
  unexplained.nodes[1].fixedBody = false;
  // The type is still demanded, but by the edited function itself.
  auto removed = observed;
  removed.nodes.erase(removed.nodes.begin() + 1);
  removed.edges = {{0, 3, exec}, {1, 3, exec}, {3, 4, exec}};
  if (matches(unknown) || matches(diagnostic) || matches(unexplained) ||
      !validApplicationDemandGraph(removed) || matches(removed)) {
    std::cerr << "Another set of dependency bodies was admitted.\n";
    return 1;
  }
  auto invalid = observed;
  invalid.nodes[2].fixedBody = true;
  if (validApplicationDemandGraph(invalid)) {
    std::cerr << "A class was accepted as a fixed body.\n";
    return 1;
  }
  return 0;
}
