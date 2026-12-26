#include "gti/application_functions.h"

#include "gti/instance_identities.h"
#include "gti/mir.h"
#include "gti/semantic_model.h"
#include "mir_carrier_flow.h"
#include "mir_kept_inputs.h"
#include "mir_storage_effects.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <set>
#include <tuple>
#include <unordered_map>

namespace lang {

namespace {

// Callers can hold a loan of one field or constant index while a callee
// accesses its sibling. Root-only summaries suffice for conservative package
// imports, but cannot prove that an omitted caller still passes verification.
using StorageFacts = std::set<std::string>;
std::optional<StorageFacts>
storageFacts(const MirStorageSummary *storage,
             const std::map<SymbolId, std::string> &names,
             const SemanticModel &model, const SourceGraph &graph,
             const PersistentInstanceIdentities *ids) {
  StorageFacts rows;
  if (storage && storage->conditionalEffects)
    return std::nullopt;
  const bool anyStorage = !storage || storage->unknown;
  if (anyStorage)
    rows.insert("may change any storage");
  if (!storage)
    return rows;
  for (const auto &access : storage->accesses) {
    const auto root = names.find(access.symbol);
    if (root == names.end())
      return std::nullopt;
    if (anyStorage && !access.destructiveTransfer)
      continue;
    std::string key = access.access == AccessMode::Mutable ? "write " : "read ";
    if (access.destructiveTransfer)
      key += "take ";
    const auto append = [&](const std::string &name) {
      key += std::to_string(name.size()) + ":" + name;
    };
    append(root->second);
    for (const auto &part : access.projections) {
      key += "/" + std::to_string(static_cast<unsigned>(part.kind)) + ":";
      switch (part.kind) {
      case MirProjectionKind::Field: {
        const auto *field = model.database().findSymbol(part.field);
        const auto name = applicationStorage(model, graph, part.field);
        if (!field || field->kind != SymbolKind::Field || name.empty() ||
            field->qualifiedName.empty())
          return std::nullopt;
        append(name);
        key += "@" + std::to_string(field->nameSpan.start);
        break;
      }
      case MirProjectionKind::Base:
        if (!ids || !part.selection || part.selection > ids->classes.size() ||
            ids->classes[part.selection - 1].empty())
          return std::nullopt;
        append(ids->classes[part.selection - 1]);
        break;
      case MirProjectionKind::PackElement:
        if (!part.constantIndex)
          return std::nullopt;
        key += std::to_string(*part.constantIndex);
        break;
      case MirProjectionKind::Index:
      case MirProjectionKind::RawIndex:
        // A dynamic index may overlap every element. SSA and selection
        // numbers are local to the producing body.
        key += part.constantIndex ? std::to_string(*part.constantIndex) : "*";
        break;
      case MirProjectionKind::Dereference:
      case MirProjectionKind::RawDereference:
        break;
      }
    }
    rows.insert(std::move(key));
  }
  return rows;
}

std::string joined(const std::set<std::string> &rows) {
  std::string result;
  for (const auto &row : rows)
    result += std::to_string(row.size()) + ":" + row;
  return result;
}

std::string facts(const MirProgram &mir, const MirFunctionInstance &function,
                  const MirRetainingStoreEffects &effects,
                  const std::optional<std::vector<MirCarrierRoot>> &targets,
                  const std::vector<std::size_t> &unkept,
                  mir_detail::KeptInputs &kept, std::set<std::string> rows) {
  const auto input = [&](MirCarrierRoot root) {
    if (root.kind == MirPlaceRootKind::This && !root.packElement)
      return std::string("this");
    const auto index =
        root.packElement || function.parameterBindings.size() !=
                                function.parameterTypes.size()
            ? std::nullopt
            : mirRetainingParameterIndex(function.body, function.parameterTypes,
                                         function.parameterBindings, root);
    return index ? std::to_string(*index) : std::string("local");
  };
  if (function.mayRaiseDefinedFailure)
    rows.insert("raises");
  if (!effects.complete) {
    rows.insert("may retain more");
    // A caller is checked against where those unknown stores may leave a
    // borrow, and which input they may keep in what another leads to.
    using mir_detail::KeptInputs;
    if (!targets)
      rows.insert("stores anywhere");
    else
      for (const auto root : *targets)
        rows.insert(root == mirCallerReach ? "stores through an input"
                                           : "stores in " + input(root));
    for (const auto index : unkept)
      rows.insert("stores nothing of " + std::to_string(index));
    const bool method = function.owner && !function.staticMember;
    const auto keeps = [&](std::size_t source, const std::string &name,
                           bool direct) {
      if (!kept.functionKeeps(function.id, source, KeptInputs::everywhere,
                              direct))
        return;
      const auto through = [&](std::size_t route, const std::string &to) {
        if (kept.functionKeeps(function.id, source, KeptInputs::route(route),
                               direct))
          rows.insert("keeps " + name + " through " + to);
      };
      rows.insert("keeps " + name);
      if (method)
        through(KeptInputs::receiver, "this");
      for (std::size_t index = 0; index < function.parameterTypes.size();
           ++index)
        if (!isPassiveScalarValueType(function.parameterTypes[index]))
          through(index, std::to_string(index));
    };
    if (method) {
      keeps(KeptInputs::receiver, "this", false);
      keeps(KeptInputs::receiver, "this directly", true);
    }
    for (std::size_t index = 0; index < function.parameterTypes.size(); ++index)
      if (const auto &type = function.parameterTypes[index];
          mir_detail::mirTypeMayCarryTextOrReference(mir, type) ||
          kept.lendsText(type))
        keeps(index, std::to_string(index), false);
  } else if (!kept.packageRecord(function, effects)) {
    rows.insert("has stores that are not named");
  }
  if (!effects.returnedOrigins)
    rows.insert("may return anything");
  else
    for (const auto root : *effects.returnedOrigins)
      rows.insert("returns " + input(root));
  for (const auto &effect : effects.effects)
    rows.insert(input(effect.destination) + " retains " + input(effect.source));
  if (const auto copied = mir_detail::copiedReferenceParameter(function))
    rows.insert("copies " + std::to_string(*copied));
  for (const auto &loan : function.body.loans)
    if (loan.entry &&
        mir_detail::ownedContentEntry(function.body, loan, &mir)) {
      const auto *place = function.body.findPlace(loan.source);
      const auto binding =
          place ? std::ranges::find(function.parameterBindings, place->binding)
                : function.parameterBindings.end();
      rows.insert(
          "reads values in " +
          (binding != function.parameterBindings.end()
               ? std::to_string(binding - function.parameterBindings.begin())
           : place && place->root == MirPlaceRootKind::This
               ? std::string("this")
               : std::string("local")));
    }
  return joined(rows);
}

} // namespace

bool namesCode(const SemanticType &type) {
  return type.kind == SemanticType::Lambda ||
         type.kind == SemanticType::FunctionItem || namesCode(type.arguments);
}

bool namesCode(const std::vector<SemanticType> &types) {
  return std::ranges::any_of(
      types, [](const SemanticType &type) { return namesCode(type); });
}

std::string applicationContract(PackageInstanceKeys &keys,
                                const HirProgram &hir,
                                const HirFunctionInstance &function) {
  if (function.entryKind != ProgramEntryKind::None)
    return "entry";
  if (namesCode(function.typeArguments) || namesCode(function.parameterTypes) ||
      (function.owner &&
       namesCode(hir.classInstances()[*function.owner - 1].typeArguments)))
    return {};
  return keys.symbol(applicationScope, function.id);
}

std::string applicationStorage(const SemanticModel &model,
                               const SourceGraph &graph, SymbolId id) {
  const auto *symbol = model.database().findSymbol(id);
  const auto *unit = symbol ? graph.findUnit(symbol->sourceUnit) : nullptr;
  if (!unit || symbol->generated || symbol->expansion)
    return {};
  return unit->path.string() + ' ' +
         (symbol->qualifiedName.empty() ? symbol->name : symbol->qualifiedName);
}

std::map<std::string, SymbolId> applicationStorage(const SemanticModel &model,
                                                   const SourceGraph &graph) {
  std::map<std::string, SymbolId> result;
  for (const auto &symbol : model.database().symbols()) {
    if (symbol.kind != SymbolKind::GlobalVariable && !symbol.staticMember)
      continue;
    const auto [row, unique] =
        result.emplace(applicationStorage(model, graph, symbol.id), symbol.id);
    if (!unique)
      row->second = 0;
  }
  std::erase_if(result, [](const auto &row) {
    return row.first.empty() || row.second == 0;
  });
  return result;
}

bool validApplicationDemandGraph(const ApplicationDemandGraph &graph) {
  using Graph = ApplicationDemandGraph;
  using Kind = Graph::Kind;
  using Phase = Graph::Phase;
  using Root = HirDemandTrace::Root;
  using Index = Graph::Index;

  if (graph.roots.size() < 2 || graph.roots.size() > Graph::maxRows ||
      graph.nodes.size() > Graph::maxRows - graph.roots.size() ||
      graph.edges.size() >
          Graph::maxRows - graph.roots.size() - graph.nodes.size())
    return false;
  std::size_t stringBytes = 0;
  const auto countString = [&](std::string_view value, std::size_t cap) {
    if (value.empty() || value.size() > cap ||
        value.size() > Graph::maxStringBytes - stringBytes)
      return false;
    stringBytes += value.size();
    return true;
  };
  std::set<std::tuple<Root::Kind, std::string_view, std::size_t, std::size_t>>
      declarationRoots;
  std::set<std::string_view> paths;
  bool sawModuleStorage = false;
  for (std::size_t i = 0; i < graph.roots.size(); ++i) {
    const auto &root = graph.roots[i];
    if (i == 0) {
      if (root.kind != Root::Kind::Program || root.phase != Phase::Executable ||
          root.source)
        return false;
      continue;
    }
    if (root.kind == Root::Kind::ModuleStorage) {
      if (sawModuleStorage || root.phase != Phase::Executable || root.source)
        return false;
      sawModuleStorage = true;
      continue;
    }
    if (sawModuleStorage) {
      if (root.kind != Root::Kind::Declaration ||
          root.phase != Phase::Diagnostic)
        return false;
    } else if (graph.complete || root.kind != Root::Kind::EditedDeclaration ||
               root.phase != Phase::Executable) {
      return false;
    }
    if (!root.source || root.source->start >= root.source->end ||
        root.source->source.empty() ||
        (paths.insert(root.source->source).second &&
         !countString(root.source->source, Graph::maxSourcePathBytes)) ||
        !declarationRoots
             .emplace(root.kind, root.source->source, root.source->start,
                      root.source->end)
             .second)
      return false;
  }
  if (!sawModuleStorage)
    return false;

  std::set<std::string_view> unique;
  for (const auto &node : graph.nodes) {
    switch (node.kind) {
    case Kind::Class:
    case Kind::Function:
    case Kind::Constructor:
    case Kind::Destructor:
    case Kind::Lambda:
    case Kind::Enum:
      break;
    default:
      return false;
    }
    if (!countString(node.identity, Graph::maxIdentityBytes) ||
        !unique.insert(node.identity).second ||
        (node.kind == Kind::Class && node.shape.empty()) ||
        (!node.shape.empty() &&
         ((node.kind != Kind::Class && node.kind != Kind::Enum) ||
          !countString(node.shape, Graph::maxIdentityBytes))) ||
        (node.fixedBody &&
         (!node.unresolvedOwner || node.boundUnchangedApplicationBody ||
          (node.kind != Kind::Function && node.kind != Kind::Constructor &&
           node.kind != Kind::Destructor))) ||
        (node.boundUnchangedApplicationBody &&
         (graph.complete || node.kind != Kind::Function ||
          !node.unresolvedOwner)))
      return false;
  }
  const auto vertexCount = graph.roots.size() + graph.nodes.size();
  bool sawDiagnostic = false;
  for (const auto &edge : graph.edges) {
    if (edge.from >= vertexCount || edge.to >= vertexCount ||
        edge.to < graph.roots.size() ||
        (edge.phase != Phase::Executable && edge.phase != Phase::Diagnostic) ||
        (sawDiagnostic && edge.phase == Phase::Executable) ||
        (edge.from < graph.roots.size() &&
         graph.roots[edge.from].phase != edge.phase))
      return false;
    sawDiagnostic |= edge.phase == Phase::Diagnostic;
  }

  // Preserve the actual edges, but independently reject unrooted rows and
  // executable edges whose source exists only in the diagnostic closure.
  constexpr Index end = std::numeric_limits<Index>::max();
  std::vector<Index> first(vertexCount, end), next(graph.edges.size(), end);
  for (Index i = 0; i < graph.edges.size(); ++i) {
    auto &head = first[graph.edges[i].from];
    next[i] = head;
    head = i;
  }
  const auto reachable = [&](Phase phase) {
    std::vector<bool> reached(vertexCount);
    std::vector<Index> pending;
    for (Index root = 0; root < graph.roots.size(); ++root)
      if (phase == Phase::Diagnostic || graph.roots[root].phase == phase) {
        reached[root] = true;
        pending.push_back(root);
      }
    while (!pending.empty()) {
      const auto source = pending.back();
      pending.pop_back();
      for (Index i = first[source]; i != end; i = next[i]) {
        const auto &edge = graph.edges[i];
        if (!reached[edge.to] &&
            (phase == Phase::Diagnostic || edge.phase == phase)) {
          reached[edge.to] = true;
          pending.push_back(edge.to);
        }
      }
    }
    return reached;
  };
  const auto executable = reachable(Phase::Executable);
  const auto diagnostic = reachable(Phase::Diagnostic);
  if (!std::ranges::all_of(diagnostic, [](bool reached) { return reached; }) ||
      std::ranges::any_of(graph.edges, [&](const auto &edge) {
        return edge.phase == Phase::Executable && !executable[edge.from];
      }))
    return false;
  return true;
}

std::optional<ApplicationDemandGraph>
applicationDemandGraph(const SemanticModel &model, const HirProgram &hir,
                       const HirDemandTrace &trace) {
  using Graph = ApplicationDemandGraph;
  using Kind = Graph::Kind;
  using Index = Graph::Index;

  if (!trace.closed || !hir.valid() || !hir.analysisSeal().programSnapshot ||
      hir.analysisSeal() != model.analysisSeal() || trace.roots.size() < 2 ||
      trace.roots.size() > Graph::maxRows ||
      trace.edges.size() > Graph::maxRows - trace.roots.size())
    return std::nullopt;

  // Bound allocation before deriving persistent identities.
  std::size_t remaining =
      Graph::maxRows - trace.roots.size() - trace.edges.size();
  for (const auto count :
       {hir.classInstances().size(), hir.functionInstances().size(),
        hir.constructorInstances().size(), hir.destructorInstances().size(),
        hir.lambdaInstances().size(), hir.enumDeclarations().size()}) {
    if (count > remaining)
      return std::nullopt;
    remaining -= count;
  }
  const auto nodeCount =
      Graph::maxRows - trace.roots.size() - trace.edges.size() - remaining;
  if (trace.unresolvedOwners.size() > nodeCount)
    return std::nullopt;

  Graph graph;
  graph.complete = trace.complete;
  graph.roots = trace.roots;
  graph.nodes.reserve(nodeCount);
  graph.edges.reserve(trace.edges.size());
  const auto ids = persistentInstanceIdentities(model, hir);
  const auto classShapes = applicationClassShapes(model, hir);
  const auto enumShapes = applicationEnumShapes(model, hir);
  if (classShapes.size() != hir.classInstances().size())
    return std::nullopt;
  struct Table {
    Kind kind;
    const std::vector<std::string> &identities;
    std::size_t count;
    std::size_t offset = 0;
  };
  std::array tables{
      Table{Kind::Class, ids.classes, hir.classInstances().size()},
      Table{Kind::Function, ids.functions, hir.functionInstances().size()},
      Table{Kind::Constructor, ids.constructors,
            hir.constructorInstances().size()},
      Table{Kind::Destructor, ids.destructors,
            hir.destructorInstances().size()},
      Table{Kind::Lambda, ids.lambdas, hir.lambdaInstances().size()},
      Table{Kind::Enum, ids.enums, hir.enumDeclarations().size()},
  };
  static_assert(Graph::maxRows < std::numeric_limits<Index>::max());
  for (auto &table : tables) {
    if (table.identities.size() != table.count)
      return std::nullopt;
    table.offset = graph.roots.size() + graph.nodes.size();
    for (std::size_t i = 0; i < table.count; ++i) {
      Graph::Node node{.kind = table.kind, .identity = table.identities[i]};
      if (table.kind == Kind::Class) {
        node.shape = classShapes[i];
      } else if (table.kind == Kind::Enum) {
        const auto &record = hir.enumDeclarations()[i];
        if (record.payload) {
          node.shape = enumShapes[i];
        } else {
          // An integral enum has no separate payload layout. Its stored
          // representation is its fixed underlying scalar for this target.
          node.shape = std::to_string(record.underlyingType.kind) + ":" +
                       std::to_string(static_cast<unsigned>(
                           record.underlyingType.nativeCScalar));
        }
      }
      graph.nodes.push_back(std::move(node));
    }
  }

  const auto index = [&](HirDemandTrace::Node node) -> std::optional<Index> {
    if (node.id == 0)
      return std::nullopt;
    if (node.kind == Kind::Root) {
      if (node.id > graph.roots.size())
        return std::nullopt;
      return static_cast<Index>(node.id - 1);
    }
    const auto table = std::ranges::find(tables, node.kind, &Table::kind);
    if (table == tables.end() || node.id > table->count)
      return std::nullopt;
    return static_cast<Index>(table->offset + node.id - 1);
  };
  for (const auto &owner : trace.unresolvedOwners) {
    const auto id = index(owner);
    if (!id || *id < graph.roots.size())
      return std::nullopt;
    auto &node = graph.nodes[*id - graph.roots.size()];
    if (node.unresolvedOwner)
      return std::nullopt;
    node.unresolvedOwner = true;
  }

  // A written declaration is not necessarily a source body. Do not let a
  // bodyless foreign function, intrinsic or package binding be substituted
  // as a rechecked terminal merely because its declaration has a name.
  std::size_t reportedBodyless = 0;
  const auto markBodyless = [&](Kind kind, const auto &rows,
                                const auto &declarationOnlyContract) {
    const auto table = std::ranges::find(tables, kind, &Table::kind);
    for (std::size_t i = 0; i < rows.size(); ++i)
      if (const auto &row = rows[i];
          row.bodyOmitted || ((!row.source || !row.source->body()) &&
                              !declarationOnlyContract(row))) {
        auto &node = graph.nodes[table->offset - graph.roots.size() + i];
        node.unresolvedOwner = true;
        if (!trace.complete && reportedBodyless++ < 16)
          if (const char *debug = std::getenv("GTI_TRACE_HIR_DEMANDS");
              debug && std::string_view(debug) == "1") {
            const std::string_view name =
                row.source ? row.source->name().lexeme : std::string_view{};
            std::fprintf(
                stderr,
                "gti demand bodyless: kind=%u name=%.*s "
                "identity=%s\n",
                static_cast<unsigned>(kind), static_cast<int>(name.size()),
                name.empty() ? "" : name.data(), node.identity.c_str());
          }
      }
  };
  markBodyless(Kind::Function, hir.functionInstances(), [](const auto &row) {
    return row.source && row.pureVirtual && row.virtualMethod && row.owner;
  });
  markBodyless(Kind::Constructor, hir.constructorInstances(),
               [&](const auto &row) {
                 return sourceOwnedGeneratedDefaultConstructor(hir, row);
               });
  markBodyless(Kind::Destructor, hir.destructorInstances(),
               [](const auto &) { return false; });

  const auto markFixed = [&](Kind kind, const auto &rows,
                             const auto &bindings) {
    const auto table = std::ranges::find(tables, kind, &Table::kind);
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto &row = rows[i];
      const auto binding = bindings.find(row.id);
      const bool package = row.bodyOmitted && binding != bindings.end() &&
                           binding->second.record &&
                           !binding->second.record->application;
      const bool external =
          !row.bodyOmitted && row.source && !row.source->body();
      auto &node = graph.nodes[table->offset - graph.roots.size() + i];
      node.fixedBody = node.unresolvedOwner && (package || external);
    }
  };
  markFixed(Kind::Function, hir.functionInstances(), hir.packageEntries());
  markFixed(Kind::Constructor, hir.constructorInstances(),
            hir.packageConstructors());
  markFixed(Kind::Destructor, hir.destructorInstances(),
            hir.packageDestructors());

  // A signature-only binding to this same application's checked record is
  // distinct from a foreign declaration or an unowned omitted body. The
  // matcher may retain its producer subtree only under an executable-phase
  // witness; this marker alone never admits reuse.
  if (!trace.complete) {
    const auto table = std::ranges::find(tables, Kind::Function, &Table::kind);
    for (std::size_t i = 0; i < hir.functionInstances().size(); ++i) {
      const auto &row = hir.functionInstances()[i];
      const auto binding = hir.packageEntries().find(row.id);
      if (!row.bodyOmitted || !row.source || !row.source->body() ||
          binding == hir.packageEntries().end() || !binding->second.record ||
          !binding->second.record->application)
        continue;
      const Token &name = row.source->name();
      if (name.generated || name.expansion != 0 || name.source.text().empty() ||
          binding->second.record->edited.contains(
              {name.source.text(), name.position}))
        continue;
      graph.nodes[table->offset - graph.roots.size() + i]
          .boundUnchangedApplicationBody = true;
    }
  }

  for (const auto &edge : trace.edges) {
    const auto from = index(edge.from);
    const auto to = index(edge.to);
    if (!from || !to)
      return std::nullopt;
    graph.edges.push_back({*from, *to, edge.phase});
  }
  if (!validApplicationDemandGraph(graph))
    return std::nullopt;
  return graph;
}

bool applicationDemandClosureMatches(
    const ApplicationDemandGraph &producer,
    const ApplicationDemandGraph &observed,
    const std::set<std::pair<std::string, std::size_t>> &edited) {
  using Graph = ApplicationDemandGraph;
  using Index = Graph::Index;
  using Kind = Graph::Kind;
  const auto reject = [](int reason) {
    if (const char *trace = std::getenv("GTI_TRACE_HIR_DEMANDS");
        trace && std::string_view(trace) == "1")
      std::fprintf(stderr, "gti demand closure miss: %d\n", reason);
    return false;
  };
  if (!producer.complete || observed.complete || edited.empty() ||
      !validApplicationDemandGraph(producer) ||
      !validApplicationDemandGraph(observed))
    return reject(1);

  struct Arc {
    Index target;
    Graph::Phase phase;
  };
  const auto adjacency = [](const Graph &graph) {
    std::vector<std::vector<Arc>> rows(graph.roots.size() + graph.nodes.size());
    for (const auto &edge : graph.edges)
      rows[edge.from].push_back(
          {static_cast<Index>(edge.to - graph.roots.size()), edge.phase});
    return rows;
  };
  const auto oldEdges = adjacency(producer);
  const auto newEdges = adjacency(observed);

  // Use one index space for instances in both graphs. Equal persistent
  // identities denote the same instance, even when the local IDs differ.
  const auto oldCount = static_cast<Index>(producer.nodes.size());
  // A bound body may retain its producer subtree only if it was already
  // executable. A diagnostic-only body newly called from an edited function
  // could otherwise carry class demands into the executable inventory.
  std::vector<bool> oldExecutable(oldCount);
  std::vector<Index> executablePending;
  for (Index root = 0; root < producer.roots.size(); ++root)
    if (producer.roots[root].phase == Graph::Phase::Executable)
      for (const auto &edge : oldEdges[root])
        if (edge.phase == Graph::Phase::Executable)
          executablePending.push_back(edge.target);
  while (!executablePending.empty()) {
    const Index id = executablePending.back();
    executablePending.pop_back();
    if (oldExecutable[id])
      continue;
    oldExecutable[id] = true;
    for (const auto &edge : oldEdges[producer.roots.size() + id])
      if (edge.phase == Graph::Phase::Executable)
        executablePending.push_back(edge.target);
  }
  std::unordered_map<std::string_view, Index> oldNames;
  for (Index i = 0; i < oldCount; ++i)
    oldNames.emplace(producer.nodes[i].identity, i);
  std::vector<Index> currentIndex;
  currentIndex.reserve(observed.nodes.size());
  for (Index i = 0; i < observed.nodes.size(); ++i) {
    const auto &node = observed.nodes[i];
    const auto old = oldNames.find(node.identity);
    if (old != oldNames.end() && producer.nodes[old->second].kind != node.kind)
      return reject(2);
    currentIndex.push_back(old == oldNames.end() ? oldCount + i : old->second);
  }

  using RootKey = std::tuple<HirDemandTrace::Root::Kind, std::string_view,
                             std::size_t, std::size_t>;
  const auto rootKey = [](const HirDemandTrace::Root &root) -> RootKey {
    if (!root.source)
      return {root.kind, {}, 0, 0};
    return {root.kind, root.source->source, root.source->start,
            root.source->end};
  };
  std::map<RootKey, Index> oldRoots;
  for (Index root = 0; root < producer.roots.size(); ++root)
    oldRoots.emplace(rootKey(producer.roots[root]), root);

  // Everything below follows from which instances are reachable, and so from
  // the set of demands rather than from how often each one was recorded.
  const auto targets = [&](const std::vector<Arc> &arcs, bool current) {
    std::vector<std::pair<Index, Graph::Phase>> normalized;
    normalized.reserve(arcs.size());
    for (const auto &arc : arcs)
      normalized.emplace_back(current ? currentIndex[arc.target] : arc.target,
                              arc.phase);
    std::ranges::sort(normalized);
    const auto repeated = std::ranges::unique(normalized);
    normalized.erase(repeated.begin(), repeated.end());
    return normalized;
  };
  // The overlay retains producer roots. Check every real root that the
  // current lowering actually saw, including its direct demands.
  // A missing diagnostic root may be omitted only under the caller's
  // separate stable-root authorization. Without a source remap for an
  // observed diagnostic declaration, require its original range.
  for (Index root = 0; root < observed.roots.size(); ++root) {
    const auto &row = observed.roots[root];
    if (row.kind == HirDemandTrace::Root::Kind::EditedDeclaration)
      continue;
    const auto old = oldRoots.find(rootKey(row));
    if (old == oldRoots.end() ||
        producer.roots[old->second].phase != row.phase ||
        targets(oldEdges[old->second], false) != targets(newEdges[root], true))
      return reject(14);
  }

  std::set<std::pair<std::string, std::size_t>> matched;
  std::vector<Index> editedFunctions;
  for (Index root = 0; root < observed.roots.size(); ++root) {
    const auto &row = observed.roots[root];
    if (row.kind != HirDemandTrace::Root::Kind::EditedDeclaration)
      continue;
    if (!row.source)
      return reject(3);
    const auto &span = *row.source;
    const auto owner = edited.lower_bound({span.source, span.start});
    if (owner == edited.end() || owner->first != span.source ||
        owner->second >= span.end || !matched.insert(*owner).second)
      return reject(4);
    const auto next = std::next(owner);
    if (next != edited.end() && next->first == span.source &&
        next->second < span.end)
      return reject(5);

    std::optional<Index> function;
    for (const auto &edge : newEdges[root]) {
      if (observed.nodes[edge.target].kind != Kind::Function)
        continue;
      if (function && *function != edge.target)
        return reject(6);
      function = edge.target;
    }
    if (!function || currentIndex[*function] >= oldCount ||
        observed.nodes[*function].boundUnchangedApplicationBody)
      return reject(7);
    // A declaration seed can discover signature types directly. Require
    // those demands to be linked to this function independently, so they
    // survive dropping the artificial root without borrowing another
    // edited root's reachability.
    const auto &signature = newEdges[observed.roots.size() + *function];
    for (const auto &edge : newEdges[root])
      if (edge.target != *function &&
          std::ranges::none_of(signature, [&](const auto &demand) {
            return demand.target == edge.target;
          }))
        return reject(11);
    editedFunctions.push_back(*function);
  }
  if (matched != edited)
    return reject(8);

  // The artificial edited roots establish which bodies were rechecked.
  // They must not serve as witnesses for real executable reachability.
  // Only the observed executable discovery phase fully processed this
  // rechecked cone before diagnostics introduced unrelated type demands.
  std::vector<std::optional<Index>> replacement(oldCount +
                                                observed.nodes.size());
  std::vector<bool> stoppedBound(oldCount + observed.nodes.size());
  while (!editedFunctions.empty()) {
    const auto current = editedFunctions.back();
    editedFunctions.pop_back();
    const auto id = currentIndex[current];
    if (replacement[id] || stoppedBound[id])
      continue;
    const auto &node = observed.nodes[current];
    if (node.boundUnchangedApplicationBody || node.fixedBody) {
      if (id >= oldCount || !oldExecutable[id] ||
          (producer.nodes[id].unresolvedOwner &&
           !(node.fixedBody && producer.nodes[id].fixedBody)) ||
          std::ranges::any_of(oldEdges[producer.roots.size() + id],
                              [](const auto &edge) {
                                return edge.phase != Graph::Phase::Executable;
                              })) {
        if (const char *debug = std::getenv("GTI_TRACE_HIR_DEMANDS");
            debug && std::string_view(debug) == "1")
          std::fprintf(stderr,
                       "gti demand unsafe stop: kind=%u identity=%s known=%d "
                       "executable=%d unresolved=%d fixed=%d\n",
                       static_cast<unsigned>(node.kind), node.identity.c_str(),
                       id < oldCount, id < oldCount && oldExecutable[id],
                       id < oldCount && producer.nodes[id].unresolvedOwner,
                       id < oldCount && producer.nodes[id].fixedBody);
        return reject(16);
      }
      // No fresh body was lowered. Preserve the producer's executable
      // dependencies; the unchanged-node check below still compares every
      // signature demand that this partial lowering did observe.
      stoppedBound[id] = true;
      continue;
    }
    if (node.unresolvedOwner ||
        (id < oldCount && producer.nodes[id].unresolvedOwner) ||
        (node.kind == Kind::Enum && node.shape.empty())) {
      if (const char *debug = std::getenv("GTI_TRACE_HIR_DEMANDS");
          debug && std::string_view(debug) == "1")
        std::fprintf(stderr,
                     "gti demand unsafe node: kind=%u identity=%s "
                     "current=%d producer=%d\n",
                     static_cast<unsigned>(node.kind), node.identity.c_str(),
                     node.unresolvedOwner,
                     id < oldCount && producer.nodes[id].unresolvedOwner);
      return reject(9);
    }
    replacement[id] = current;
    for (const auto &edge : newEdges[observed.roots.size() + current]) {
      if (edge.phase != Graph::Phase::Executable)
        return reject(10);
      editedFunctions.push_back(edge.target);
    }
  }

  // Unchanged nodes use producer edges, but any demand freshly observed
  // from one must agree with those edges. A partial lowering can omit old
  // demands, not silently add new ones from outside the rechecked cone.
  for (Index current = 0; current < observed.nodes.size(); ++current) {
    const auto id = currentIndex[current];
    if (replacement[id])
      continue;
    const auto &node = observed.nodes[current];
    const bool known = id < oldCount;
    const bool sameShape = known && producer.nodes[id].shape == node.shape;
    const auto recorded = [&] {
      const auto before = targets(oldEdges[producer.roots.size() + id], false);
      // The diagnostic closure includes the executable one, and a partial
      // program may reach an executable instance only for its diagnostics.
      return std::ranges::all_of(
          targets(newEdges[observed.roots.size() + current], true),
          [&](const auto &demand) {
            return std::ranges::binary_search(before, demand) ||
                   (demand.second == Graph::Phase::Diagnostic &&
                    std::ranges::binary_search(
                        before,
                        std::pair(demand.first, Graph::Phase::Executable)));
          });
    };
    if (!sameShape || !recorded()) {
      if (const char *debug = std::getenv("GTI_TRACE_HIR_DEMANDS");
          debug && std::string_view(debug) == "1")
        std::fprintf(stderr,
                     "gti demand unexpected node: kind=%u identity=%s "
                     "known=%d shape=%d\n",
                     static_cast<unsigned>(node.kind), node.identity.c_str(),
                     known, sameShape);
      return reject(15);
    }
  }

  using Shape = std::tuple<Kind, std::string_view, std::string_view>;
  const auto shapes = [&](Graph::Phase phase, bool overlay) {
    const auto inPhase = [&](Graph::Phase actual) {
      return phase == Graph::Phase::Diagnostic || actual == phase;
    };
    std::vector<Index> pending;
    for (Index root = 0; root < producer.roots.size(); ++root)
      if (inPhase(producer.roots[root].phase))
        for (const auto &edge : oldEdges[root])
          if (inPhase(edge.phase))
            pending.push_back(edge.target);

    std::vector<bool> visited(replacement.size());
    std::set<Shape> result;
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      if (visited[id])
        continue;
      visited[id] = true;
      const auto current = overlay ? replacement[id] : std::nullopt;
      const auto &node =
          current ? observed.nodes[*current] : producer.nodes[id];
      // What a fixed body demands is unknown, so reaching another set of
      // them could reach another set of types.
      if (node.kind == Kind::Class || node.kind == Kind::Enum || node.fixedBody)
        result.emplace(node.kind, node.identity, node.shape);
      if (current) {
        // Follow fresh edges in the phase of the real path that got here,
        // not the artificial executable seed that caused rechecking.
        for (const auto &edge : newEdges[observed.roots.size() + *current])
          pending.push_back(currentIndex[edge.target]);
      } else {
        for (const auto &edge : oldEdges[producer.roots.size() + id])
          if (inPhase(edge.phase))
            pending.push_back(edge.target);
      }
    }
    return result;
  };
  if (shapes(Graph::Phase::Executable, false) !=
      shapes(Graph::Phase::Executable, true))
    return reject(12);
  if (shapes(Graph::Phase::Diagnostic, false) !=
      shapes(Graph::Phase::Diagnostic, true))
    return reject(13);
  return true;
}

bool ApplicationInventory::covers(const ApplicationInventory &edited) const {
  // Omitted code must never encounter a new implementation. Conversely,
  // an edited body cannot assume a view is borrow-free because an
  // implementation which could carry a borrow disappeared behind a call.
  for (const auto &[view, current] : edited.implementations) {
    const auto before = implementations.find(view);
    if (before == implementations.end())
      return false;
    for (const auto &[type, empty] : current) {
      const auto found = before->second.find(type);
      if (found == before->second.end() || found->second != empty)
        return false;
    }
    for (const auto &[type, empty] : before->second)
      if (!empty && !current.contains(type))
        return false;
  }
  return std::ranges::includes(pointerTargets, edited.pointerTargets);
}

static std::string relationFacts(const RegionRelations &relations) {
  return "\nrelations " + encodeRegionRelations(relations) + "\n";
}

static std::string relationFacts(const MirProgram &mir, MirBodyAddress body) {
  const auto *row = mir.regionRelations(body);
  return relationFacts(row ? *row : RegionRelations{});
}

ApplicationBodies applicationBodies(const SemanticModel &model,
                                    const SourceGraph &graph,
                                    const HirProgram &hir,
                                    const MirProgram &mir,
                                    const ApplicationBodyIds *only,
                                    const PersistentInstanceIdentities *ids) {
  PackageInstanceKeys keys(model, hir);
  // An edit reads whether the inventory is required only for its own bodies.
  std::vector<MirBodyAddress> wanted;
  if (only) {
    for (const auto id : only->functions)
      wanted.push_back({MirBodyKind::Function, id});
    for (const auto id : only->constructors)
      wanted.push_back({MirBodyKind::Constructor, id});
    for (const auto id : only->destructors)
      wanted.push_back({MirBodyKind::Destructor, id});
  }
  auto summaries = packageStorageSummaries(mir, only ? &wanted : nullptr);
  // Nothing changes what a file held when it was embedded.
  std::set<SymbolId> embedded;
  for (const auto &symbol : model.database().symbols())
    if (symbol.generated && symbol.name.starts_with("$embed_bytes:"))
      embedded.insert(symbol.id);
  for (auto *rows :
       {&summaries.functions, &summaries.constructors, &summaries.destructors})
    for (auto &row : *rows)
      std::erase_if(row.accesses, [&](const auto &access) {
        return embedded.contains(access.symbol);
      });
  MirCarrierAnalysis carriers(mir);
  std::map<const MirBody *, MirCarrierFlow> flows;
  mir_detail::KeptInputs kept(
      mir, carriers, [&](const MirBody &body) -> const MirCarrierFlow & {
        const auto [flow, fresh] = flows.try_emplace(&body);
        if (fresh)
          flow->second = carriers.flow(body);
        return flow->second;
      });
  ApplicationBodies result;
  if (summaries.storageFreePointerClosure)
    for (const auto address : *summaries.storageFreePointerClosure)
      result.storageFreePointerClosure.emplace_back(address.kind,
                                                    address.owner);
  for (const auto address : summaries.storageFreeBodies)
    result.storageFreeBodies.emplace(address.kind, address.owner);
  // Only a verified application with an inventory-dependent entry can
  // supply these conditional contracts. Never export them to a package.
  if (ids &&
      (only || std::ranges::any_of(hir.functionInstances(), [&](const auto &f) {
         return f.entryKind != ProgramEntryKind::None &&
                f.id <= summaries.functions.size() &&
                summaries.functions[f.id - 1].requiresClassInventory;
       }))) {
    result.inventory = applicationInventory(model, graph, hir, mir, *ids);
    // A generic adapter may keep its identity across a nested call edit.
    // ApplicationRecords compares its exact storage facts below the inventory
    // check. An unknown target summary cannot establish that proof.
    if (only && result.inventory && !result.inventory->pointerTargets.empty()) {
      for (const auto &lambda : hir.lambdaInstances()) {
        if (!result.inventory->pointerTargets.contains(
                ids->lambdas.at(lambda.id - 1)))
          continue;
        if (lambda.id > summaries.lambdas.size() ||
            summaries.lambdas[lambda.id - 1].unknown) {
          result.inventory.reset();
          break;
        }
      }
    }
  }
  const auto *entry = graph.findUnit(graph.entryUnit());
  std::map<SymbolId, std::string> names;
  for (const auto &[name, id] : applicationStorage(model, graph))
    names.emplace(id, name);
  // Nothing if it uses storage that has no name.
  const auto summary = [&](const std::vector<MirStorageSummary> &rows,
                           std::size_t id)
      -> std::pair<const MirStorageSummary *, std::optional<StorageFacts>> {
    const auto *row = id <= rows.size() ? &rows[id - 1] : nullptr;
    if (row && row->requiresClassInventory &&
        (!result.inventory || &rows != &summaries.functions))
      return {row, std::nullopt};
    return {row, storageFacts(row, names, model, graph, ids)};
  };
  std::map<std::string, HirFunctionInstanceId> named;
  for (const auto &f : hir.functionInstances()) {
    const auto *function = mir.findFunctionInstance(f.id);
    if (!function || function->definitionKind != MirDefinitionKind::Source ||
        (only && !only->functions.contains(f.id)))
      continue;
    auto [storage, known] = summary(summaries.functions, f.id);
    auto contract = applicationContract(keys, hir, f);
    if (storage && storage->requiresClassInventory && !result.inventory)
      continue;
    const auto *relations = mir.regionRelations({MirBodyKind::Function, f.id});
    // Nothing calls the entry.
    if (f.entryKind != ProgramEntryKind::None) {
      auto &row = result.functions[f.id];
      if (relations)
        row.relations = *relations;
      row.mayRaiseDefinedFailure = function->mayRaiseDefinedFailure;
      row.contract = std::move(contract);
      continue;
    }
    if (!known)
      continue;
    auto &row = result.functions[f.id];
    row.mayRaiseDefinedFailure = function->mayRaiseDefinedFailure;
    const auto effects = carriers.retainingStores(f.id);
    if (relations)
      row.relations = *relations;
    row.facts =
        facts(mir, *function, effects,
              effects.complete ? std::nullopt : carriers.functionTargets(f.id),
              effects.complete ? std::vector<std::size_t>{}
                               : carriers.unkeptParameters(f.id),
              kept, std::move(*known)) +
        relationFacts(row.relations);
    // Keep conditional application functions visible when reached. An
    // immutable dependency may be bound only with the ordinary complete
    // storage and retention proofs as well as the inventory check.
    const auto *unit = graph.findUnit(f.sourceUnit);
    if (contract.empty() || !storage || storage->unknown ||
        (storage->requiresClassInventory &&
         (!unit || !entry ||
          (unit->role == SourceUnitRole::Application &&
           unit->packageIdentity == entry->packageIdentity))) ||
        std::ranges::any_of(storage->accesses, [](const auto &access) {
          return access.destructiveTransfer;
        }))
      continue;
    auto retention = kept.packageRecord(*function, effects);
    // A caller inspects the body of a function that copies what an argument
    // holds or reads values that an owner holds.
    if (!retention || mir_detail::copiedReferenceParameter(*function) ||
        std::ranges::any_of(function->body.loans, [&](const auto &loan) {
          return loan.entry &&
                 mir_detail::ownedContentEntry(function->body, loan, &mir);
        }))
      continue;
    for (const auto &access : storage->accesses)
      row.storage[names.at(access.symbol)] |=
          access.access == AccessMode::Mutable;
    row.retention = *retention;
    if (const auto [other, unique] = named.emplace(contract, f.id); !unique) {
      result.functions[other->second].contract.clear();
      continue;
    }
    row.contract = std::move(contract);
  }
  for (const auto &c : hir.constructorInstances()) {
    const auto *constructor = mir.findConstructorInstance(c.id);
    if (!constructor ||
        constructor->definitionKind != MirDefinitionKind::Source ||
        (only && !only->constructors.contains(c.id)))
      continue;
    auto [storage, known] = summary(summaries.constructors, c.id);
    auto key = keys.constructor(applicationScope, c.id);
    const auto retention = carriers.packageConstructor(c.id);
    if (!known || key.empty() || !retention)
      continue;
    result.constructors.emplace(
        c.id, key + "\n" + *retention + "\n" +
                  (constructor->mayRaiseDefinedFailure ? "raises\n" : "") +
                  joined(*known) +
                  relationFacts(mir, {MirBodyKind::Constructor, c.id}));
  }
  for (std::size_t index = 0; index < summaries.lambdas.size(); ++index) {
    const auto &row = summaries.lambdas[index];
    auto &facts = result.lambdas[index + 1];
    if (auto paths = storageFacts(&row, names, model, graph, ids))
      facts = "lambda\n" + joined(*paths);
  }
  for (const auto &d : hir.destructorInstances()) {
    const auto *destructor = mir.findDestructorInstance(d.id);
    if (!destructor ||
        destructor->definitionKind != MirDefinitionKind::Source ||
        (only && !only->destructors.contains(d.id)))
      continue;
    auto [storage, known] = summary(summaries.destructors, d.id);
    auto key = keys.destructor(applicationScope, d.id);
    if (!known || key.empty() || !carriers.packageDestructor(d.id))
      continue;
    result.destructors.emplace(
        d.id, key + "\n" +
                  (destructor->mayRaiseDefinedFailure ? "raises\n" : "") +
                  joined(*known) +
                  relationFacts(mir, {MirBodyKind::Destructor, d.id}));
  }
  return result;
}

} // namespace lang
