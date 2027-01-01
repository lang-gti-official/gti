#include "program_data.h"

#include "edit_comparison.h"
#include "sha256.h"

#include "gti/application_functions.h"
#include "gti/mir.h"
#include "gti/mir_printer.h"

#include <algorithm>
#include <map>

namespace lang::driver::detail {
namespace {

std::string digest(const std::string &text) {
  Sha256 hash;
  hash.update(text);
  return hash.finishHex();
}

std::string bodyName(const PersistentInstanceIdentities &ids,
                     MirBodyAddress address) {
  const auto *names =
      address.kind == MirBodyKind::Function      ? &ids.functions
      : address.kind == MirBodyKind::Constructor ? &ids.constructors
      : address.kind == MirBodyKind::Destructor  ? &ids.destructors
      : address.kind == MirBodyKind::Lambda      ? &ids.lambdas
                                                 : nullptr;
  if (!names || !address.owner || address.owner > names->size() ||
      (*names)[address.owner - 1].empty())
    return {};
  return std::to_string(static_cast<unsigned>(address.kind)) + ':' +
         (*names)[address.owner - 1];
}

std::string dispatchTable(const MirClassInstance &row,
                          const PersistentInstanceIdentities &ids) {
  std::string table;
  bool named = true;
  const auto add = [&](const std::vector<std::string> &names, std::size_t id) {
    const auto name = id && id <= names.size() ? names[id - 1] : std::string();
    named &= !name.empty();
    table += name + ';';
  };
  for (const auto &slot : row.virtualDispatch) {
    add(ids.functions, slot.root);
    add(ids.functions, slot.target);
    add(ids.classes, slot.rootOwner);
    add(ids.classes, slot.targetOwner);
    for (const auto *path : {&slot.rootPath, &slot.targetPath}) {
      table += std::to_string(path->size()) + ':';
      for (const auto id : *path)
        add(ids.classes, id);
    }
  }
  return named ? digest(table) : std::string();
}

} // namespace

// An edit can move code without changing it. The table of failure
// sites says where it is now, so this leaves that out.
MirBody withoutPlaces(MirBody body) {
  for (auto &block : body.blocks)
    for (auto &instruction : block.instructions) {
      for (auto &origin : instruction.definedFailure.localOrigins)
        origin.sourceUnit = origin.start = origin.end = origin.line = 0;
      if (instruction.callerLocation)
        instruction.callerLocation = CallerLocationOrigin{};
    }
  return body;
}

void ProgramData::describe(const std::vector<LlvmStorage> &rows,
                           const PersistentInstanceIdentities &ids) {
  std::map<SymbolId, const LlvmStorage *> found;
  for (const auto &row : rows)
    found.emplace(row.symbol, &row);
  std::map<SymbolId, std::string> names;
  for (const auto &datum : storage)
    names.emplace(datum.symbol, datum.identity());
  for (auto &datum : storage) {
    const auto row = found.find(datum.symbol);
    if (row == found.end() || row->second->facts.empty() ||
        datum.facts.empty()) {
      datum.facts.clear();
      continue;
    }
    std::string facts = datum.facts + row->second->facts;
    bool known = true;
    for (const auto &reference : row->second->references) {
      const auto name = reference.storage ? names.contains(reference.storage)
                                                ? names.at(reference.storage)
                                                : std::string()
                                          : bodyName(ids, reference.body);
      known &= !name.empty();
      facts += '\n' + name;
    }
    datum.facts = known ? digest(facts) : std::string();
  }
}

bool ProgramData::sameDispatch(const ProgramData &current) const {
  return std::ranges::all_of(current.dispatch, [&](const auto &row) {
    const auto found = dispatch.find(row.first);
    return found == dispatch.end() ||
           (!row.second.empty() && found->second == row.second);
  });
}

std::string ProgramData::differs(const ProgramData &whole) const {
  // Two declarations may trade places: only their identities pair them.
  std::map<std::string, std::vector<const Datum *>> before, now;
  for (const auto &datum : storage)
    before[datum.identity()].push_back(&datum);
  for (const auto &datum : whole.storage)
    now[datum.identity()].push_back(&datum);
  if (before.size() != now.size())
    return "how much static storage there is";
  for (const auto &[identity, rows] : before) {
    const auto found = now.find(identity);
    if (found == now.end() || found->second.size() != rows.size())
      return "how much static storage there is";
    for (std::size_t i = 0; i < rows.size(); ++i)
      if (rows[i]->facts.empty() || rows[i]->facts != found->second[i]->facts)
        return "the static storage of " + rows[i]->name;
  }
  if (initializers.empty() ||
      (initializers != unknownCode && initializers != whole.initializers))
    return "the initialization of static storage";
  if (!sameDispatch(whole))
    return "a dispatch table";
  return {};
}

ProgramData programData(const FrontendResult &built,
                        const PersistentInstanceIdentities &ids,
                        const FunctionAt &functionAt) {
  ProgramData result;
  // A source position would differ after any earlier edit, so name a lambda by
  // its identity. One of several instances has none here.
  std::map<std::size_t, std::string> lambdas;
  for (const auto &row : built.hir.lambdaInstances()) {
    const auto [found, first] =
        lambdas.emplace(row.type.lambdaId, ids.lambdas.at(row.id - 1));
    if (!first)
      found->second.clear();
  }
  const auto canonical = [&](const MirBody &body) {
    bool known = true;
    const auto text = nameDeclarations(
        canonicalMirText(MirPrinter().print(withoutPlaces(body)), ids,
                         [&](std::size_t id) -> std::string {
                           const auto found = lambdas.find(id);
                           known &=
                               found != lambdas.end() && !found->second.empty();
                           return found == lambdas.end() ? std::string()
                                                         : found->second;
                         }),
        built);
    return known ? digest(text) : std::string();
  };
  std::map<SymbolId, ProgramData::Datum> storage;
  const auto add = [&](SymbolId id, HirClassInstanceId owner,
                       std::string facts) {
    auto &datum = storage[id];
    datum.symbol = id;
    const auto *symbol = built.semantics.database().findSymbol(id);
    if (!symbol)
      return;
    datum.file = symbol->nameSpan.source;
    datum.function = functionAt(datum.file, symbol->nameSpan.start);
    datum.threadLocal = symbol->threadLocal;
    // Copies of one expansion share a name and keep their order.
    datum.name =
        symbol->qualifiedName.empty() ? symbol->name : symbol->qualifiedName;
    const auto *unit = built.sourceGraph.findUnit(symbol->sourceUnit);
    if (const auto embedded =
            unit ? unit->embeddedStorage(symbol->name) : std::nullopt)
      datum.name = "embedded file " + std::to_string(*embedded);
    if (symbol->expansion || symbol->generated)
      datum.name += " generated";
    if (owner) {
      const auto &type = ids.classes.at(owner - 1);
      if (type.empty())
        return;
      datum.name += ' ' + type;
    }
    datum.facts = std::move(facts);
  };
  for (const auto &step : built.mir.programInitializationPlan().steps)
    add(step.symbol, step.ownerClass, "static ");
  for (const auto &row : built.mir.threadLocalStorage())
    add(row.symbol, 0, canonical(row.initializer));
  for (const auto &row : built.mir.foreignStorageDeclarations())
    add(row.symbol, 0, "foreign ");
  for (auto &[id, datum] : storage)
    result.storage.push_back(std::move(datum));
  if (const auto *body = findMirBody(built.mir, {MirBodyKind::Module, 0}))
    result.initializers = canonical(*body);
  for (const auto &row : built.mir.classInstances())
    if (row.polymorphic && !ids.classes[row.id - 1].empty())
      result.dispatch.emplace(ids.classes[row.id - 1], dispatchTable(row, ids));
  return result;
}

} // namespace lang::driver::detail
