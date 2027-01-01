#include "gti/application_functions.h"
#include "gti/instance_requests.h"

#include "gti/instance_identities.h"
#include "gti/mir.h"
#include "gti/semantic_model.h"
#include "mir_body_answers.h"
#include "mir_carrier_flow.h"
#include "mir_kept_inputs.h"
#include "mir_storage_effects.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <set>
#include <tuple>
#include <unordered_map>

namespace lang {

namespace {

using StorageFacts = std::set<std::string>;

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

static std::optional<CodeSources>
codeOf(PackageInstanceKeys &keys,
       std::initializer_list<const std::vector<SemanticType> *> lists) {
  return keys.sourcesOf({lists.begin(), lists.size()});
}

std::optional<CodeSources>
applicationCode(PackageInstanceKeys &keys, const HirProgram &hir,
                const HirFunctionInstance &function) {
  static const std::vector<SemanticType> none;
  return codeOf(keys,
                {&function.typeArguments, &function.parameterTypes,
                 function.owner
                     ? &hir.classInstances()[*function.owner - 1].typeArguments
                     : &none});
}

std::optional<CodeSources>
applicationCode(PackageInstanceKeys &keys, const HirProgram &hir,
                const HirConstructorInstance &constructor) {
  return codeOf(keys,
                {&constructor.typeArguments, &constructor.parameterTypes,
                 &hir.classInstances()[constructor.owner - 1].typeArguments});
}

std::optional<CodeSources> applicationCode(PackageInstanceKeys &keys,
                                           const HirClassInstance &type) {
  return codeOf(keys, {&type.typeArguments});
}

std::string applicationContract(PackageInstanceKeys &keys,
                                const HirFunctionInstance &function) {
  if (function.entryKind != ProgramEntryKind::None)
    return "entry";
  return keys.symbol(applicationScope, function.id);
}

std::string applicationStorage(const SemanticModel &model,
                               const SourceGraph &graph, SymbolId id) {
  const auto *symbol = model.database().findSymbol(id);
  const auto *unit = symbol ? graph.findUnit(symbol->sourceUnit) : nullptr;
  if (!unit || symbol->expansion)
    return {};
  if (symbol->generated) {
    const auto embedded = unit->embeddedStorage(symbol->name);
    return embedded ? unit->path.string() + " embedded file " +
                          std::to_string(*embedded)
                    : std::string();
  }
  auto name =
      unit->path.string() + ' ' +
      (symbol->qualifiedName.empty() ? symbol->name : symbol->qualifiedName);
  if (const auto function = model.staticOwner(id); !function.empty())
    (name += " in ") += function;
  return name;
}

void ApplicationStorageNames::Names::add(std::string name, SymbolId id) {
  if (name.empty())
    return;
  const auto [row, unique] = symbols.emplace(std::move(name), id);
  if (unique) {
    names.emplace(id, row->first);
  } else {
    names.erase(row->second);
    row->second = 0;
  }
}

ApplicationStorageNames::ApplicationStorageNames(const SemanticModel &model,
                                                 const SourceGraph &graph) {
  // Blocks of one function can declare the same name. They come in order, also
  // from the record of a function that an edited program omits.
  std::map<std::string, std::size_t> repeated;
  for (const auto &symbol : model.database().symbols()) {
    const bool local = !model.staticOwner(symbol.id).empty();
    if (symbol.kind == SymbolKind::GlobalVariable || symbol.staticMember ||
        local) {
      auto name = applicationStorage(model, graph, symbol.id);
      if (local && !name.empty())
        if (const auto count = ++repeated[name]; count > 1)
          (name += '#') += std::to_string(count);
      roots_.add(std::move(name), symbol.id);
    } else if (symbol.kind == SymbolKind::Field &&
               !symbol.qualifiedName.empty()) {
      fields_.add(applicationStorage(model, graph, symbol.id), symbol.id);
    }
  }
}

std::optional<std::set<std::string>>
ApplicationStorageNames::write(const MirStorageSummary *storage,
                               const PersistentInstanceIdentities *ids) const {
  std::set<std::string> rows;
  if (storage && storage->conditionalEffects)
    return std::nullopt;
  const bool any = !storage || storage->unknown;
  if (any)
    rows.emplace(anyStorage);
  if (!storage || storage->callsThroughPointer)
    rows.emplace(pointerStorage);
  if (!storage)
    return rows;
  for (const auto &access : storage->accesses) {
    const auto root = roots_.names.find(access.symbol);
    if (root == roots_.names.end())
      return std::nullopt;
    if (any && !access.destructiveTransfer)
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
        const auto field = fields_.names.find(part.field);
        if (field == fields_.names.end())
          return std::nullopt;
        append(field->second);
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
  if (!any)
    for (const auto symbol : storage->initializes) {
      const auto root = roots_.names.find(symbol);
      if (root == roots_.names.end())
        return std::nullopt;
      rows.insert(std::string(initializes) +
                  std::to_string(root->second.size()) + ":" + root->second);
    }
  // Two places that differ only in their dynamic index have one name here, and
  // whoever writes a place may also read it.
  std::erase_if(rows, [&](const std::string &row) {
    return row.starts_with("read ") &&
           rows.contains("write " +
                         row.substr(std::string_view("read ").size()));
  });
  return rows;
}

std::optional<std::vector<HirStorageAccess>>
ApplicationStorageNames::read(const std::set<std::string> &rows) const {
  std::vector<HirStorageAccess> result;
  for (const auto &row : rows) {
    auto &access = result.emplace_back();
    if (row == anyStorage)
      continue;
    if (row == pointerStorage) {
      access.throughPointer = true;
      continue;
    }
    std::string_view rest = row;
    const auto skip = [&](std::string_view word) {
      const bool found = rest.starts_with(word);
      if (found)
        rest.remove_prefix(word.size());
      return found;
    };
    const auto number = [&]() -> std::optional<std::uint64_t> {
      std::uint64_t value = 0;
      const auto [end, error] =
          std::from_chars(rest.data(), rest.data() + rest.size(), value);
      if (error != std::errc{})
        return std::nullopt;
      rest.remove_prefix(std::size_t(end - rest.data()));
      return value;
    };
    // The symbol of the next name, or 0.
    const auto named = [&](const Names &names) -> SymbolId {
      const auto size = number();
      if (!size || !skip(":") || *size > rest.size())
        return 0;
      const auto found = names.symbols.find(std::string(rest.substr(0, *size)));
      rest.remove_prefix(*size);
      return found == names.symbols.end() ? 0 : found->second;
    };
    access.initializer = skip(initializes);
    access.access = access.initializer || skip("write ") ? AccessMode::Mutable
                                                         : AccessMode::ReadOnly;
    if (access.access == AccessMode::ReadOnly && !skip("read "))
      return std::nullopt;
    access.destructiveTransfer = skip("take ");
    access.symbol = named(roots_);
    if (access.symbol == 0)
      return std::nullopt;
    while (skip("/")) {
      const auto kind = number();
      if (!kind || !skip(":"))
        return std::nullopt;
      auto &part = access.parts.emplace_back(
          HirStorageAccess::Part{static_cast<MirProjectionKind>(*kind)});
      switch (part.kind) {
      case MirProjectionKind::Field:
        part.field = named(fields_);
        if (part.field == 0)
          return std::nullopt;
        break;
      case MirProjectionKind::PackElement:
      case MirProjectionKind::Index:
      case MirProjectionKind::RawIndex:
        if (skip("*"))
          break;
        part.constantIndex = number();
        if (!part.constantIndex)
          return std::nullopt;
        break;
      case MirProjectionKind::Dereference:
      case MirProjectionKind::RawDereference:
        break;
      case MirProjectionKind::Base: // It names a class instance of its build.
      default:
        return std::nullopt;
      }
    }
    if (!rest.empty())
      return std::nullopt;
  }
  return result;
}

namespace {
// A field written `std::string_view<static>` is named as static storage is.
std::string staticsName(const SemanticModel &model, const SourceGraph &graph,
                        const SymbolRecord &symbol) {
  if (symbol.kind != SymbolKind::GlobalVariable &&
      symbol.kind != SymbolKind::Field && !symbol.staticMember)
    return {};
  std::string name(1, mir_detail::staticsMark);
  for (const unsigned char letter : applicationStorage(model, graph, symbol.id))
    if (std::isalnum(letter) || letter == '/' || letter == '.' ||
        letter == '_' || letter == '-') {
      name += char(letter);
    } else {
      constexpr std::string_view digits = "0123456789abcdef";
      (((name += '%') += digits[letter / 16]) += digits[letter % 16]);
    }
  return name.size() == 1 ? std::string() : name;
}
} // namespace

std::optional<std::string> applicationRecord(const SemanticModel &model,
                                             const SourceGraph &graph,
                                             std::string_view record) {
  return mir_detail::renameStatics(
      record, mir_detail::symbolMark, [&](std::string_view id) -> std::string {
        std::size_t symbol = 0;
        std::from_chars(id.data(), id.data() + id.size(), symbol);
        const auto *found = model.database().findSymbol(symbol);
        return found ? staticsName(model, graph, *found) : std::string();
      });
}

std::optional<std::string>
ApplicationStatics::record(const SemanticModel &model, const SourceGraph &graph,
                           std::string_view named) {
  return mir_detail::renameStatics(
      named, mir_detail::staticsMark,
      [&](std::string_view name) -> std::string {
        if (!symbols_) {
          symbols_.emplace();
          for (const auto &symbol : model.database().symbols()) {
            const auto own = staticsName(model, graph, symbol);
            if (own.empty())
              continue;
            // Without the mark, as `name` is.
            if (const auto [row, unique] =
                    symbols_->emplace(own.substr(1), symbol.id);
                !unique)
              row->second = 0;
          }
        }
        const auto found = symbols_->find(std::string(name));
        return found == symbols_->end() || found->second == 0
                   ? std::string()
                   : mir_detail::symbolMark + std::to_string(found->second);
      });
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
  bool sawModuleStorage = false, sawRequested = false;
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
    if (root.kind == Root::Kind::Requested) {
      if (sawModuleStorage || sawRequested || graph.complete ||
          root.phase != Phase::Executable || root.source)
        return false;
      sawRequested = true;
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
         (graph.complete || node.kind == Kind::Class ||
          node.kind == Kind::Enum || !node.unresolvedOwner)))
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
  const auto lambdas = std::ranges::find(tables, Kind::Lambda, &Table::kind);
  for (std::size_t i = 0; i < hir.lambdaInstances().size(); ++i)
    if (const auto &row = hir.lambdaInstances()[i]; row.bodyOmitted) {
      auto &node = graph.nodes[lambdas->offset - graph.roots.size() + i];
      node.unresolvedOwner = true;
      // Only this application's previous build supplies one.
      node.boundUnchangedApplicationBody =
          !trace.complete && hir.packageLambdas().contains(row.id);
    }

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
  const auto markBound = [&](Kind kind, const auto &rows,
                             const auto &bindings) {
    const auto table = std::ranges::find(tables, kind, &Table::kind);
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto &row = rows[i];
      const auto binding = bindings.find(row.id);
      if (!row.bodyOmitted || binding == bindings.end() ||
          !binding->second.record || !binding->second.record->application)
        continue;
      auto &node = graph.nodes[table->offset - graph.roots.size() + i];
      if (!row.source) {
        // Its class wrote it, outside every function.
        node.boundUnchangedApplicationBody = kind == Kind::Constructor;
        continue;
      }
      if (!row.source->body())
        continue;
      const Token &name = row.source->name();
      if (name.generated && name.expansion == 0 && kind == Kind::Constructor) {
        node.boundUnchangedApplicationBody = true; // So did this one's.
        continue;
      }
      if (name.generated || name.expansion != 0 || name.source.text().empty() ||
          binding->second.record->edited.contains(
              {name.source.text(), name.position}))
        continue;
      node.boundUnchangedApplicationBody = true;
    }
  };
  if (!trace.complete) {
    markBound(Kind::Function, hir.functionInstances(), hir.packageEntries());
    markBound(Kind::Constructor, hir.constructorInstances(),
              hir.packageConstructors());
    markBound(Kind::Destructor, hir.destructorInstances(),
              hir.packageDestructors());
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

bool updateApplicationDemands(
    ApplicationDemandGraph &graph, const ApplicationDemandGraph *edited,
    const std::function<std::optional<SourceSpan>(const SourceSpan &)> &place) {
  using Graph = ApplicationDemandGraph;
  using Index = Graph::Index;
  using Phase = Graph::Phase;
  using Arcs = std::vector<std::pair<Index, Phase>>;
  const auto oldRoots = graph.roots.size();
  std::vector<Arcs> roots(oldRoots), nodes(graph.nodes.size());
  for (const auto &edge : graph.edges)
    (edge.from < oldRoots ? roots[edge.from] : nodes[edge.from - oldRoots])
        .emplace_back(static_cast<Index>(edge.to - oldRoots), edge.phase);
  const auto reached = [&](const auto &follow) {
    std::vector<bool> result(graph.nodes.size());
    std::vector<Index> pending;
    for (std::size_t root = 0; root < roots.size(); ++root)
      if (graph.roots[root].phase == Phase::Executable)
        for (const auto &[target, phase] : roots[root])
          if (phase == Phase::Executable)
            pending.push_back(target);
    while (!pending.empty()) {
      const auto id = pending.back();
      pending.pop_back();
      if (result[id])
        continue;
      result[id] = true;
      for (const auto &[target, phase] : nodes[id])
        if (follow(id, phase))
          pending.push_back(target);
    }
    return result;
  };
  auto executable =
      reached([](Index, Phase phase) { return phase == Phase::Executable; });

  std::vector<bool> replaced(graph.nodes.size());
  // The root of `edited` for each edited declaration.
  std::map<Index, Index> declared;
  std::vector<Arcs> editedArcs;
  if (edited) {
    std::unordered_map<std::string_view, Index> names;
    for (Index i = 0; i < graph.nodes.size(); ++i)
      names.emplace(graph.nodes[i].identity, i);
    const auto newRoots = edited->roots.size();
    std::vector<Index> ids(edited->nodes.size());
    std::vector<Graph::Node> added;
    for (Index i = 0; i < edited->nodes.size(); ++i) {
      const auto &node = edited->nodes[i];
      const auto known = names.find(node.identity);
      ids[i] = known != names.end()
                   ? known->second
                   : static_cast<Index>(graph.nodes.size() + added.size());
      if (known == names.end())
        added.push_back(node);
    }
    // `names` refers to the old nodes.
    names.clear();
    graph.nodes.insert(graph.nodes.end(), added.begin(), added.end());
    nodes.resize(graph.nodes.size());
    replaced.resize(graph.nodes.size());
    executable.resize(graph.nodes.size());
    editedArcs.resize(newRoots);
    std::vector<Arcs> arcs(edited->nodes.size());
    std::vector<Index> pending;
    for (const auto &edge : edited->edges) {
      const auto target = static_cast<Index>(edge.to - newRoots);
      if (edge.from >= newRoots) {
        arcs[edge.from - newRoots].emplace_back(target, edge.phase);
        continue;
      }
      const auto &root = edited->roots[edge.from];
      if (root.kind == HirDemandTrace::Root::Kind::Requested)
        pending.push_back(target);
      if (root.kind != HirDemandTrace::Root::Kind::EditedDeclaration)
        continue;
      pending.push_back(target);
      const auto kind = edited->nodes[target].kind;
      if (kind == Graph::Kind::Function || kind == Graph::Kind::Constructor)
        declared.emplace(ids[target], edge.from);
      editedArcs[edge.from].emplace_back(ids[target], Phase::Diagnostic);
    }
    std::vector<bool> visited(edited->nodes.size());
    while (!pending.empty()) {
      const auto at = pending.back();
      pending.pop_back();
      if (visited[at])
        continue;
      visited[at] = true;
      const auto &node = edited->nodes[at];
      const auto id = ids[at];
      // An edit of functions changes no class. The program that has only the
      // edited ones may show less of what it demands.
      const bool body = node.kind == Graph::Kind::Function ||
                        node.kind == Graph::Kind::Constructor ||
                        node.kind == Graph::Kind::Destructor ||
                        node.kind == Graph::Kind::Lambda;
      const bool known = id < executable.size() - added.size();
      if (!body && known) {
        for (const auto &[target, phase] : arcs[at])
          pending.push_back(target);
        continue;
      }
      if (node.boundUnchangedApplicationBody || node.fixedBody) {
        // The last build had it, or there is nothing to know about it.
        if (!known && !node.fixedBody)
          return false;
        continue;
      }
      replaced[id] = true;
      graph.nodes[id] = node;
      nodes[id].clear();
      for (const auto &[target, phase] : arcs[at]) {
        nodes[id].emplace_back(ids[target], phase);
        pending.push_back(target);
      }
    }
  }
  for (auto &node : graph.nodes)
    node.boundUnchangedApplicationBody = false;

  std::vector<HirDemandTrace::Root> nowRoots;
  std::vector<Arcs> nowArcs;
  for (std::size_t at = 0; at < oldRoots; ++at) {
    auto root = std::move(graph.roots[at]);
    if (root.source) {
      auto now = place(*root.source);
      // An edit moves the end of a function that is a statement of its own. A
      // class keeps both of its ends, whichever of its members are edited.
      for (const auto &[target, phase] : roots[at])
        if (const auto found = declared.find(target); found != declared.end()) {
          if (!now)
            now = edited->roots[found->second].source;
          declared.erase(found);
        }
      if (!now) {
        if (!edited)
          return false;
        continue; // It is gone.
      }
      root.source = std::move(now);
    }
    nowRoots.push_back(std::move(root));
    nowArcs.push_back(std::move(roots[at]));
  }
  for (const auto &[id, root] : declared) {
    // Only what constructs an object demands its constructor.
    if (graph.nodes[id].kind == Graph::Kind::Constructor)
      continue;
    // A new member belongs to its class.
    const auto &span = *edited->roots[root].source;
    std::optional<std::size_t> owner;
    for (std::size_t at = 0; at < nowRoots.size() && !owner; ++at)
      if (const auto &other = nowRoots[at].source;
          other && other->source == span.source && other->start <= span.start &&
          span.end <= other->end)
        owner = at;
    if (owner) {
      nowArcs[*owner].insert(nowArcs[*owner].end(), editedArcs[root].begin(),
                             editedArcs[root].end());
      continue;
    }
    nowRoots.push_back({HirDemandTrace::Root::Kind::Declaration,
                        edited->roots[root].source, Phase::Diagnostic});
    nowArcs.push_back(std::move(editedArcs[root]));
  }
  graph.roots = std::move(nowRoots);
  roots = std::move(nowArcs);

  // An edited body's demands are those of whatever it is reached for.
  const auto now = reached([&](Index id, Phase phase) {
    return phase == Phase::Executable || replaced[id] || !executable[id];
  });
  // Nothing demands what only the old bodies did.
  constexpr auto gone = std::numeric_limits<Index>::max();
  std::vector<Index> index(graph.nodes.size(), gone), pending;
  for (const auto &arcs : roots)
    for (const auto &[target, phase] : arcs)
      pending.push_back(target);
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (index[id] != gone)
      continue;
    index[id] = 0;
    for (const auto &[target, phase] : nodes[id])
      pending.push_back(target);
  }
  std::vector<Graph::Node> kept;
  for (Index id = 0; id < nodes.size(); ++id)
    if (index[id] != gone) {
      index[id] = static_cast<Index>(kept.size());
      kept.push_back(std::move(graph.nodes[id]));
    }
  graph.nodes = std::move(kept);
  graph.edges.clear();
  const auto offset = static_cast<Index>(graph.roots.size());
  for (Index root = 0; root < roots.size(); ++root)
    for (const auto &[target, phase] : roots[root])
      graph.edges.push_back({root, offset + index[target], phase});
  for (Index id = 0; id < nodes.size(); ++id)
    if (index[id] != gone)
      for (const auto &[target, phase] : nodes[id])
        graph.edges.push_back({offset + index[id], offset + index[target],
                               !now[id] ? Phase::Diagnostic
                               : executable[id] && !replaced[id]
                                   ? phase
                                   : Phase::Executable});
  std::ranges::stable_sort(graph.edges, {}, &Graph::Edge::phase);
  return validApplicationDemandGraph(graph);
}

std::optional<ApplicationInventory::Changes>
ApplicationInventory::worsen(const ApplicationInventory &edited) {
  // A virtual call may do anything whatever implements it, and an override is
  // checked against what it overrides. All that a check takes from the
  // implementations of a view is whether one of them can hold a borrow, and
  // what their cleanup does outside of them. What was checked for less stays
  // true when an implementation is gone or does better.
  Changes result;
  const auto borrows = [](const ImplementationSet &rows) {
    return std::ranges::any_of(
        rows, [](const auto &row) { return !row.second.borrowFree; });
  };
  for (const auto &[view, current] : edited.implementations) {
    const auto found = implementations.find(view);
    if (found == implementations.end())
      continue; // Omitted code has no use of a view that is new.
    auto &known = found->second;
    // An edited body cannot assume a view is borrow-free because an
    // implementation which could carry a borrow disappeared behind a call.
    for (const auto &[type, facts] : known)
      if (!facts.borrowFree && !current.contains(type))
        return std::nullopt;
    const bool borrowed = borrows(known);
    for (const auto &[type, facts] : current) {
      auto &before =
          known.try_emplace(type, ImplementationFacts{true, true, {}, {}})
              .first->second;
      if (before.borrowFree && !facts.borrowFree && !borrowed)
        result.holds.insert(view);
      if (before.privateCleanup && !facts.privateCleanup)
        result.destroys.insert(view);
      before.borrowFree &= facts.borrowFree;
      before.privateCleanup &= facts.privateCleanup;
      before.holds.insert(facts.holds.begin(), facts.holds.end());
      before.destroys.insert(facts.destroys.begin(), facts.destroys.end());
    }
    // One more can leave the cleanup of the view as it was.
    const auto is = edited.cleanups.find(view);
    if (is == edited.cleanups.end()) {
      if (cleanups.erase(view))
        result.destroys.insert(view);
    } else if (auto &was = cleanups[view]; was != is->second) {
      was = is->second;
      result.destroys.insert(view);
    }
  }
  // An implementation that the edited program omits may hold or destroy such a
  // view itself.
  const auto uses = [](const std::set<std::string> &views,
                       const std::set<std::string> &changed) {
    return std::ranges::any_of(
        views, [&](const auto &view) { return changed.contains(view); });
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (auto &[view, known] : implementations) {
      const bool borrowed = borrows(known);
      // The next round finds what it does now, if anything asks.
      if (!edited.implementations.contains(view) && cleanups.contains(view) &&
          !result.destroys.contains(view) &&
          std::ranges::any_of(known, [&](const auto &row) {
            return uses(row.second.destroys, result.destroys);
          }))
        changed = result.destroys.insert(view).second;
      for (auto &[type, facts] : known) {
        const bool holds = facts.borrowFree && uses(facts.holds, result.holds);
        const bool destroys =
            facts.privateCleanup && uses(facts.destroys, result.destroys);
        if (!holds && !destroys)
          continue;
        changed = result.omitted = true;
        if (holds) {
          facts.borrowFree = false;
          if (!borrowed)
            result.holds.insert(view);
        }
        if (destroys) {
          facts.privateCleanup = false;
          result.destroys.insert(view);
        }
      }
    }
  }
  return result;
}

void ApplicationInventory::add(const ApplicationInventory &edited) {
  for (const auto &[view, types] : edited.implementations) {
    auto &known = implementations[view];
    for (const auto &[type, facts] : types)
      known.insert_or_assign(type, facts);
    if (const auto found = edited.cleanups.find(view);
        found != edited.cleanups.end())
      cleanups.insert_or_assign(view, found->second);
    else
      cleanups.erase(view);
  }
}

void ApplicationUseGraph::linkOverrides() {
  std::map<std::pair<std::string, std::size_t>, std::vector<Index>> methods;
  for (Index at = 0; at < rows.size(); ++at)
    for (const auto &method : rows[at].overrides)
      methods[method].push_back(at);
  for (Index at = 0; at < rows.size(); ++at) {
    auto &row = rows[at];
    if (row.dispatches.empty())
      continue;
    for (const auto &method : row.dispatches)
      if (const auto found = methods.find(method); found != methods.end())
        row.uses.insert(row.uses.end(), found->second.begin(),
                        found->second.end());
    std::ranges::sort(row.uses);
    const auto repeated = std::ranges::unique(row.uses);
    row.uses.erase(repeated.begin(), repeated.end());
    std::erase(row.uses, at);
  }
}

static std::shared_ptr<const CheckedLambda>
checkedLambda(const SemanticModel &model, const HirProgram &hir,
              const HirLambda &lambda, InstanceRequestWriter &requests) {
  const auto *info = lambda.source ? hir.lambdaCheck(lambda.id) : nullptr;
  if (!info || info->type != lambda.type)
    return nullptr;
  CheckedLambda row{.written = *info->written,
                    .capability = info->capability,
                    .returnBorrowOrigin = info->returnBorrowOrigin,
                    .returnBorrowParameter = info->returnBorrowParameter,
                    .returnBorrowAccess = info->returnBorrowAccess,
                    .capturedText = info->capturedText,
                    .rawAccessFree = info->rawAccessFree,
                    .requiresCThreadRuntime =
                        info->keepsThreadLambda ||
                        (info->kept && info->kept->requiresCThreadRuntime),
                    .placed = !info->sites.empty() ||
                              (info->kept && info->kept->placed),
                    .code = lambda.code};
  if (lambda.source->infersReturnType()) {
    row.result = requests.write({.returnType = info->returnType});
    if (!row.result)
      return nullptr;
  }
  for (const auto &type : openTypes(*info)) {
    row.given.push_back(requests.write({.returnType = type}));
    if (!row.given.back())
      return nullptr;
  }
  if (const auto around = surroundings(info->type)) {
    row.given.push_back(
        requests.write({.types = around->types, .values = around->values}));
    if (!row.given.back())
      return nullptr;
  }
  // Only the function that it is written in can give it more signatures. Its
  // syntax says what a pack is.
  if (!info->async && !info->environmentType && !info->writesLifetimes &&
      std::ranges::none_of(info->parameterTypes, [](const auto &type) {
        return type.kind == SemanticType::TypePack;
      })) {
    std::vector<SemanticType> captures;
    for (const auto &capture : info->captures) {
      captures.push_back(capture.type);
      row.modes.push_back(capture.mode);
    }
    row.inferred = info->inferredParameters;
    row.classTypes = info->type.lambdaClassTypeArguments().size();
    row.classValues = info->type.lambdaClassValueArguments().size();
    row.call = requests.write({.types = std::move(captures),
                               .returnType = info->returnType,
                               .parameterTypes = info->parameterTypes});
  }
  for (const auto *callee : info->threadCallees)
    if (const auto *function = model.findFunction(*callee))
      row.requiresCThreadRuntime |= function->requiresCThreadRuntime;
  return std::make_shared<const CheckedLambda>(std::move(row));
}

ApplicationUseGraph applicationUseGraph(const SemanticModel &model,
                                        const HirProgram &hir,
                                        const MirProgram &mir,
                                        const Program &program,
                                        const TargetInfo &target) {
  using Body = std::pair<MirBodyKind, std::size_t>;
  struct Uses {
    std::set<Body> bodies;
    std::set<FunctionId> dispatches;
    std::set<Body> formed;
    MirUsedViews views;
    bool pointers = false;
    bool destructors = false;
    bool leavesOut = false;
    std::set<std::string> unwritten;
  };
  std::map<Body, Uses> found;
  std::map<HirLambdaId, Body> creators;
  const auto creates = [&](MirBodyKind kind, std::size_t owner,
                           const HirBody &body) {
    for (const auto &value : body.values)
      if (value.kind == HirValueKind::Lambda && value.lambdaTarget)
        creators.emplace(*value.lambdaTarget, std::pair(kind, owner));
  };
  for (const auto &row : hir.functionInstances())
    creates(MirBodyKind::Function, row.id, row.body);
  for (const auto &row : hir.constructorInstances())
    creates(MirBodyKind::Constructor, row.id, row.body);
  for (const auto &row : hir.destructorInstances())
    creates(MirBodyKind::Destructor, row.id, row.body);
  for (const auto &row : hir.lambdaInstances())
    creates(MirBodyKind::Lambda, row.id, row.body);
  // A further specialization shares the closure of the first.
  for (const auto &row : hir.lambdaInstances())
    if (row.environment)
      if (const auto creator = creators.find(*row.environment);
          creator != creators.end())
        creators.emplace(row.id, creator->second);

  // What a virtual call may run, by the declaration it names or overrides.
  const auto declarations = [](const MirFunctionInstance &method) {
    std::set<FunctionId> roots(method.virtualRoots.begin(),
                               method.virtualRoots.end());
    roots.insert(method.declaration);
    return roots;
  };
  std::set<SymbolId> storage;
  for (const auto &step : mir.programInitializationPlan().steps)
    storage.insert(step.symbol);
  const auto written = [&](MirBodyAddress address) -> const HirBody * {
    switch (address.kind) {
    case MirBodyKind::Function:
      return &hir.functionInstances()[address.owner - 1].body;
    case MirBodyKind::Constructor:
      return &hir.constructorInstances()[address.owner - 1].body;
    case MirBodyKind::Destructor:
      return &hir.destructorInstances()[address.owner - 1].body;
    case MirBodyKind::Lambda:
      return &hir.lambdaInstances()[address.owner - 1].body;
    case MirBodyKind::FieldInitializers:
      return &hir.classInstances()[address.owner - 1].fieldInitializers;
    case MirBodyKind::StaticFieldInitializers:
      return &hir.classInstances()[address.owner - 1].staticFieldInitializers;
    case MirBodyKind::Module:
      return &hir.module();
    default:
      return nullptr;
    }
  };
  // A macro or other implicit call can depend on a callee whose name does not
  // occur at the call in the original source.
  const auto unwritten = [&](const HirBody &body,
                             std::set<std::string> &names) {
    for (const auto &value : body.values) {
      const bool item = value.kind == HirValueKind::FunctionItem;
      if ((!item && value.kind != HirValueKind::Call) || !value.functionTarget)
        continue;
      const auto &target = hir.functionInstances()[*value.functionTarget - 1];
      if (!target.source)
        continue;
      if (const auto &name = value.writtenUse) {
        if (name->lexeme == target.source->name().lexeme)
          continue;
        // A specialized call through a function-item parameter gets
        // regenerated. Its item selection is a separate use above.
        if (!item && name->functionItemParameter)
          continue;
      }
      names.insert(target.source->name().lexeme);
    }
  };
  MirCarrierAnalysis carriers(mir);
  for (const auto address : enumerateMirBodyAddresses(mir)) {
    const auto *body = findMirBody(mir, address);
    if (!body)
      continue;
    auto &row = found[{address.kind, address.owner}];
    carriers.usedViews(body->returnType, row.views);
    for (const auto &place : body->places)
      carriers.usedViews(place.type, row.views);
    for (const auto &value : body->values)
      carriers.usedViews(value.info.type, row.views);
    const auto use = [&](MirBodyKind kind, const auto &owner) {
      if (owner)
        row.bodies.emplace(kind, std::size_t{*owner});
    };
    const auto destroys = [&](const MirDropType &type) {
      carriers.usedViews(type, row.views);
      const auto cleanup = carriers.cleanupRuns(type);
      if (cleanup)
        for (const auto id : cleanup->destructors)
          row.bodies.emplace(MirBodyKind::Destructor, id);
      row.destructors |= !cleanup || !cleanup->omitted.empty();
      for (const auto id : mirDropDestructorTargets(type))
        row.bodies.emplace(MirBodyKind::Destructor, id);
    };
    for (const auto &drop : body->dropObligations)
      destroys(drop.dropType);
    for (const auto &block : body->blocks)
      for (const auto &instruction : block.instructions) {
        if (instruction.tombstone)
          continue;
        use(MirBodyKind::Function, instruction.functionTarget);
        use(MirBodyKind::Function, instruction.functionPointerFunctionTarget);
        use(MirBodyKind::Lambda, instruction.functionPointerLambdaTarget);
        if (const auto target = instruction.functionPointerFunctionTarget)
          row.formed.emplace(MirBodyKind::Function, *target);
        if (const auto target = instruction.functionPointerLambdaTarget)
          row.formed.emplace(MirBodyKind::Lambda, *target);
        use(MirBodyKind::Lambda, instruction.lambdaTarget);
        use(MirBodyKind::Constructor, instruction.constructorTarget);
        if (instruction.bodyTarget)
          row.bodies.emplace(instruction.bodyTarget->kind,
                             instruction.bodyTarget->owner);
        if (instruction.nativeCallbackAdapter)
          if (const auto *adapter = mir.findNativeCallbackAdapter(
                  *instruction.nativeCallbackAdapter))
            row.bodies.emplace(MirBodyKind::Function, adapter->target);
        const auto starts = [&](MirThreadTaskAdapterId id) {
          if (const auto *task = mir.findThreadTaskAdapter(id)) {
            use(MirBodyKind::Function, task->functionTarget);
            use(MirBodyKind::Lambda, task->lambdaTarget);
          }
        };
        if (instruction.threadTaskAdapter)
          starts(*instruction.threadTaskAdapter);
        for (const auto &task : instruction.scopedThreadTasks)
          starts(task.adapter);
        for (const auto *cleanup :
             {&instruction.replacementCleanup, &instruction.elementCleanup})
          if (*cleanup)
            destroys(**cleanup);
        row.pointers |=
            instruction.intrinsic == IntrinsicKind::FunctionPointerInvoke;
        if (instruction.kind != MirInstructionKind::Call ||
            instruction.dispatch == CallDispatch::Static ||
            !instruction.functionTarget)
          continue;
        const auto *method =
            mir.findFunctionInstance(*instruction.functionTarget);
        if (!method)
          continue;
        row.dispatches.merge(declarations(*method));
      }
    const auto *source = written(address);
    // The functions that run a test suite are generated again anyway.
    const auto *function =
        address.kind == MirBodyKind::Function
            ? hir.functionInstances()[address.owner - 1].source
            : nullptr;
    if (source && (!function || (!function->generatedTestEntry() &&
                                 function->generatedTestCaseName().empty())))
      unwritten(*source, row.unwritten);
    if (address.kind == MirBodyKind::ThreadLocalInitializer)
      for (const auto &each : hir.threadLocalStorage())
        unwritten(each.initializer, row.unwritten);
    if (source && address.kind != MirBodyKind::Module &&
        address.kind != MirBodyKind::FieldInitializers &&
        address.kind != MirBodyKind::StaticFieldInitializers) {
      std::set<SymbolId> named;
      for (const auto &place : body->places)
        named.insert(place.symbol);
      row.leavesOut = std::ranges::any_of(source->values, [&](const auto &use) {
        const auto left = [&](MirBodyKind kind, const auto &target) {
          return target && !row.bodies.contains({kind, std::size_t{*target}});
        };
        const bool result =
            !use.constant && !use.programConstantSubstitution &&
            (left(MirBodyKind::Function, use.functionTarget) ||
             left(MirBodyKind::Constructor, use.constructorTarget) ||
             (storage.contains(use.symbol) && !named.contains(use.symbol)));
        return result;
      });
    }
    row.bodies.erase({address.kind, address.owner});
  }

  const auto ids = persistentInstanceIdentities(model, hir);
  ApplicationUseGraph result;
  const DeclarationNames names(model, program, target);
  std::map<LambdaId, std::vector<const HirLambda *>> closures;
  for (const auto &lambda : hir.lambdaInstances())
    closures[lambda.declaration].push_back(&lambda);
  InstanceRequestWriter requests(
      result.requests, names, [&](const SemanticType &type) {
        const HirLambda *match = nullptr;
        for (const auto *lambda : closures[type.lambdaId])
          if (lambda->type == type) {
            if (match)
              return std::string();
            match = lambda;
          }
        return match ? ids.lambdas[match->id - 1] : std::string();
      });
  const auto ownerOf = [&](std::optional<HirClassInstanceId> owner) {
    return owner && *owner ? hir.classInstances()[*owner - 1].type
                           : SemanticType(SemanticType::Unknown);
  };
  // By shape, as an inventory names them. A program with a view that has no
  // shape has no inventory.
  const auto shapes = applicationClassShapes(model, hir);
  const auto shape = [&](HirClassInstanceId view) {
    return view && view <= shapes.size() ? shapes[view - 1] : std::string();
  };
  std::map<std::string, ApplicationUseGraph::Index> views;
  for (const auto &[body, uses] : found)
    for (const auto *used : {&uses.views.holds, &uses.views.destroys})
      for (const auto view : *used)
        views.emplace(shape(view), 0);
  std::map<std::string, MirViewCleanup> cleanups;
  for (const auto &view : mir.classInstances())
    if (const auto name = shape(view.id);
        (view.abstract || view.polymorphic) && !name.empty()) {
      auto cleanup = carriers.viewCleanup(view.id);
      if (!cleanup.known)
        continue;
      views.emplace(name, 0);
      for (const auto nested : cleanup.views)
        views.emplace(shape(nested), 0);
      cleanups.emplace(name, std::move(cleanup));
    }
  for (auto &[name, at] : views) {
    at = static_cast<ApplicationUseGraph::Index>(result.views.size());
    result.views.push_back(name);
  }
  std::map<Body, ApplicationUseGraph::Index> index;
  for (const auto &[body, uses] : found) {
    index.emplace(body, result.rows.size());
    auto &row = result.rows.emplace_back();
    const auto [kind, owner] = body;
    row.name.first = unsigned(kind);
    row.pointers = uses.pointers;
    row.destructors = uses.destructors;
    row.leavesOut = uses.leavesOut;
    row.unwritten = uses.unwritten;
    if (const auto *code = findMirBody(mir, {.kind = kind, .owner = owner}))
      row.async = code->async;
    for (const auto view : uses.views.holds)
      row.holds.push_back(views.at(shape(view)));
    for (const auto view : uses.views.destroys)
      row.destroys.push_back(views.at(shape(view)));
    std::ranges::sort(row.holds);
    std::ranges::sort(row.destroys);
    const auto declared = [&](const std::set<FunctionId> &methods) {
      std::set<std::pair<std::string, std::size_t>> places;
      for (const auto method : methods)
        if (const auto *info = model.findFunction(method);
            info && info->declaration)
          places.emplace(std::string(info->declaration->name().source.text()),
                         info->declaration->name().position);
      return places;
    };
    row.dispatches = declared(uses.dispatches);
    if (kind == MirBodyKind::Function)
      if (const auto *method = mir.findFunctionInstance(owner);
          method && method->owner &&
          (method->virtualMethod || method->overrideMethod))
        row.overrides = declared(declarations(*method));
    const auto named = [&](const std::vector<std::string> &names) {
      if (owner && owner <= names.size())
        row.name.second = names[owner - 1];
    };
    const auto placed = [&](const auto *source) {
      // One that the compiler makes is nowhere in the source.
      if (source && !source->name().generated)
        row.place = {std::string(source->name().source.text()),
                     source->name().position};
    };
    const auto generic = [&](std::optional<HirClassInstanceId> type) {
      if (!type || !*type)
        return false;
      const auto &of = hir.classInstances()[*type - 1];
      return !of.typeArguments.empty() || !of.valueArguments.empty();
    };
    switch (kind) {
    case MirBodyKind::Function: {
      const auto &function = hir.functionInstances()[owner - 1];
      named(ids.functions);
      placed(function.source);
      row.instance = !function.typeArguments.empty() ||
                     !function.valueArguments.empty() ||
                     generic(function.owner);
      row.request = requests.write({.source = function.source,
                                    .owner = ownerOf(function.owner),
                                    .types = function.typeArguments,
                                    .values = function.valueArguments,
                                    .returnType = function.returnType,
                                    .parameterTypes = function.parameterTypes});
      break;
    }
    case MirBodyKind::Constructor: {
      const auto &constructor = hir.constructorInstances()[owner - 1];
      named(ids.constructors);
      placed(constructor.source);
      row.instance = !constructor.typeArguments.empty() ||
                     !constructor.valueArguments.empty() ||
                     generic(constructor.owner);
      row.request =
          requests.write({.source = constructor.source,
                          .owner = ownerOf(constructor.owner),
                          .types = constructor.typeArguments,
                          .values = constructor.valueArguments,
                          .parameterTypes = constructor.parameterTypes,
                          .borrowOrigin = constructor.borrowOrigin,
                          .borrowParameter = constructor.borrowParameter,
                          .borrowAccess = constructor.borrowAccess,
                          .borrowParameters = constructor.borrowParameters});
      break;
    }
    case MirBodyKind::Destructor: {
      const auto &destructor = hir.destructorInstances()[owner - 1];
      named(ids.destructors);
      placed(destructor.source);
      row.instance = generic(destructor.owner);
      row.request = requests.write(
          {.source = destructor.source, .owner = ownerOf(destructor.owner)});
      break;
    }
    case MirBodyKind::Lambda:
      named(ids.lambdas);
      std::tie(row.order, row.number) = ids.lambdaNumbers[owner - 1];
      row.code = hir.lambdaInstances()[owner - 1].code;
      row.checked =
          checkedLambda(model, hir, hir.lambdaInstances()[owner - 1], requests);
      break;
    case MirBodyKind::FieldInitializers:
    case MirBodyKind::StaticFieldInitializers:
      named(ids.classes);
      break;
    default:
      break;
    }
  }
  for (const auto &[body, uses] : found) {
    auto &row = result.rows[index.at(body)];
    if (body.first == MirBodyKind::Lambda)
      if (const auto creator = creators.find(body.second);
          creator != creators.end())
        if (const auto at = index.find(creator->second); at != index.end())
          row.creator = at->second;
    for (const auto &used : uses.bodies)
      if (const auto at = index.find(used); at != index.end())
        row.uses.push_back(at->second);
    for (const auto &target : uses.formed)
      if (const auto at = index.find(target); at != index.end())
        row.formed.push_back(at->second);
  }
  for (const auto &[name, cleanup] : cleanups) {
    auto &row = result.cleanups[views.at(name)];
    row.isPrivate = cleanup.isPrivate;
    for (const auto id : cleanup.destructors)
      if (const auto at = index.find({MirBodyKind::Destructor, id});
          at != index.end())
        row.destructors.insert(at->second);
    for (const auto view : cleanup.views)
      row.views.insert(views.at(shape(view)));
  }
  result.linkOverrides();
  return result;
}

std::set<HirLambdaId> regivenLambdas(const MirProgram &mir) {
  std::set<HirLambdaId> result;
  for (const auto &lambda : mir.lambdaInstances())
    if (lambda.definitionKind != MirDefinitionKind::Source &&
        !mir_detail::sameGivenCaptures(mir, lambda))
      result.insert(lambda.id);
  return result;
}

static std::string relationFacts(const RegionRelations &relations) {
  return "\nrelations " + encodeRegionRelations(relations) + "\n";
}

ApplicationBodies applicationBodies(
    const SemanticModel &model, const SourceGraph &graph, const HirProgram &hir,
    const MirProgram &mir, const ApplicationBodyIds *only,
    const PersistentInstanceIdentities *ids, InventoryProof proof) {
  PackageInstanceKeys keys(model, hir, true);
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
  const auto forget = [&](MirStorageSummary &row) {
    std::erase_if(row.accesses, [&](const auto &access) {
      return embedded.contains(access.symbol);
    });
  };
  for (auto *rows : {&summaries.functions, &summaries.constructors,
                     &summaries.destructors, &summaries.lambdas})
    std::ranges::for_each(*rows, forget);
  for (auto &[symbol, row] : summaries.threadLocals)
    forget(row);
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
  const auto recordOf = [&](auto &&...body) {
    const auto record = mir_detail::bodyRecord(body..., carriers, kept);
    return record ? applicationRecord(model, graph, *record) : std::nullopt;
  };
  // Contracts that depend on the inventory are never exported to a package.
  if (ids)
    result.inventory = applicationInventory(model, hir, mir, proof, &kept);
  const ApplicationStorageNames names(model, graph);
  // Nothing if it uses storage that has no name.
  const auto summary = [&](const std::vector<MirStorageSummary> &rows,
                           std::size_t id)
      -> std::pair<const MirStorageSummary *, std::optional<StorageFacts>> {
    const auto *row = id <= rows.size() ? &rows[id - 1] : nullptr;
    if (row && row->requiresClassInventory && !result.inventory)
      return {row, std::nullopt};
    return {row, names.write(row, ids)};
  };
  const auto isText = [](SemanticType::Kind kind) {
    return kind == SemanticType::StringView || kind == SemanticType::CString;
  };
  for (const auto &step : mir.programInitializationPlan().steps)
    if (const auto *symbol = model.database().findSymbol(step.symbol))
      result.statics[step.symbol].text = isText(symbol->type.kind);
  for (const auto &storage : mir.threadLocalStorage())
    if (const auto row = summaries.threadLocals.find(storage.symbol);
        row != summaries.threadLocals.end())
      if (auto uses = names.write(&row->second, ids))
        result.statics[storage.symbol] = {.text = isText(storage.type.kind),
                                          .initializer = *std::move(uses)};
  std::map<std::string, HirFunctionInstanceId> named;
  for (const auto &f : hir.functionInstances()) {
    const auto *function = mir.findFunctionInstance(f.id);
    if (!function || function->definitionKind != MirDefinitionKind::Source ||
        (only && !only->functions.contains(f.id)))
      continue;
    auto [storage, known] = summary(summaries.functions, f.id);
    auto contract = applicationContract(keys, f);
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
      if (known)
        row.storage = *std::move(known);
      else
        row.storage.emplace(ApplicationStorageNames::anyStorage);
      continue;
    }
    if (!known)
      continue;
    auto &row = result.functions[f.id];
    row.storage = *known;
    if (contract.empty()) {
      row.refusal = keys.refusal();
    } else if (auto code = applicationCode(keys, hir, f)) {
      row.code = std::move(*code);
    } else {
      contract.clear();
      row.refusal = "code that its types name has no written place";
    }
    row.mayRaiseDefinedFailure = function->mayRaiseDefinedFailure;
    const auto effects = carriers.retainingStores(f.id);
    if (relations)
      row.relations = *relations;
    for (const auto &parameter : function->callableParameters) {
      const auto index = parameter.parameterIndex;
      const bool once = mir_detail::callsParameterOnce(mir, f.id, index);
      if (once)
        row.once.insert(index);
      std::string fact = "calls " + std::to_string(index);
      fact += parameter.boundary == CallableBoundary::Confined ? " confined"
                                                               : " owned";
      fact += parameter.access == AccessMode::Mutable ? " mutable" : "";
      fact += once ? " once" : "";
      if (const auto &transport = parameter.ownedTransport) {
        const auto *field = model.database().findSymbol(transport->field);
        fact += " to " + std::to_string(unsigned(transport->kind)) + " " +
                (field ? field->qualifiedName : std::string());
      }
      known->insert(std::move(fact));
    }
    auto record = recordOf(mir, *function);
    if (record) {
      known->insert("does " + *record);
      if (function->mayRaiseDefinedFailure)
        known->insert("raises");
    }
    row.facts =
        (record ? joined(*known)
                : facts(mir, *function, effects,
                        effects.complete ? std::nullopt
                                         : carriers.functionTargets(f.id),
                        effects.complete ? std::vector<std::size_t>{}
                                         : carriers.unkeptParameters(f.id),
                        kept, std::move(*known))) +
        relationFacts(row.relations);
    // One that depends on the class inventory is bound only while an edit's
    // inventory is proved to be within the recorded one.
    if (contract.empty() || !storage) {
      if (!contract.empty())
        row.refusal = "the globals it uses are not known";
      continue;
    }
    if (!record) {
      row.refusal = "it stores a borrow that has no name for its callers";
      continue;
    }
    row.retention = *std::move(record);
    if (const auto [other, unique] = named.emplace(contract, f.id); !unique) {
      result.functions[other->second].contract.clear();
      result.functions[other->second].refusal = row.refusal =
          "another function has the same contract";
      continue;
    }
    row.contract = std::move(contract);
  }
  std::map<std::string, ApplicationLifecycle *> lifecycles;
  const auto offer = [&](ApplicationLifecycle &row,
                         const MirStorageSummary *storage, StorageFacts uses,
                         std::optional<CodeSources> code,
                         std::string contract) {
    row.storage = std::move(uses);
    if (!storage) {
      row.refusal = "the globals it uses are not known";
      return;
    }
    if (!code) {
      row.refusal = "code that its types name has no written place";
      return;
    }
    row.code = std::move(*code);
    if (const auto [other, unique] = lifecycles.emplace(contract, &row);
        !unique) {
      other->second->contract.clear();
      other->second->refusal = row.refusal =
          "another function has the same contract";
      return;
    }
    row.contract = std::move(contract);
  };
  for (const auto &c : hir.constructorInstances()) {
    const auto *constructor = mir.findConstructorInstance(c.id);
    if (!constructor ||
        constructor->definitionKind != MirDefinitionKind::Source ||
        (only && !only->constructors.contains(c.id)))
      continue;
    auto &row = result.constructors[c.id];
    auto [storage, known] = summary(summaries.constructors, c.id);
    auto key = keys.constructor(applicationScope, c.id);
    if (key.empty())
      row.refusal = keys.refusal();
    const auto retention = recordOf(mir, *constructor);
    if (!known || key.empty() || !retention) {
      if (row.refusal.empty())
        row.refusal =
            known ? "it stores a borrow that has no name for its callers"
                  : "the globals it uses are not known";
      continue;
    }
    if (const auto *relations =
            mir.regionRelations({MirBodyKind::Constructor, c.id}))
      row.relations = *relations;
    row.retention = *retention;
    row.facts = key + "\n" + *retention + "\n" +
                (constructor->mayRaiseDefinedFailure ? "raises\n" : "") +
                joined(*known) + relationFacts(row.relations);
    offer(row, storage, std::move(*known), applicationCode(keys, hir, c),
          std::move(key));
  }
  for (std::size_t index = 0; index < summaries.lambdas.size(); ++index) {
    const auto &row = summaries.lambdas[index];
    auto paths = names.write(&row, ids);
    const auto *lambda = mir.findLambda(index + 1);
    if (lambda && lambda->definitionKind != MirDefinitionKind::Source)
      continue;
    auto &known = result.lambdas[index + 1];
    if (!paths) {
      known.storage = {std::string(ApplicationStorageNames::anyStorage),
                       std::string(ApplicationStorageNames::pointerStorage)};
      continue;
    }
    known.storage = *paths;
    auto key = lambda ? keys.lambda(index + 1) : std::string();
    auto record = key.empty() || (row.requiresClassInventory && !ids)
                      ? std::nullopt
                      : recordOf(mir, *lambda);
    if (!record)
      continue;
    if (const auto *relations =
            mir.regionRelations({MirBodyKind::Lambda, index + 1}))
      known.relations = *relations;
    known.retention = *std::move(record);
    known.facts = key + "\n" + known.retention + "\n" +
                  // Its callers take its result as one that can fail or as one
                  // that cannot.
                  (lambda->mayRaise() ? "raises\n" : "") + joined(*paths) +
                  relationFacts(known.relations);
    known.contract = std::move(key);
  }
  for (const auto &d : hir.destructorInstances()) {
    const auto *destructor = mir.findDestructorInstance(d.id);
    if (!destructor ||
        destructor->definitionKind != MirDefinitionKind::Source ||
        (only && !only->destructors.contains(d.id)))
      continue;
    auto &row = result.destructors[d.id];
    auto [storage, known] = summary(summaries.destructors, d.id);
    auto key = keys.destructor(applicationScope, d.id);
    if (key.empty())
      row.refusal = keys.refusal();
    auto retention = recordOf(mir, *destructor);
    if (!known || key.empty() || !retention) {
      if (row.refusal.empty())
        row.refusal =
            known ? "it stores a borrow that has no name for its callers"
                  : "the globals it uses are not known";
      continue;
    }
    if (const auto *relations =
            mir.regionRelations({MirBodyKind::Destructor, d.id}))
      row.relations = *relations;
    row.retention = *std::move(retention);
    row.facts = key + "\n" + row.retention + "\n" +
                (destructor->mayRaiseDefinedFailure ? "raises\n" : "") +
                joined(*known) + relationFacts(row.relations);
    offer(row, storage, std::move(*known),
          applicationCode(keys, hir.classInstances()[d.owner - 1]),
          std::move(key));
  }
  return result;
}

std::vector<ApplicationCheckedBody>
applicationCheckedBodies(const SemanticModel &model, const SourceGraph &graph,
                         const HirProgram &hir, const MirProgram &mir,
                         const PersistentInstanceIdentities &ids,
                         const HirProgram &executable, InventoryProof proof) {
  ApplicationBodyIds only;
  const auto rest = [](const auto &all, const auto &live, auto &into) {
    for (std::size_t at = live.size(); at < all.size(); ++at)
      into.insert(all[at].id);
  };
  rest(hir.functionInstances(), executable.functionInstances(), only.functions);
  rest(hir.constructorInstances(), executable.constructorInstances(),
       only.constructors);
  rest(hir.destructorInstances(), executable.destructorInstances(),
       only.destructors);
  auto facts = applicationBodies(model, graph, hir, mir, &only, &ids, proof);
  std::vector<ApplicationCheckedBody> result;
  const auto add = [&](MirBodyKind kind, const std::string &identity,
                       const auto *source, const auto *lowered) {
    if (identity.empty() || !lowered)
      return static_cast<ApplicationCheckedBody *>(nullptr);
    // A test run generates its own functions.
    if constexpr (requires { source->generatedTestEntry(); })
      if (source && (source->generatedTestEntry() ||
                     !source->generatedTestCaseName().empty()))
        return static_cast<ApplicationCheckedBody *>(nullptr);
    if constexpr (requires { lowered->definitionKind; })
      if (lowered->definitionKind != MirDefinitionKind::Source)
        return static_cast<ApplicationCheckedBody *>(nullptr);
    auto &row = result.emplace_back();
    row.name = {unsigned(kind), identity};
    if (source)
      row.source = {std::string(source->name().source.text()),
                    source->name().position};
    if constexpr (requires { lowered->mayRaiseDefinedFailure; })
      row.mayRaise = lowered->mayRaiseDefinedFailure;
    return &row;
  };
  for (const auto id : only.functions)
    if (auto *row = add(MirBodyKind::Function, ids.functions[id - 1],
                        hir.functionInstances()[id - 1].source,
                        mir.findFunctionInstance(id)))
      if (const auto found = facts.functions.find(id);
          found != facts.functions.end())
        row->function = std::move(found->second);
  const auto lifecycles = [&](MirBodyKind kind, const auto &wanted,
                              const auto &names, const auto &instances,
                              auto &known, const auto &find) {
    for (const auto id : wanted)
      if (auto *row =
              add(kind, names[id - 1], instances[id - 1].source, find(id)))
        if (const auto found = known.find(id); found != known.end())
          row->lifecycle = std::move(found->second);
  };
  lifecycles(MirBodyKind::Constructor, only.constructors, ids.constructors,
             hir.constructorInstances(), facts.constructors,
             [&](auto id) { return mir.findConstructorInstance(id); });
  lifecycles(MirBodyKind::Destructor, only.destructors, ids.destructors,
             hir.destructorInstances(), facts.destructors,
             [&](auto id) { return mir.findDestructorInstance(id); });
  const FunctionDecl *const none = nullptr;
  for (std::size_t id = executable.lambdaInstances().size() + 1;
       id <= hir.lambdaInstances().size(); ++id) {
    const auto *lambda = mir.findLambda(id);
    auto *row = add(MirBodyKind::Lambda, ids.lambdas[id - 1], none, lambda);
    if (!row)
      continue;
    row->mayRaise = lambda->mayRaise();
    if (const auto found = facts.lambdas.find(id); found != facts.lambdas.end())
      row->lifecycle = std::move(found->second);
  }
  return result;
}

} // namespace lang
