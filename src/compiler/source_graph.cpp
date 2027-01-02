#include "gti/source_graph.h"
#include "gti/compiled_template_body.h"
#include <stdexcept>

#include <algorithm>
#include <functional>
#include <unordered_set>
#include <utility>

namespace lang {
std::string EmbeddedFile::storageIdentifier(std::size_t offset) {
  return "$embed_bytes:" + std::to_string(offset);
}
Token EmbeddedFile::storageName() const {
  // The name cannot be written as a single GTI identifier. Source-local
  // storage supplies the unit identity, and the keyword offset supplies
  // the declaration identity within that unit.
  Token name = keyword;
  name.kind = TokenKind::IDENTIFIER;
  name.sourceLength = static_cast<std::uint32_t>(keyword.lexeme.size());
  name.position = storageOffset;
  name.lexeme = storageIdentifier(storageOffset);
  name.generated = true;
  return name;
}

std::optional<std::size_t>
SourceUnit::embeddedStorage(std::string_view name) const {
  std::set<std::size_t> offsets;
  for (const auto &file : embeddedFiles)
    offsets.insert(file.storageOffset);
  for (std::size_t index = 0; const auto offset : offsets) {
    if (EmbeddedFile::storageIdentifier(offset) == name)
      return index;
    ++index;
  }
  return std::nullopt;
}

void SourceGraph::attachCompiledTemplate(
    SourceUnitId id, std::shared_ptr<const CompiledTemplateModule> module) {
  auto *unit = findUnit(id);
  if (!unit || !module ||
      (module->projectSyntax ? unit->prelude || unit->entry ||
                                   unit->role != SourceUnitRole::Application ||
                                   isCompilerTrusted(id)
                             : unit->role != SourceUnitRole::StandardLibrary))
    throw std::invalid_argument("invalid compiled template unit provenance");
  // Archived input is static data, not authority to read a path on this host.
  // Installed recipes have an independent receipt; project recipes are also
  // reparsed and lexically attested before semantic analysis.
  std::unordered_set<const std::string *> seen;
  std::size_t total = 0;
  for (const auto &other : units) {
    if (other.id == id)
      continue;
    for (const auto &file : other.embeddedFiles)
      if (file.bytes && seen.insert(file.bytes.get()).second) {
        if (file.bytes->size() > compiledEmbeddedTotalLimit - total)
          throw std::invalid_argument(
              "embedded files exceed the compilation limit");
        total += file.bytes->size();
      }
  }
  std::vector<EmbeddedFile> restored;
  for (const auto &file : module->embeddedFiles) {
    if (!file.bytes)
      throw std::invalid_argument("missing compiled embedded input");
    if (seen.insert(file.bytes.get()).second) {
      if (file.bytes->size() > compiledEmbeddedTotalLimit - total)
        throw std::invalid_argument(
            "embedded files exceed the compilation limit");
      total += file.bytes->size();
    }
    auto keyword = file.keyword;
    keyword.source = unit->path.string();
    restored.push_back({.keyword = std::move(keyword),
                        .storageOffset = file.storageOffset,
                        .spelling = file.spelling,
                        .bytes = file.bytes,
                        .digest = sourceTextDigest(*file.bytes)});
  }
  unit->embeddedFiles = std::move(restored);
  unit->compiledTemplate = std::move(module);
}

void SourceGraph::markCompiledScalarInterface(
    SourceUnitId id, CompiledDeclarationFacts declarations) {
  auto *unit = findUnit(id);
  if (!unit || unit->entry || unit->prelude || isCompilerTrusted(id))
    throw std::invalid_argument("invalid compiled scalar interface unit");
  unit->compiledScalarInterface = true;
  unit->compiledDeclarations = std::move(declarations);
}

std::uint64_t sourceTextDigest(std::string_view source) {
  std::uint64_t result = 14695981039346656037ULL;
  for (const unsigned char byte : source) {
    result ^= byte;
    result *= 1099511628211ULL;
  }
  return result;
}

SourceUnitId SourceGraph::entryUnit() const { return entry; }

const std::vector<SourceUnit> &SourceGraph::sourceUnits() const {
  return units;
}

const std::vector<SourceModule> &SourceGraph::sourceModules() const {
  return modules;
}

const std::vector<SourceImport> &SourceGraph::imports() const {
  return sourceImports;
}

const SourceImport *SourceGraph::namedImportAt(SourceUnitId requester,
                                               std::size_t byteOffset) const {
  for (const auto &import : imports()) {
    if (import.requester == requester && !import.quoted &&
        import.name.start <= byteOffset && byteOffset <= import.name.end)
      return &import;
  }
  return nullptr;
}

const std::shared_ptr<const SourceOwnerRegistry> &
SourceGraph::sourceOwners() const {
  return owners;
}

void SourceGraph::setSourceOwners(
    std::shared_ptr<const SourceOwnerRegistry> value) {
  owners = std::move(value);
}

void SourceGraph::addImport(SourceImport import) {
  sourceImports.push_back(std::move(import));
}

const SourceModule *SourceGraph::findModule(ModuleId id) const {
  return id == 0 || id > modules.size() ? nullptr : &modules[id - 1];
}

ModuleId SourceGraph::moduleForUnit(SourceUnitId id) const {
  const auto *unit = findUnit(id);
  return unit == nullptr ? 0 : unit->moduleId;
}

bool SourceGraph::sameModule(SourceUnitId left, SourceUnitId right) const {
  const ModuleId owner = moduleForUnit(left);
  return owner != 0 && owner == moduleForUnit(right);
}

ModuleId SourceGraph::registerModule(SourceUnitId interfaceUnit,
                                     std::string ownerIdentity,
                                     std::string name) {
  auto *unit = findUnit(interfaceUnit);
  if (unit == nullptr)
    return 0;
  for (const auto &module : modules) {
    if (module.ownerIdentity == ownerIdentity && module.name == name) {
      // A second physical interface is invalid; the loader owns its diagnostic.
      if (module.interfaceUnit != interfaceUnit)
        return 0;
      unit->moduleId = module.id;
      return module.id;
    }
  }
  const ModuleId id = modules.size() + 1;
  modules.push_back(
      {id, std::move(ownerIdentity), std::move(name), interfaceUnit});
  unit->moduleId = id;
  return id;
}

bool SourceGraph::attachModuleImplementation(SourceUnitId interfaceUnit,
                                             SourceUnitId implementationUnit) {
  const ModuleId owner = moduleForUnit(interfaceUnit);
  auto *unit = findUnit(implementationUnit);
  if (owner == 0 || unit == nullptr || unit->moduleDeclaration ||
      (unit->moduleId != 0 && unit->moduleId != owner))
    return false;
  unit->moduleId = owner;
  const auto found = std::find_if(
      implementationRoots.begin(), implementationRoots.end(),
      [&](const SourceImplementation &implementation) {
        return implementation.interfaceUnit == interfaceUnit &&
               implementation.implementationUnit == implementationUnit;
      });
  if (found == implementationRoots.end())
    implementationRoots.push_back({interfaceUnit, implementationUnit});
  return true;
}

const std::vector<SourceDependency> &SourceGraph::dependencyEdges() const {
  return dependencies;
}

const std::vector<SourceImplementation> &
SourceGraph::moduleImplementations() const {
  return implementationRoots;
}

const std::vector<SourceUnitId> &SourceGraph::preludeRoots() const {
  return configuredPreludeRoots;
}

const SourceUnit *SourceGraph::findUnit(SourceUnitId id) const {
  return id == 0 || id > units.size() ? nullptr : &units[id - 1];
}

SourceUnit *SourceGraph::findUnit(SourceUnitId id) {
  return id == 0 || id > units.size() ? nullptr : &units[id - 1];
}

SourceUnitId SourceGraph::sourceUnitForPath(std::string_view path) const {
  const auto found = unitsByPath.find(std::string(path));
  return found == unitsByPath.end() ? 0 : found->second;
}

void SourceGraph::markVerifiedPackageBodies(
    SourceUnitId id, std::shared_ptr<const CheckedPackageFunctions> functions,
    std::shared_ptr<const CheckedPackageTypes> types, std::string_view record) {
  auto *unit = findUnit(id);
  if (!unit || unit->entry || unit->role != SourceUnitRole::Application ||
      !unit->packageIdentity || unit->compiledScalarInterface)
    throw std::invalid_argument("invalid verified package body provenance");
  unit->verifiedPackageBodies = true;
  if (!record.empty())
    unit->checkedPackageRecords.emplace_back(record);
  unit->checkedFunctions = std::move(functions);
  unit->checkedTypes = std::move(types);
}
void SourceGraph::attachPackageEntries(
    SourceUnitId id, std::shared_ptr<const CheckedPackageEntries> entries) {
  auto *unit = findUnit(id);
  if (!unit || unit->entry ||
      (!unit->packageIdentity && !isCompilerTrusted(id)) || !entries ||
      entries->scope.empty())
    throw std::invalid_argument("invalid checked package entry provenance");
  unit->packageEntries.push_back(std::move(entries));
}
void SourceGraph::attachApplicationEntries(
    std::shared_ptr<const CheckedPackageEntries> entries) {
  if (!entries || !entries->application || entries->scope.empty())
    throw std::invalid_argument("invalid application entries");
  keptLambdaNames = entries->lambdaNames;
  keptLambdas = entries->lambdas;
  recorded = entries;
  for (auto &unit : units) {
    unit.packageEntries.push_back(entries);
    if (const auto bodies = entries->bodies.find(unit.path.string());
        bodies != entries->bodies.end())
      unit.recordedChecks = bodies->second;
    if (const auto statics = entries->statics.find(unit.path.string());
        statics != entries->statics.end())
      unit.recordedStatics = statics->second;
    if (const auto functions = entries->checked.find(unit.path.string());
        functions != entries->checked.end()) {
      unit.recordedBodies = true;
      unit.checkedFunctions = functions->second;
    }
  }
}
void SourceGraph::clearVerifiedPackageBodies(bool keepToolchainEntries) {
  keptLambdas.reset();
  recorded.reset();
  for (auto &unit : units) {
    unit.verifiedPackageBodies = false;
    unit.checkedPackageRecords.clear();
    unit.recordedBodies = false;
    std::erase_if(unit.packageEntries, [&](const auto &entries) {
      return !keepToolchainEntries || !entries->toolchain;
    });
    unit.checkedFunctions.reset();
    unit.checkedTypes.reset();
    unit.recordedChecks.reset();
    unit.recordedStatics.clear();
  }
}
bool SourceGraph::isCompilerTrusted(SourceUnitId id) const {
  const SourceUnit *unit = findUnit(id);
  return unit != nullptr && unit->role != SourceUnitRole::Application;
}

void SourceGraph::markPrebuilt(SourceUnitId id) {
  if (auto *unit = findUnit(id))
    unit->prebuilt = true;
}

bool SourceGraph::isEditable(const SourceUnit &unit) const {
  const auto *own = findUnit(entryUnit());
  if (!own || unit.role != SourceUnitRole::Application || unit.prebuilt)
    return false;
  if (unit.packageIdentity == own->packageIdentity)
    return true;
  const auto *owner = unit.packageIdentity && owners
                          ? owners->find(*unit.packageIdentity)
                          : nullptr;
  return owner && owner->kind == SourceOwnerKind::Package && !owner->fetched;
}

std::unordered_set<SourceUnitId>
SourceGraph::proceduralDependencies(SourceUnitId definition) const {
  if (!findUnit(definition))
    return {};
  std::unordered_multimap<SourceUnitId, SourceUnitId> dependencies;
  for (const auto &edge : dependencyEdges())
    dependencies.emplace(edge.source, edge.target);
  for (const auto &pair : moduleImplementations()) {
    dependencies.emplace(pair.interfaceUnit, pair.implementationUnit);
    dependencies.emplace(pair.implementationUnit, pair.interfaceUnit);
  }
  std::unordered_set<SourceUnitId> keep;
  std::vector<SourceUnitId> pending{definition};
  for (const auto &unit : sourceUnits())
    if (unit.prelude)
      pending.push_back(unit.id);
  for (auto id : preludeRoots())
    pending.push_back(id);
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    if (!keep.insert(id).second)
      continue;
    const auto [first, last] = dependencies.equal_range(id);
    for (auto it = first; it != last; ++it)
      pending.push_back(it->second);
  }
  return keep;
}

bool SourceGraph::isVisible(SourceUnitId requester,
                            SourceUnitId declaration) const {
  return isVisibleBefore(requester, declaration, std::string::npos);
}

bool SourceGraph::isVisibleBefore(SourceUnitId requester,
                                  SourceUnitId declaration,
                                  std::size_t offset) const {
  if (requester == 0 || declaration == 0 || requester == declaration ||
      sameModule(requester, declaration)) {
    return true;
  }
  const SourceUnit *declaringUnit = findUnit(declaration);
  if (declaringUnit != nullptr && declaringUnit->prelude) {
    return true;
  }
  std::unordered_set<SourceUnitId> visited;
  std::vector<SourceUnitId> reexports;
  for (const auto edge : outgoingEdges(requester)) {
    const auto &dependency = dependencies[edge];
    if (dependency.directive && dependency.directive->start >= offset)
      continue;
    if (dependency.target == declaration) {
      return true;
    }
    if (dependency.kind == SourceDependencyKind::Import ||
        dependency.kind == SourceDependencyKind::ExportImport) {
      reexports.push_back(dependency.target);
    }
  }
  while (!reexports.empty()) {
    const SourceUnitId unit = reexports.back();
    reexports.pop_back();
    if (!visited.insert(unit).second) {
      continue;
    }
    for (const auto edge : outgoingEdges(unit)) {
      const auto &dependency = dependencies[edge];
      if (dependency.kind != SourceDependencyKind::ExportImport) {
        continue;
      }
      if (dependency.target == declaration) {
        return true;
      }
      reexports.push_back(dependency.target);
    }
  }
  return false;
}

bool SourceGraph::isExported(SourceUnitId declaration,
                             std::size_t nameOffset) const {
  const SourceUnit *unit = findUnit(declaration);
  if (unit != nullptr && unit->implementationDeclaration)
    return false;
  if (unit == nullptr || !unit->moduleDeclaration) {
    return true;
  }
  const auto contains = [nameOffset](const SourceSpan &span) {
    return span.start <= nameOffset && nameOffset < span.end;
  };
  return std::any_of(unit->exportedDeclarations.begin(),
                     unit->exportedDeclarations.end(), contains) ||
         std::any_of(unit->exportedNamespaces.begin(),
                     unit->exportedNamespaces.end(), contains);
}

bool SourceGraph::isDeclarationVisible(SourceUnitId requester,
                                       SourceUnitId declaration,
                                       std::size_t nameOffset) const {
  return isVisible(requester, declaration) &&
         isDeclarationOffered(requester, declaration, nameOffset);
}

bool SourceGraph::isDeclarationOffered(SourceUnitId requester,
                                       SourceUnitId declaration,
                                       std::size_t nameOffset) const {
  return requester == declaration || sameModule(requester, declaration) ||
         isExported(declaration, nameOffset);
}

std::vector<SourceUnitId> SourceGraph::compilationOrder() const {
  std::vector<SourceUnitId> result;
  std::unordered_set<SourceUnitId> visiting;
  std::unordered_set<SourceUnitId> visited;
  const std::function<void(SourceUnitId)> visit = [&](SourceUnitId id) {
    if (id == 0 || visited.contains(id) || visiting.contains(id)) {
      return;
    }
    visiting.insert(id);
    for (const auto edge : outgoingEdges(id))
      visit(dependencies[edge].target);
    visiting.erase(id);
    visited.insert(id);
    result.push_back(id);
  };

  for (const SourceUnit &unit : units) {
    if (unit.prelude) {
      visit(unit.id);
    }
  }
  for (const auto implementation : implementationRoots) {
    // The interface introduces the declarations completed by this unit. Module
    // membership supplies that ordering without manufacturing an import edge.
    visit(implementation.interfaceUnit);
    visit(implementation.implementationUnit);
  }
  visit(entry);
  for (const SourceUnit &unit : units) {
    visit(unit.id);
  }
  return result;
}

void SourceGraph::clear() {
  units.clear();
  modules.clear();
  sourceImports.clear();
  owners.reset();
  macroInputSnapshot.reset();
  keptLambdaNames.reset();
  keptLambdas.reset();
  recorded.reset();
  dependencies.clear();
  edgesBySource.clear();
  configuredPreludeRoots.clear();
  implementationRoots.clear();
  unitsByPath.clear();
  entry = 0;
}

SourceUnitId
SourceGraph::addUnit(std::filesystem::path path, bool isEntry, bool isPrelude,
                     std::optional<std::string> standardLibraryName,
                     SourceUnitRole role,
                     std::optional<std::string> packageIdentity,
                     std::optional<std::string> packageRelativePath) {
  const SourceUnitId id = units.size() + 1;
  const std::string key = path.string();
  units.push_back(
      SourceUnit{.id = id,
                 .path = std::move(path),
                 .standardLibraryName = std::move(standardLibraryName),
                 .packageIdentity = std::move(packageIdentity),
                 .packageRelativePath = std::move(packageRelativePath),
                 .role = role,
                 .entry = isEntry,
                 .prelude = isPrelude});
  edgesBySource.emplace_back();
  unitsByPath.emplace(key, id);
  if (isEntry) {
    entry = id;
  }
  return id;
}

void SourceGraph::addDependency(SourceDependency dependency) {
  edgesBySource.at(dependency.source - 1).push_back(dependencies.size());
  dependencies.push_back(std::move(dependency));
}

std::span<const std::size_t>
SourceGraph::outgoingEdges(SourceUnitId unit) const {
  if (unit == 0 || unit > edgesBySource.size())
    return {};
  return edgesBySource[unit - 1];
}

void SourceGraph::addPreludeRoot(SourceUnitId id) {
  configuredPreludeRoots.push_back(id);
}

bool SourceGraph::hasDirectDependency(SourceUnitId source,
                                      SourceUnitId target) const {
  const auto edges = outgoingEdges(source);
  return std::any_of(edges.begin(), edges.end(), [&](std::size_t edge) {
    return dependencies[edge].target == target;
  });
}

bool SourceGraph::hasDependencyPath(SourceUnitId source,
                                    SourceUnitId target) const {
  std::unordered_set<SourceUnitId> visited;
  const std::function<bool(SourceUnitId)> reaches = [&](SourceUnitId unit) {
    if (unit == target) {
      return true;
    }
    if (!visited.insert(unit).second) {
      return false;
    }
    for (const auto edge : outgoingEdges(unit)) {
      if (reaches(dependencies[edge].target)) {
        return true;
      }
    }
    return false;
  };
  return source != 0 && target != 0 && reaches(source);
}

} // namespace lang
