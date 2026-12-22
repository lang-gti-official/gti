#include "gti/application_functions.h"

#include "gti/instance_identities.h"
#include "gti/mir.h"
#include "gti/semantic_model.h"
#include "mir_carrier_flow.h"
#include "mir_storage_effects.h"
#include "mir_text_contracts.h"
#include "mir_verification_queries.h"

#include <algorithm>
#include <set>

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
                  std::set<std::string> rows) {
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
  if (!effects.complete)
    rows.insert("may retain more");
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
    // Nothing calls the entry.
    if (f.entryKind != ProgramEntryKind::None) {
      auto &row = result.functions[f.id];
      row.mayRaiseDefinedFailure = function->mayRaiseDefinedFailure;
      row.contract = std::move(contract);
      continue;
    }
    if (!known)
      continue;
    auto &row = result.functions[f.id];
    row.mayRaiseDefinedFailure = function->mayRaiseDefinedFailure;
    const auto effects = carriers.retainingStores(f.id);
    row.facts = facts(mir, *function, effects, std::move(*known));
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
    auto retention = packageRetention(*function, effects);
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
                  joined(*known));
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
                  joined(*known));
  }
  return result;
}

} // namespace lang
